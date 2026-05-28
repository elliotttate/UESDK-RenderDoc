#include <algorithm>
#include <array>
#include <unordered_map>
#include <unordered_set>
#include <shared_mutex>

#include <spdlog/spdlog.h>
#include <utility/Scan.hpp>
#include <utility/String.hpp>
#include <utility/Module.hpp>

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
#include "FProperty.hpp"
#include "FStructProperty.hpp"
#include "FBoolProperty.hpp"
#include "FObjectProperty.hpp"
#include "FArrayProperty.hpp"
#include "FEnumProperty.hpp"
#include "UObjectHashTables.hpp"
#include "UObjectArray.hpp"
#include "Utility.hpp"

namespace sdk {
void apply_ue56_pdb_layout_preset() {
    // Deadzone Rogue is UE 5.6.1 and the retail UObject probing path can walk a
    // bad FName/Outer layout before the engine PDB-known values are applied.
    UObjectBase::s_object_flags_offset = 0x08;
    UObjectBase::s_internal_index_offset = 0x0C;
    UObjectBase::s_class_private_offset = 0x10;
    UObjectBase::s_fname_offset = 0x18;
    UObjectBase::s_outer_private_offset = 0x28;
    UObjectBase::s_attempted_update_offsets = true;

    // UE 5.6.1 reflection layout from UnrealEditor-Engine.pdb.
    UField::s_next_offset = 0x30;
    UField::s_attempted_update_offsets = true;

    UStruct::s_super_struct_offset = 0x38;
    UStruct::s_children_offset = 0x40;
    UStruct::s_child_properties_offset = 0x48;
    UStruct::s_properties_size_offset = 0x50;
    UStruct::s_min_alignment_offset = 0x54;
    UStruct::s_attempted_update_offsets = true;

    UClass::s_default_object_offset = 0x160;
    UClass::s_attempted_update_offsets = true;

    UScriptStruct::s_struct_ops_offset = 0xD8;
    UScriptStruct::s_attempted_update_offsets = true;

    FField::s_class_offset = 0x08;
    FField::s_next_offset = 0x18;
    FField::s_name_offset = 0x20;
    FField::s_uses_ufield_only = false;
    FField::s_attempted_update_offsets = true;
    FFieldClass::s_name_offset = 0x00;

    FProperty::s_property_flags_offset = 0x40;
    FProperty::s_offset_offset = 0x50;
    FProperty::s_attempted_update_offsets = true;

    UProperty::s_offset_offset = 0x50;
    UProperty::s_attempted_update_offsets = true;

    UFunction::s_function_flags_offset = 0xD0;
    UFunction::s_native_function_offset = 0x100;
    UFunction::s_attempted_update_offsets = true;

    FName::s_checked_case_preserving = true;
}

namespace {
bool should_use_deadzone_ue56_pdb_layout() {
    static const bool result = []() {
        const auto exe_path = utility::get_module_pathw(utility::get_executable());
        return exe_path && exe_path->find(L"DeadzoneSteam-Win64-Shipping") != std::wstring::npos;
    }();

    return result;
}

bool is_plausible_uobject(const sdk::UObjectBase* object) {
    if (object == nullptr || (uintptr_t)object < 0x10000 || ((uintptr_t)object & (sizeof(void*) - 1)) != 0) {
        return false;
    }

    if (IsBadReadPtr(object, sizeof(void*))) {
        return false;
    }

    const auto vtable = *(void* const*)object;

    if (vtable == nullptr || (uintptr_t)vtable < 0x10000 || IsBadReadPtr(vtable, sizeof(void*))) {
        return false;
    }

    const auto vfunc = *(void* const*)vtable;
    return vfunc != nullptr && !IsBadReadPtr(vfunc, sizeof(void*));
}

sdk::UObjectBase* get_valid_object(const FUObjectItem* item) {
    if (item == nullptr) {
        return nullptr;
    }

    const auto object = item->get_object();
    return is_plausible_uobject(object) ? object : nullptr;
}

sdk::UObjectBase* find_next_initialized_object(FUObjectArray* array, int32_t start_index) {
    if (array == nullptr) {
        return nullptr;
    }

    const auto object_count = std::min<int32_t>(array->get_object_count(), start_index + 128);

    sdk::UObjectBase* first_initialized{};

    for (auto i = start_index; i < object_count; ++i) {
        const auto item = array->get_object(i);
        const auto object = get_valid_object(item);

        if (object == nullptr) {
            continue;
        }

        if (object->has_uninitialized_native_name()) {
            continue;
        }

        if (first_initialized == nullptr) {
            first_initialized = object;
        }

        if (object->get_name_safe() == L"Object") {
            return object;
        }
    }

    return first_initialized;
}
}

UObjectBase* FUObjectItem::get_object() const {
    return *(UObjectBase* const*)((uintptr_t)this + FUObjectArray::get_item_object_offset());
}

uint32_t FUObjectItem::get_flags() const {
    if (FUObjectArray::uses_flags_and_refcount_layout()) {
        return (uint32_t)(*(const uint64_t*)((uintptr_t)this + FUObjectArray::get_item_flags_offset()) >> 32);
    }

    return *(const uint32_t*)((uintptr_t)this + FUObjectArray::get_item_flags_offset());
}

int32_t FUObjectItem::get_cluster_index() const {
    return *(const int32_t*)((uintptr_t)this + FUObjectArray::get_item_cluster_index_offset());
}

int32_t FUObjectItem::get_serial_number() const {
    return *(const int32_t*)((uintptr_t)this + FUObjectArray::get_item_serial_number_offset());
}

bool FUObjectItem::compare_exchange_flags(uint32_t expected, uint32_t desired) {
    if (FUObjectArray::uses_flags_and_refcount_layout()) {
        auto storage = (volatile LONG64*)((uintptr_t)this + FUObjectArray::get_item_flags_offset());
        const auto current = *(volatile LONG64*)storage;
        const auto low_bits = (uint64_t)current & 0xFFFFFFFFULL;
        const auto expected_value = low_bits | ((uint64_t)expected << 32);
        const auto desired_value = low_bits | ((uint64_t)desired << 32);
        return _InterlockedCompareExchange64(storage, (LONG64)desired_value, (LONG64)expected_value) == (LONG64)expected_value;
    }

    auto storage = (volatile LONG*)((uintptr_t)this + FUObjectArray::get_item_flags_offset());
    return _InterlockedCompareExchange(storage, (LONG)desired, (LONG)expected) == (LONG)expected;
}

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

