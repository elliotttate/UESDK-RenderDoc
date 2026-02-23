#include <unordered_map>
#include <unordered_set>
#include <shared_mutex>

#include <spdlog/spdlog.h>
#include <utility/Scan.hpp>
#include <utility/String.hpp>

#include <tracy/Tracy.hpp>

#include "EngineModule.hpp"
#include "UEngine.hpp"
#include "UGameplayStatics.hpp"
#include "APlayerController.hpp"

#include "UObject.hpp"
#include "UClass.hpp"
#include "UProperty.hpp"
#include "UFunction.hpp"
#include "FName.hpp"
#include "FField.hpp"
#include "FStructProperty.hpp"
#include "FBoolProperty.hpp"
#include "FObjectProperty.hpp"
#include "FArrayProperty.hpp"
#include "FEnumProperty.hpp"
#include "UObjectHashTables.hpp"
#include "UObjectArray.hpp"

namespace sdk {
UObjectBase* find_uobject(const std::wstring& full_name, bool cached) {
    // Simpler version of UObjectReference because I haven't added
    // internal verification for validity of the internal index and pending kill/unreachable
    struct CachedObject {
        UObjectBase* instance;
        void* vtable;
        int32_t array_index;
    };

    static std::unordered_map<std::wstring, std::unique_ptr<CachedObject>> cache{};
    static std::shared_mutex cache_mutex{};

    const auto objs = FUObjectArray::get();

    if (objs == nullptr) {
        return nullptr;
    }

    if (cached) {
        std::shared_lock _{cache_mutex};

        if (auto it = cache.find(full_name); it != cache.end()) {
            auto& cached = *it->second;
            const auto item = objs->get_object(cached.array_index);

            if (item != nullptr && item->get_object() == cached.instance && *(void**)cached.instance == cached.vtable) {
                return cached.instance;
            }
        }
    }

    for (auto i = 0; i < objs->get_object_count(); ++i) {
        const auto item = objs->get_object(i);
        if (item == nullptr) {
            continue;
        }

        const auto object = item->get_object();

        if (object == nullptr) {
            continue;
        }

        if (object->get_full_name() == full_name) {
            std::unique_lock _{cache_mutex};
            cache[full_name] = std::unique_ptr<CachedObject>(new CachedObject{
                .instance = object, 
                .vtable = *(void**)object, 
                .array_index = i
            });

            return object;
        }
    }

    return nullptr;
}

FUObjectArray* FUObjectArray::get() try {
    static auto result = []() -> FUObjectArray* {
        ZoneScopedN("sdk::FUObjectArray::get static init");
        SPDLOG_INFO("[FUObjectArray::get] Searching for FUObjectArray...");

        const auto core_uobject = sdk::get_ue_module(L"CoreUObject");

        if (core_uobject == nullptr) {
            return nullptr;
        }

        auto object_base_init_fn = utility::find_function_with_string_refs(core_uobject, L"gc.MaxObjectsNotConsideredByGC", 
                                                                                         L"/Script/Engine.GarbageCollectionSettings");

        // Alternative scan for REALLY old versions of UE4
        // MaxObjectsNotConsideredByGC
        // SizeOfPermanentObjectPool
        if (!object_base_init_fn) {
            object_base_init_fn = utility::find_function_with_string_refs(core_uobject, L"MaxObjectsNotConsideredByGC", 
                                                                                        L"SizeOfPermanentObjectPool");
            
            if (object_base_init_fn) {
                SPDLOG_INFO("[FUObjectArray::get] Found object base init function for old UE4 versions");
            }
        }

        FUObjectArray* export_result = nullptr;

        // See if it's an export and just return it (we might be in the editor)
        if (!object_base_init_fn.has_value()) {
            if (GetProcAddress(core_uobject, "?GUObjectArray@@3VFUObjectArray@@A") != nullptr) {
                export_result = (FUObjectArray*)GetProcAddress(core_uobject, "?GUObjectArray@@3VFUObjectArray@@A");
                SPDLOG_INFO("[FUObjectArray::get] Found GUObjectArray export at 0x{:x}", (uintptr_t)export_result);
            } else if (GetProcAddress(core_uobject, "GUObjectArray") != nullptr) {
                export_result = (FUObjectArray*)GetProcAddress(core_uobject, "GUObjectArray");
                SPDLOG_INFO("[FUObjectArray::get] Found GUObjectArray export at 0x{:x}", (uintptr_t)export_result);
            }
        }

        // At this point we are just choosing a random function that at least references the GUObjectArray
        // because if we had to find an export, we're probably in the editor
        if (export_result != nullptr) {
            const auto ref = utility::scan_displacement_reference(core_uobject, (uintptr_t)export_result);

            if (ref) {
                object_base_init_fn = utility::find_function_start(*ref);
            }
        }

        if (!object_base_init_fn) {
            SPDLOG_ERROR("[FUObjectArray::get] Failed to find object base init function");
            return nullptr;
        }

        SPDLOG_INFO("[FUObjectArray::get] Found object base init function at 0x{:x}", *object_base_init_fn);

        // Now, at this point we're in a bit of a predicament
        // There's a function that takes a reference to the GUObjectArray as a parameter within this function
        // but in some circumstances, it can become inlined
        FUObjectArray* result{nullptr};

        utility::exhaustive_decode((uint8_t*)*object_base_init_fn, 1024, [&](INSTRUX& ix, uintptr_t ip) -> utility::ExhaustionResult {
            if (result != nullptr) {
                return utility::ExhaustionResult::BREAK;
            }

            // Decided to comment this out, some games have compiler optimizations (or non-optimizations...)
            // that cause the GUObjectArray to be referenced inside of a separate function that this function calls
            /*if (std::string_view{ix.Mnemonic}.starts_with("CALL")) {
                return utility::ExhaustionResult::STEP_OVER;
            }*/

            const auto displacement = utility::resolve_displacement(ip);

            if (!displacement) {
                return utility::ExhaustionResult::CONTINUE;
            }

            if (IsBadReadPtr((void*)*displacement, 0x30)) {
                return utility::ExhaustionResult::CONTINUE;
            }

            if (*displacement & 1 != 0) {
                SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to odd alignment", *displacement);
                return utility::ExhaustionResult::CONTINUE;
            }

            struct CandidateStateGuard {
                int32_t prev_item_distance{ s_item_distance };
                size_t prev_item_object_offset{ s_item_object_offset };
                size_t prev_item_flags_offset{ s_item_flags_offset };
                bool prev_is_chunked{ s_is_chunked };
                bool prev_is_inlined{ s_is_inlined_array };
                bool commit{ false };

                ~CandidateStateGuard() {
                    if (!commit) {
                        s_item_distance = prev_item_distance;
                        s_item_object_offset = prev_item_object_offset;
                        s_item_flags_offset = prev_item_flags_offset;
                        s_is_chunked = prev_is_chunked;
                        s_is_inlined_array = prev_is_inlined;
                    }
                }
            };

            CandidateStateGuard candidate_guard{};
            s_is_chunked = false;
            s_is_inlined_array = false;
            s_item_object_offset = 0;
            s_item_flags_offset = sizeof(void*);

            // Now, we need to analyze this "structure" to see if it's actually a GUObjectArray
            // We need to make sure the integer values look integer-like, and if casting them
            // to 8 bytes, they must point to bad memory
            // also, the actual pointer values should be pointing to good memory
            int32_t& potential_obj_first_gc_index = *(int32_t*)(*displacement + 0x0);
            int32_t& potential_obj_last_non_gc_index = *(int32_t*)(*displacement + 0x4);
            int32_t& potential_obj_max_objects_not_consid_by_gc = *(int32_t*)(*displacement + 0x8);
            bool& potential_obj_is_open_for_disregard_for_gc = *(bool*)(*displacement + 0xC);

            // TODO: Possibly see if we can do some analysis to automatically find these offsets
            // array of structures, unknown size
            void*& potential_obj_obj_objects = *(void**)(*displacement + 0x10);
            int32_t& potential_obj_obj_max = *(int32_t*)(*displacement + 0x18);
            int32_t& potential_obj_obj_count = *(int32_t*)(*displacement + 0x1C);

            // FChunkedFixedUObjectArray
            // this is a bit tricky and not necessarily needed to identify the GUObjectArray
            // however, it will be necessary to determine how to traverse the GUObjectArray
            void*& potential_pre_allocated_objects = *(void**)(*displacement + 0x18);
            int32_t& potential_chunked_obj_max = *(int32_t*)(*displacement + 0x20);
            int32_t& potential_chunked_obj_count = *(int32_t*)(*displacement + 0x24);
            int32_t& potential_max_chunks = *(int32_t*)(*displacement + 0x28);
            int32_t& potential_num_chunks = *(int32_t*)(*displacement + 0x2C);

            // Do an initial check to see if we're operating on <= 4.10,
            // which means the array is inlined and the size and chunk amount is stored at 0x1010 (512 * 8 + OBJECTS_OFFSET)
            auto check_inlined_array = [&]() -> bool {
                constexpr auto inlined_count_offs = OBJECTS_OFFSET + (MAX_INLINED_CHUNKS * sizeof(void*));

                if (IsBadReadPtr((void*)*displacement, inlined_count_offs + 8)) {
                    return false;
                }

                const auto count = *(int32_t*)(*displacement + inlined_count_offs);
                const auto chunk_count = *(int32_t*)(*displacement + inlined_count_offs + 4);

                if (count > 0 && chunk_count > 0 && chunk_count < MAX_INLINED_CHUNKS) {
                    SPDLOG_INFO("Checking potential GUObjectArray at 0x{:x} with inlined count of {} and chunk count of {}", *displacement, count, chunk_count);

                    // Now that this has passed, we need to verify that the pointers in the inlined array match up with these counts
                    for (int32_t i = 0; i < chunk_count; ++i) {
                        const auto potential_chunk = *(void**)(*displacement + OBJECTS_OFFSET + (i * sizeof(void*)));

                        if (potential_chunk == nullptr || IsBadReadPtr(potential_chunk, sizeof(void*))) {
                            return false;
                        }

                        const auto potential_obj = *(void**)potential_chunk;

                        if (potential_obj == nullptr || IsBadReadPtr(potential_obj, sizeof(void*))) {
                            return false;
                        }
                    }

                    // Now check the ones ahead of the chunk count and make sure they are nullptr
                    for (int32_t i = chunk_count; i < MAX_INLINED_CHUNKS; ++i) {
                        const auto potential_chunk = *(void**)(*displacement + OBJECTS_OFFSET + (i * sizeof(void*)));

                        if (potential_chunk != nullptr) {
                            return false;
                        }
                    }

                    return true;
                }

                return false;
            };

            s_is_inlined_array = check_inlined_array();

            if (s_is_inlined_array) {
                SPDLOG_INFO("GUObjectArray appears to be inlined (<= 4.10)");
            }

            if (!s_is_inlined_array) {
                const bool candidate_chunked = potential_max_chunks > 0 &&
                    potential_num_chunks > 0 &&
                    potential_max_chunks < 1000 &&
                    potential_num_chunks <= potential_max_chunks;
                void* obj_objects_ptr = potential_obj_obj_objects;

                if (candidate_chunked && obj_objects_ptr != nullptr && ((uintptr_t)obj_objects_ptr & 1) != 0) {
                    obj_objects_ptr = (void*)((uintptr_t)obj_objects_ptr & ~uintptr_t(1));
                }

                // Verify that the first object in the list is valid
                if (obj_objects_ptr != nullptr && !IsBadReadPtr(obj_objects_ptr, sizeof(void*))) {
                    if (candidate_chunked) {
                        const auto first_chunk = *(void**)obj_objects_ptr;

                        if (first_chunk == nullptr || IsBadReadPtr(first_chunk, sizeof(void*))) {
                            SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to invalid pointer @ first chunk", *displacement);
                            return utility::ExhaustionResult::CONTINUE;
                        }

                        auto has_valid_object = [&](size_t object_offset) -> bool {
                            const auto first_obj = *(void**)((uintptr_t)first_chunk + object_offset);

                            if (first_obj == nullptr || IsBadReadPtr(first_obj, sizeof(void*)) || ((uintptr_t)first_obj & 1) != 0) {
                                return false;
                            }

                            const auto first_vtable = *(void**)first_obj;

                            if (first_vtable == nullptr || IsBadReadPtr(first_vtable, sizeof(void*)) || ((uintptr_t)first_vtable & 1) != 0) {
                                return false;
                            }

                            const auto first_vfunc = *(void**)first_vtable;

                            return first_vfunc != nullptr && !IsBadReadPtr(first_vfunc, sizeof(void*));
                        };

                        if (!has_valid_object(0) && !has_valid_object(sizeof(void*))) {
                            SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to invalid pointer @ first object", *displacement);
                            return utility::ExhaustionResult::CONTINUE;
                        }
                    } else {
                        const auto first_obj = *(void**)obj_objects_ptr;

                        if (first_obj == nullptr || IsBadReadPtr(first_obj, sizeof(void*))) {
                            SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to invalid pointer @ first object", *displacement);
                            return utility::ExhaustionResult::CONTINUE;
                        }

                        const auto first_vtable = *(void**)first_obj;

                        if (first_vtable == nullptr || IsBadReadPtr(first_vtable, sizeof(void*))) {
                            SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to invalid pointer @ first vtable", *displacement);
                            return utility::ExhaustionResult::CONTINUE;
                        }

                        const auto first_vfunc = *(void**)first_vtable;

                        if (first_vfunc == nullptr || IsBadReadPtr(first_vfunc, sizeof(void*))) {
                            SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to invalid pointer @ first vfunc", *displacement);
                            return utility::ExhaustionResult::CONTINUE;
                        }
                    }
                }

                // Seen one of these be -1 normally, so we can't just rule out < 0, it has to be < -1
                if (potential_obj_first_gc_index < -1 || potential_obj_last_non_gc_index < -1 || potential_obj_max_objects_not_consid_by_gc < -1) {
                    SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to negative values", *displacement);
                    return utility::ExhaustionResult::CONTINUE;
                }

                // Seems like this can fail on some, we'll just skip it and come up with a better heuristic
                /*if (!IsBadReadPtr(*(void**)&potential_obj_first_gc_index, sizeof(void*)) && (*(int64_t*)&potential_obj_first_gc_index & 1) == 0) {
                    SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to valid pointer", *displacement);
                    return utility::ExhaustionResult::CONTINUE;
                }

                if (!IsBadReadPtr(*(void**)&potential_obj_max_objects_not_consid_by_gc, sizeof(void*)) && (*(int64_t*)&potential_obj_max_objects_not_consid_by_gc & 1) == 0) {
                    SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to valid pointer", *displacement);
                    return utility::ExhaustionResult::CONTINUE;
                }*/

                if (*(uint8_t*)&potential_obj_is_open_for_disregard_for_gc > 1) {
                    SPDLOG_INFO("Potential GUObjectArray at 0x{:x} has non-boolean OpenForDisregardForGC, continuing with other checks", *displacement);
                }

                if (obj_objects_ptr == nullptr || IsBadReadPtr(obj_objects_ptr, sizeof(void*))) {
                    SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to invalid pointer", *displacement);
                    return utility::ExhaustionResult::CONTINUE;
                }

                const auto candidate_obj_max = candidate_chunked ? potential_chunked_obj_max : potential_obj_obj_max;
                const auto candidate_obj_count = candidate_chunked ? potential_chunked_obj_count : potential_obj_obj_count;

                if (candidate_obj_max <= 0 || candidate_obj_count <= 0 || candidate_obj_max < candidate_obj_count ||
                    candidate_obj_max > 100000000 || candidate_obj_count > 100000000) {
                    SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to invalid object counts (max {}, count {})",
                        *displacement, candidate_obj_max, candidate_obj_count);
                    return utility::ExhaustionResult::CONTINUE;
                }
            }
            
            // At this point we've found it, check if it's a chunked array or not, and set a static variable
            if (!s_is_inlined_array && potential_max_chunks > 0 && potential_num_chunks > 0 && potential_max_chunks < 1000 && potential_num_chunks <= potential_max_chunks) {
                try {
                    SPDLOG_INFO("max_chunks: {}, num_chunks: {}", potential_max_chunks, potential_num_chunks);

                    bool any_failed = false;

                    void* obj_objects_ptr = potential_obj_obj_objects;

                    if (obj_objects_ptr != nullptr && ((uintptr_t)obj_objects_ptr & 1) != 0) {
                        obj_objects_ptr = (void*)((uintptr_t)obj_objects_ptr & ~uintptr_t(1));
                    }

                    for (auto i = 0; i < potential_num_chunks; ++i) {
                        auto potential_chunked_obj = *(void**)((uintptr_t)obj_objects_ptr + (i * sizeof(void*)));

                        if (potential_chunked_obj == nullptr || IsBadReadPtr(potential_chunked_obj, sizeof(void*))) {
                            SPDLOG_INFO("GUObjectArray failed to pass the chunked test");
                            any_failed = true;
                            break;
                        }
                    }

                    if (!any_failed) {
                        SPDLOG_INFO("GUObjectArray appears to be chunked [0x{:x}]", *displacement);
                        s_is_chunked = true;
                    } else {
                        SPDLOG_INFO("GUObjectArray appears to not be chunked (max_chunks: {}, num_chunks: {})", potential_max_chunks, potential_num_chunks);
                    }
                } catch(...) {
                    SPDLOG_ERROR("Failed to check if GUObjectArray is chunked");
                }
            } else if (!s_is_inlined_array) {
                SPDLOG_INFO("GUObjectArray appears to not be chunked (max_chunks: {}, num_chunks: {})", potential_max_chunks, potential_num_chunks);
            }

            // Make sure the GUObjectArray has a valid object count. It usually has at least thousands. Small counts are invalid.
            // This could change if we are trying to find the GUObjectArray right when the game starts.
            const auto potential_result = (FUObjectArray*)*displacement;
            const auto potential_object_count = potential_result->get_object_count();

            if (potential_object_count <= 10) {
                SPDLOG_INFO("Skipping potential GUObjectArray at 0x{:x} due to extremely small object count", *displacement);
                return utility::ExhaustionResult::CONTINUE;
            }

            // Now comes the real test, we need to check the entire size of the array and make sure that the pointers are valid
            // Locate the distance between FUObjectItems
            const auto first_item = potential_result->get_object(0);
            bool distance_determined = false;
            int32_t candidate_item_distance = 0;
            size_t candidate_object_offset = s_item_object_offset;

            // We used to increment by sizeof(void*) here but found that in extremely rare cases the
            // target game may have turned off the structure alignment which is supposed to pad the size up to sizeof(void*)
            // so we need to increment by 4 instead of sizeof(void*)
            for (auto i = sizeof(void*); i < 0x50; i += 4) try {
                const auto potential_next_item = (void*)((uintptr_t)first_item + i);
                for (const auto object_offset : {size_t(0), sizeof(void*)}) {
                    const auto potential_obj = *(void**)((uintptr_t)potential_next_item + object_offset);

                    // Make sure the "object" is valid
                    if (potential_obj == nullptr || IsBadReadPtr(potential_obj, sizeof(void*)) || ((uintptr_t)potential_obj & 1) != 0) {
                        continue;
                    }

                    // Now make sure the vtable is valid too
                    if (*(void**)potential_obj == nullptr || IsBadReadPtr(*(void**)potential_obj, sizeof(void*)) || ((uintptr_t)*(void**)potential_obj & 1) != 0) {
                        continue;
                    }

                    // Make sure the first virtual function exists
                    if (**(void***)potential_obj == nullptr || IsBadReadPtr(**(void***)potential_obj, sizeof(void*))) {
                        continue;
                    }

                    // Now make sure the next "object" is valid
                    // We check the second item because of the 4 byte stride
                    // when we used to do sizeof(void*), this was not necessary
                    // we don't want something on a 4 byte boundary that looks like a valid pointer but is actually not
                    const auto potential_next_next_item = (void*)((uintptr_t)potential_next_item + i);
                    const auto potential_next_obj = *(void**)((uintptr_t)potential_next_next_item + object_offset);

                    // Make sure the "object" is valid
                    if (potential_next_obj == nullptr || IsBadReadPtr(potential_next_obj, sizeof(void*)) || ((uintptr_t)potential_next_obj & 1) != 0) {
                        continue;
                    }
                    
                    // Now make sure the vtable is valid too
                    if (*(void**)potential_next_obj == nullptr || IsBadReadPtr(*(void**)potential_next_obj, sizeof(void*)) || ((uintptr_t)*(void**)potential_next_obj & 1) != 0) {
                        continue;
                    }

                    // Now make sure the first virtual function exists
                    if (**(void***)potential_next_obj == nullptr || IsBadReadPtr(**(void***)potential_next_obj, sizeof(void*))) {
                        continue;
                    }

                    SPDLOG_INFO("[FUObjectArray::get] FUObjectItem distance: 0x{:x}", i);
                    candidate_item_distance = i;
                    candidate_object_offset = object_offset;
                    distance_determined = true;
                    break;
                }

                if (distance_determined) {
                    break;
                }
            } catch(...) {
                continue; // we can try again.
            }

            if (!distance_determined) {
                SPDLOG_ERROR("[FUObjectArray::get] Failed to determine FUObjectItem distance for {:x}, skipping", *displacement);
                return utility::ExhaustionResult::CONTINUE;
            }

            s_item_distance = candidate_item_distance;
            s_item_object_offset = candidate_object_offset;
            s_item_flags_offset = candidate_object_offset == 0 ? sizeof(void*) : 0;
            SPDLOG_INFO("[FUObjectArray::get] FUObjectItem object offset: 0x{:x}", s_item_object_offset);

            // Validate sampled entries instead of requiring every slot to contain a valid UObject.
            // Newer builds can legitimately contain holes/invalid entries in the active range.
            constexpr int32_t target_samples = 2048;
            const int32_t sample_stride = potential_object_count > target_samples ? (potential_object_count / target_samples) : 1;
            int32_t examined_samples = 0;
            int32_t valid_samples = 0;

            for (auto i = 0; i < potential_object_count && examined_samples < target_samples; i += sample_stride) try {
                ++examined_samples;
                const auto potential_obj = potential_result->get_object(i);

                if (potential_obj == nullptr || IsBadReadPtr(potential_obj, sizeof(void*))) {
                    continue;
                }

                const auto obj = potential_obj->get_object();

                if (obj == nullptr || IsBadReadPtr(obj, sizeof(void*)) || ((uintptr_t)obj & 1) != 0) {
                    continue;
                }

                const auto vtable = *(void***)obj;

                if (vtable == nullptr || IsBadReadPtr(vtable, sizeof(void*)) || ((uintptr_t)vtable & 1) != 0) {
                    continue;
                }

                if (*vtable == nullptr || IsBadReadPtr(*vtable, sizeof(void*))) {
                    continue;
                }

                ++valid_samples;

                // Stop early once we've seen enough plausible UObject entries.
                if (valid_samples >= 64 && examined_samples >= 128) {
                    break;
                }
            } catch(...) {
                continue;
            }

            if (valid_samples < 16 || (valid_samples * 100) < examined_samples) {
                SPDLOG_ERROR("[FUObjectArray::get] Candidate {:x} failed sampled UObject validation (valid {}, sampled {}, count {})",
                    *displacement, valid_samples, examined_samples, potential_object_count);
                return utility::ExhaustionResult::CONTINUE;
            }

            SPDLOG_INFO("[FUObjectArray::get] Found GUObjectArray at 0x{:x}", *displacement);
            result = potential_result;
            candidate_guard.commit = true;
            return utility::ExhaustionResult::BREAK;
        });

        if (result == nullptr) {
            SPDLOG_ERROR("[FUObjectArray::get] Failed to find GUObjectArray");
            return nullptr;
        }

        // do an initial first pass as a test
        SPDLOG_INFO("[FUObjectArray::get] {} objects", result->get_object_count());

        try {
            if (auto item = result->get_object(0); item != nullptr) {
                if (item->get_object() != nullptr) {
                    const auto next_object_entry = result->get_object(1);
                    const auto next_object = next_object_entry != nullptr ? next_object_entry->get_object() : nullptr;
                    item->get_object()->update_offsets(next_object);
                }
            }
        } catch(...) {
            SPDLOG_ERROR("[FUObjectArray::get] Failed to update offsets");
        }

        // Check if we have the chunk size right...
        // For SOME reason UE 4.20 has 65 * 1024 instead of 64 * 1024 as the chunk size. What the hell?
        bool resolved_chunk_size = false;
        bool has_correct_internal_index_offset = true;
        bool all_match = s_is_chunked;

        // Double check on the first 1024 objects (chunk multiple) to make sure that the internal index is correct
        // So we can do our chunk size calculation
        for (auto i = 0; i < 1024; ++i) try {
            const auto item = result->get_object(i);

            if (item == nullptr) {
                continue;
            }

            const auto obj = item->get_object();

            if (obj == nullptr) {
                continue;
            }

            if (obj->get_internal_index() != i) {
                has_correct_internal_index_offset = false;
                SPDLOG_WARN("[FUObjectArray::get] Object at index {} does not have the correct internal index, cannot determine chunk size", i);
                break;
            }
        } catch(...) {
            SPDLOG_ERROR("[FUObjectArray::get] Failed to determine internal index offset");
            has_correct_internal_index_offset = false;
            all_match = false;
            break;
        }

        if (has_correct_internal_index_offset) {
            SPDLOG_INFO("[FUObjectArray::get] UObject::InternalIndex offset is correct");
        }

        if (s_is_chunked && has_correct_internal_index_offset) try {
            for (auto i = 0; i < result->get_object_count(); ++i) {
                const auto item = result->get_object(i);

                if (item == nullptr) {
                    continue;
                }

                const auto obj = item->get_object();

                if (obj == nullptr) {
                    continue;
                }

                const auto obj_internal_index = obj->get_internal_index();
                const auto object_at_index = result->get_object(obj_internal_index);

                if (object_at_index == nullptr) {
                    continue;
                }

                if (object_at_index->get_object() != obj) {
                    all_match = false;

                    SPDLOG_ERROR("[FUObjectArray::get] Object at index {} does not match object's internal index {}", i, obj_internal_index);
                    s_uses_different_chunk_size = true;
                    resolved_chunk_size = false; // If we end up coming here again
                    for (size_t j = 1; j <= 128; j++) try {
                        s_custom_objects_per_chunk = j * 1024;
                        const auto new_object_at_index = result->get_object(obj_internal_index);

                        if (new_object_at_index == nullptr) {
                            continue;
                        }

                        if (new_object_at_index->get_object() == obj) {
                            SPDLOG_INFO("[FUObjectArray::get] Found potential chunk size {} ({}), validating...", j * 1024, j);
                            resolved_chunk_size = true;
                            break;
                        }
                    } catch(...) {
                    }
                }
            }
        } catch(...) {
            SPDLOG_ERROR("[FUObjectArray::get] Exception occurred, failed to determine chunk size");
            resolved_chunk_size = false;
            all_match = false;
        }

        if (!resolved_chunk_size && s_is_chunked) {
            // Set it back to the default
            SPDLOG_WARN("[FUObjectArray::get] Failed to determine chunk size, defaulting to 64 * 1024");
            s_custom_objects_per_chunk = OBJECTS_PER_CHUNK;
            s_uses_different_chunk_size = false;
        } else if (resolved_chunk_size || all_match) { // Either a custom or default chunk size
            SPDLOG_INFO("[FUObjectArray::get] Successfully validated chunk size: {} ({} * 1024)", s_custom_objects_per_chunk, s_custom_objects_per_chunk / 1024);
        }

        return result;
    }();

    // after init func so we dont deadlock
    static bool once = true;

    if (once) {
        once = false;

        if (result == nullptr) {
            return nullptr;
        }

        ZoneScopedN("FUObjectArray::get static init phase 2");

        // Attempt to find the SuperStruct offset
        sdk::UClass::update_offsets();
        sdk::UStruct::update_offsets();
        sdk::UScriptStruct::update_offsets();
        sdk::UProperty::update_offsets();
        sdk::FStructProperty::update_offsets();
        sdk::FBoolProperty::update_offsets();
        sdk::FObjectProperty::update_offsets();
        sdk::FArrayProperty::update_offsets();
        sdk::FEnumProperty::update_offsets();
        sdk::FProperty::update_offsets();
        sdk::UFunction::update_offsets();
        //sdk::UObjectHashTables::get();

#ifdef TESTING_GUOBJECTARRAY
        try {
            const auto world = sdk::UEngine::get()->get_world();

            SPDLOG_INFO("[FUObjectArray::get] World: 0x{:x}", (uintptr_t)world);

            // Testing caching
            const auto world2 = sdk::UEngine::get()->get_world();

            SPDLOG_INFO("[FUObjectArray::get] World2: 0x{:x}", (uintptr_t)world2);

            const auto world_name = world->get_full_name();
            SPDLOG_INFO("[FUObjectArray::get] World name: {}", utility::narrow(world_name));

            const auto player_controller = sdk::UGameplayStatics::get()->get_player_controller(world, 0);
            SPDLOG_INFO("[FUObjectArray::get] PlayerController: 0x{:x}", (uintptr_t)player_controller);

            const auto pawn = sdk::UEngine::get()->get_localpawn(0);
            SPDLOG_INFO("[FUObjectArray::get] Pawn: 0x{:x}", (uintptr_t)pawn);

            if (player_controller != nullptr) {
                SPDLOG_INFO("[FUObjectArray::get] Pawn2: 0x{:x}", (uintptr_t)player_controller->get_acknowledged_pawn());
            }   
        } catch(...) {
            SPDLOG_ERROR("[FUObjectArray::get] Unknown exception occurred while performing tests on GUObjectArray");
        }

        std::unordered_set<std::wstring> possible_field_types{};

        const auto class_t = sdk::UClass::static_class();

        for (auto i = 0; i < result->get_object_count(); ++i) try {
            const auto item = result->get_object(i);
            if (item == nullptr) {
                continue;
            }
            
            const auto obj = (sdk::UObject*)item->get_object();

            if (obj == nullptr) {
                continue;
            }

            if (!obj->is_a(class_t)) {
                continue;
            }

            const auto c = (sdk::UClass*)obj;

            for (auto f = c->get_child_properties(); f != nullptr; f = f->get_next()) {
                // TODO: the other one
                if (FField::is_ufield_only()) {
                    const auto ufield = (sdk::UField*)f;
                    const auto f_class = ufield->get_class();

                    if (f_class == nullptr) {
                        continue;
                    }

                    const auto f_class_name = f_class->get_full_name();

                    if (!possible_field_types.contains(f_class_name)) {
                        SPDLOG_INFO("[FUObjectArray::get] Possible field type: {}", utility::narrow(f_class_name));
                        possible_field_types.insert(f_class_name);
                    }
                } else {
                    const auto f_class = f->get_class();

                    if (f_class == nullptr) {
                        continue;
                    }

                    const auto f_class_name = f_class->get_name().to_string();

                    if (!possible_field_types.contains(f_class_name)) {
                        SPDLOG_INFO("[FUObjectArray::get] Possible field type: {}", utility::narrow(f_class_name));
                        possible_field_types.insert(f_class_name);
                    }
                }
            }
        } catch(...) {
            continue;
        }

        /*for (auto i = 0; i < result->get_object_count(); ++i) try {
            auto item = result->get_object(i);
            if (item == nullptr) {
                continue;
            }
            
            auto obj = *(sdk::UObjectBase**)item;

            if (obj == nullptr || IsBadReadPtr(obj, sizeof(void*))) {
                continue;
            }

            try {
                const auto name = obj->get_full_name();

                SPDLOG_INFO("{} {}", i, utility::narrow(name));
            } catch(...) {
                SPDLOG_ERROR("Failed to get name {}", i);
            }
        } catch(...) {
            SPDLOG_ERROR("[FUObjectArray::get] Exception: failed to get object {}", i);
        }*/
#endif
    };

    return result;
} catch(...) {
    static bool once = true;
    if (once) {
        SPDLOG_ERROR("[FUObjectArray::get] Failed to get GUObjectArray, prevented a crash");
        once = false;
    }

    return nullptr;
}
}