            if (item != nullptr && item->get_object() == cached.instance && is_plausible_uobject(cached.instance) && *(void**)cached.instance == cached.vtable) {
                return cached.instance;
            }
        }
    }

    for (auto i = 0; i < objs->get_object_count(); ++i) {
        const auto item = objs->get_object(i);
        if (item == nullptr) {
            continue;
        }

        const auto object = get_valid_object(item);

        if (object == nullptr) {
            continue;
        }

        if (object->has_uninitialized_native_name()) {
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

void FUObjectArray::initialize_item_layout() {
    static bool initialized{};

    if (initialized) {
        return;
    }

    initialized = true;

    const auto version = sdk::get_file_version_info();
    const auto major = HIWORD(version.dwFileVersionMS);
    const auto minor = LOWORD(version.dwFileVersionMS);

    if (major > 5 || (major == 5 && minor >= 7)) {
        s_uses_flags_and_refcount_layout = true;
        s_item_object_offset = 0x8;
        s_item_flags_offset = 0x0;
        s_item_serial_number_offset = 0x10;
        s_item_cluster_index_offset = 0x14;
        s_item_distance = 0x18;

        SPDLOG_INFO("[FUObjectArray] Using UE5.7+ FUObjectItem layout (object=0x{:x}, flags64=0x{:x}, serial=0x{:x}, cluster=0x{:x}, size=0x{:x})",
            s_item_object_offset, s_item_flags_offset, s_item_serial_number_offset, s_item_cluster_index_offset, s_item_distance);
        return;
    }

    s_uses_flags_and_refcount_layout = false;
    s_item_object_offset = 0x0;
    s_item_flags_offset = 0x8;
    s_item_cluster_index_offset = 0xC;
    s_item_serial_number_offset = 0x10;
    s_item_distance = 0x18;

    SPDLOG_INFO("[FUObjectArray] Using legacy FUObjectItem layout (object=0x{:x}, flags=0x{:x}, cluster=0x{:x}, serial=0x{:x}, size=0x{:x})",
        s_item_object_offset, s_item_flags_offset, s_item_cluster_index_offset, s_item_serial_number_offset, s_item_distance);
}

FUObjectArray* FUObjectArray::get() try {
    static auto result = []() -> FUObjectArray* {
        ZoneScopedN("sdk::FUObjectArray::get static init");
        SPDLOG_INFO("[FUObjectArray::get] Searching for FUObjectArray...");
        initialize_item_layout();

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

        std::unordered_set<uintptr_t> tested_candidates{};

        auto try_validate_candidate = [&](uintptr_t candidate_base) -> bool {
            if (result != nullptr) {
                return true;
            }

            if (candidate_base < 0x10000) {
                return false;
            }

            if ((candidate_base & (sizeof(void*) - 1)) != 0) {
                SPDLOG_DEBUG("Skipping potential GUObjectArray at 0x{:x} due to odd alignment", candidate_base);
                return false;
            }

            if (!tested_candidates.insert(candidate_base).second) {
                return false;
            }

            if (IsBadReadPtr((void*)candidate_base, 0x30)) {
                return false;
            }

            int32_t& potential_obj_first_gc_index = *(int32_t*)(candidate_base + 0x0);
            int32_t& potential_obj_last_non_gc_index = *(int32_t*)(candidate_base + 0x4);
            int32_t& potential_obj_max_objects_not_consid_by_gc = *(int32_t*)(candidate_base + 0x8);
            bool& potential_obj_is_open_for_disregard_for_gc = *(bool*)(candidate_base + 0xC);

            void*& potential_obj_obj_objects = *(void**)(candidate_base + 0x10);
            int32_t& potential_obj_obj_max = *(int32_t*)(candidate_base + 0x18);
            int32_t& potential_obj_obj_count = *(int32_t*)(candidate_base + 0x1C);

            void*& potential_pre_allocated_objects = *(void**)(candidate_base + 0x18);
            int32_t& potential_chunked_obj_max = *(int32_t*)(candidate_base + 0x20);
            int32_t& potential_chunked_obj_count = *(int32_t*)(candidate_base + 0x24);
            int32_t& potential_max_chunks = *(int32_t*)(candidate_base + 0x28);
            int32_t& potential_num_chunks = *(int32_t*)(candidate_base + 0x2C);

            const auto check_inlined_array = [&]() -> bool {
                constexpr auto inlined_count_offs = OBJECTS_OFFSET + (MAX_INLINED_CHUNKS * sizeof(void*));

                if (IsBadReadPtr((void*)candidate_base, inlined_count_offs + 8)) {
                    return false;
                }

                const auto count = *(int32_t*)(candidate_base + inlined_count_offs);
                const auto chunk_count = *(int32_t*)(candidate_base + inlined_count_offs + 4);

                if (count > 0 && chunk_count > 0 && chunk_count < MAX_INLINED_CHUNKS) {
                    SPDLOG_INFO("Checking potential GUObjectArray at 0x{:x} with inlined count of {} and chunk count of {}", candidate_base, count, chunk_count);

                    for (int32_t i = 0; i < chunk_count; ++i) {
                        const auto potential_chunk = *(void**)(candidate_base + OBJECTS_OFFSET + (i * sizeof(void*)));

                        if (potential_chunk == nullptr || IsBadReadPtr(potential_chunk, sizeof(void*))) {
                            return false;
                        }

                        const auto potential_obj = *(void**)potential_chunk;

                        if (potential_obj == nullptr || IsBadReadPtr(potential_obj, sizeof(void*))) {
                            return false;
                        }
                    }

                    for (int32_t i = chunk_count; i < MAX_INLINED_CHUNKS; ++i) {
                        const auto potential_chunk = *(void**)(candidate_base + OBJECTS_OFFSET + (i * sizeof(void*)));

                        if (potential_chunk != nullptr) {
                            return false;
                        }
                    }

                    return true;
                }

                return false;
            };

            const bool candidate_is_inlined_array = check_inlined_array();
            bool candidate_is_chunked = false;

            if (candidate_is_inlined_array) {
                SPDLOG_INFO("GUObjectArray appears to be inlined (<= 4.10)");
            }

            if (!candidate_is_inlined_array) {
                if (potential_obj_first_gc_index < -1 || potential_obj_last_non_gc_index < -1 || potential_obj_max_objects_not_consid_by_gc < -1) {
                    SPDLOG_DEBUG("Skipping potential GUObjectArray at 0x{:x} due to negative values", candidate_base);
                    return false;
                }

                if (*(uint8_t*)&potential_obj_is_open_for_disregard_for_gc > 1) {
                    SPDLOG_DEBUG("Skipping potential GUObjectArray at 0x{:x} due to invalid boolean", candidate_base);
                    return false;
                }

                if (potential_obj_obj_objects == nullptr || IsBadReadPtr(potential_obj_obj_objects, sizeof(void*))) {
                    SPDLOG_DEBUG("Skipping potential GUObjectArray at 0x{:x} due to invalid pointer", candidate_base);
                    return false;
                }

                if (potential_max_chunks > 0 && potential_num_chunks > 0 && potential_max_chunks < 1000 && potential_num_chunks <= potential_max_chunks) {
                    try {
                        SPDLOG_INFO("max_chunks: {}, num_chunks: {}", potential_max_chunks, potential_num_chunks);

                        bool any_failed = false;

                        for (auto i = 0; i < potential_num_chunks; ++i) {
                            auto potential_chunked_obj = *(void**)((uintptr_t)potential_obj_obj_objects + (i * sizeof(void*)));

                            if (potential_chunked_obj == nullptr || IsBadReadPtr(potential_chunked_obj, sizeof(void*))) {
                                SPDLOG_INFO("GUObjectArray failed to pass the chunked test");
                                any_failed = true;
                                break;
                            }
                        }

                        if (!any_failed) {
                            SPDLOG_INFO("GUObjectArray appears to be chunked [0x{:x}]", candidate_base);
                            candidate_is_chunked = true;
                        } else {
                            SPDLOG_INFO("GUObjectArray appears to not be chunked (max_chunks: {}, num_chunks: {})", potential_max_chunks, potential_num_chunks);
                        }
                    } catch(...) {
                        SPDLOG_ERROR("Failed to check if GUObjectArray is chunked");
                    }
                } else {
                    SPDLOG_INFO("GUObjectArray appears to not be chunked (max_chunks: {}, num_chunks: {})", potential_max_chunks, potential_num_chunks);
                }
            }

            const auto get_candidate_object_count = [&]() -> int32_t {
                if (candidate_is_inlined_array) {
                    constexpr auto offs = OBJECTS_OFFSET + (MAX_INLINED_CHUNKS * sizeof(void*));
                    return *(int32_t*)(candidate_base + offs);
                }

                if (candidate_is_chunked) {
                    return potential_chunked_obj_count;
                }

                return potential_obj_obj_count;
            };

            const auto get_candidate_objects_ptr = [&]() -> void* {
                if (candidate_is_inlined_array) {
                    return (void*)(candidate_base + OBJECTS_OFFSET);
                }

                return potential_obj_obj_objects;
            };

            const auto get_candidate_item = [&](int32_t index, int32_t item_distance) -> FUObjectItem* {
                if (index < 0) {
                    return nullptr;
                }

                if (candidate_is_inlined_array) {
                    const auto chunk_index = index / OBJECTS_PER_CHUNK_INLINED;
                    const auto chunk_offset = index % OBJECTS_PER_CHUNK_INLINED;
                    const auto chunk = *(void**)((uintptr_t)get_candidate_objects_ptr() + (chunk_index * sizeof(void*)));

                    if (chunk == nullptr) {
                        return nullptr;
                    }

                    return (FUObjectItem*)((uintptr_t)chunk + (chunk_offset * item_distance));
                }

                if (candidate_is_chunked) {
                    const auto chunk_index = index / OBJECTS_PER_CHUNK;
                    const auto chunk_offset = index % OBJECTS_PER_CHUNK;
                    const auto chunk = *(void**)((uintptr_t)get_candidate_objects_ptr() + (chunk_index * sizeof(void*)));

                    if (chunk == nullptr) {
                        return nullptr;
                    }

                    return (FUObjectItem*)((uintptr_t)chunk + (chunk_offset * item_distance));
                }

                return (FUObjectItem*)((uintptr_t)get_candidate_objects_ptr() + (index * item_distance));
            };

            const auto first_item = get_candidate_item(0, s_item_distance);

            if (first_item == nullptr || IsBadReadPtr(first_item, get_item_object_offset() + sizeof(void*))) {
                SPDLOG_DEBUG("Skipping potential GUObjectArray at 0x{:x} due to invalid pointer @ first item", candidate_base);
                return false;
            }

            const auto first_object = first_item->get_object();

            if (!is_plausible_uobject(first_object)) {
                SPDLOG_DEBUG("Skipping potential GUObjectArray at 0x{:x} due to invalid pointer @ first object", candidate_base);
                return false;
            }

            const auto object_count = get_candidate_object_count();

            if (object_count <= 10) {
                SPDLOG_DEBUG("Skipping potential GUObjectArray at 0x{:x} due to extremely small object count", candidate_base);
                return false;
            }

            auto candidate_item_distance = s_item_distance;
            bool distance_determined = false;

            for (auto i = sizeof(void*); i < 0x50; i += 4) try {
                const auto potential_next_item = (void*)((uintptr_t)first_item + i);
                const auto potential_obj = *(void**)((uintptr_t)potential_next_item + get_item_object_offset());

                if (potential_obj == nullptr || IsBadReadPtr(potential_obj, sizeof(void*)) || ((uintptr_t)potential_obj & 1) != 0) {
                    continue;
                }

                if (*(void**)potential_obj == nullptr || IsBadReadPtr(*(void**)potential_obj, sizeof(void*)) || ((uintptr_t)*(void**)potential_obj & 1) != 0) {
                    continue;
                }

                if (**(void***)potential_obj == nullptr || IsBadReadPtr(**(void***)potential_obj, sizeof(void*))) {
                    continue;
                }

                const auto potential_next_next_item = (void*)((uintptr_t)potential_next_item + i);
                const auto potential_next_obj = *(void**)((uintptr_t)potential_next_next_item + get_item_object_offset());

                if (potential_next_obj == nullptr || IsBadReadPtr(potential_next_obj, sizeof(void*)) || ((uintptr_t)potential_next_obj & 1) != 0) {
                    continue;
                }

                if (*(void**)potential_next_obj == nullptr || IsBadReadPtr(*(void**)potential_next_obj, sizeof(void*)) || ((uintptr_t)*(void**)potential_next_obj & 1) != 0) {
                    continue;
                }

                if (**(void***)potential_next_obj == nullptr || IsBadReadPtr(**(void***)potential_next_obj, sizeof(void*))) {
                    continue;
                }

                SPDLOG_INFO("[FUObjectArray::get] FUObjectItem distance: 0x{:x}", i);
                candidate_item_distance = i;
                distance_determined = true;
                break;
            } catch(...) {
                continue;
            }

            if (!distance_determined) {
                SPDLOG_ERROR("[FUObjectArray::get] Failed to determine FUObjectItem distance for {:x}, skipping", candidate_base);
                return false;
            }

            const auto validation_count = std::min<int32_t>(object_count, 1024);

            for (auto i = 0; i < validation_count; ++i) try {
                const auto item = get_candidate_item(i, candidate_item_distance);

                if (item == nullptr || IsBadReadPtr(item, sizeof(void*))) {
                    SPDLOG_ERROR("[FUObjectArray::get] Failed to read potential object at index {} for {:x}, skipping", i, candidate_base);
                    return false;
                }

                const auto potential_obj = item->get_object();

                if (potential_obj != nullptr && !is_plausible_uobject(potential_obj)) {
                    SPDLOG_ERROR("[FUObjectArray::get] Failed to validate potential object at index {} for {:x}, skipping", i, candidate_base);
                    return false;
                }
            } catch(...) {
                SPDLOG_ERROR("[FUObjectArray::get] Failed to read potential object at index {} for {:x}, skipping (exception)", i, candidate_base);
                return false;
            }

            s_is_inlined_array = candidate_is_inlined_array;
            s_is_chunked = candidate_is_chunked;
            s_item_distance = candidate_item_distance;

            SPDLOG_INFO("[FUObjectArray::get] Found GUObjectArray at 0x{:x}", candidate_base);
            result = (FUObjectArray*)candidate_base;
            return true;
        };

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

            static constexpr std::array<uint32_t, 11> candidate_member_offsets{
                0x0, 0x4, 0x8, 0xC, 0x10, 0x18, 0x1C, 0x20, 0x24, 0x28, 0x2C
            };

            for (const auto offset : candidate_member_offsets) {
                if (*displacement < offset) {
                    continue;
                }

                if (try_validate_candidate(*displacement - offset)) {
                    return utility::ExhaustionResult::BREAK;
                }
            }

            return utility::ExhaustionResult::CONTINUE;
        });

        if (result == nullptr) {
            SPDLOG_ERROR("[FUObjectArray::get] Failed to find GUObjectArray");
            return nullptr;
        }

        // do an initial first pass as a test
        SPDLOG_INFO("[FUObjectArray::get] {} objects", result->get_object_count());

        const auto using_deadzone_ue56_pdb_layout = should_use_deadzone_ue56_pdb_layout();

        if (using_deadzone_ue56_pdb_layout) {
            apply_ue56_pdb_layout_preset();
            SPDLOG_WARN("[Deadzone][UESDK] Applied UE5.6.1 PDB-known UObject/reflection layout; skipping unsafe runtime offset bruteforce");
        } else {
            try {
                if (auto item = result->get_object(0); item != nullptr) {
                    if (const auto object = get_valid_object(item); object != nullptr) {
                        const auto next_object = find_next_initialized_object(result, 1);
                        object->update_offsets(next_object);
                    }
                }
            } catch(...) {
                SPDLOG_ERROR("[FUObjectArray::get] Failed to update offsets");
            }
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

            const auto obj = get_valid_object(item);

            if (obj == nullptr) {
                continue;
            }

            if (obj->has_uninitialized_native_name()) {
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

                const auto obj = get_valid_object(item);

                if (obj == nullptr) {
                    continue;
                }

                if (obj->has_uninitialized_native_name()) {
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

        if (should_use_deadzone_ue56_pdb_layout()) {
            apply_ue56_pdb_layout_preset();
            SPDLOG_WARN("[Deadzone][UESDK] Skipping phase-2 reflection bruteforce; using UE5.6.1 PDB-known layout");
            return result;
        }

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
            
            const auto obj = (sdk::UObject*)get_valid_object(item);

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
