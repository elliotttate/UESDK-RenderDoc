#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <unordered_set>

#include <spdlog/spdlog.h>
#include <windows.h>

#include <utility/Module.hpp>
#include <tracy/Tracy.hpp>

#include "StereoStuff.hpp"

// The first pointer returned that we run into
// that has a vtable pointing into d3d11 or d3d12.dll
// is GetNativeResource.
void* FRHITexture::get_native_resource() const {
    static std::optional<uintptr_t> offset_to_resource{}; // for older UE wrappers around native resources
    static std::optional<size_t> vtable_index{};
    static uint64_t last_resolve_attempt_ms{};

    constexpr uint64_t RESOLVE_RETRY_INTERVAL_MS = 1000;

    auto is_vtable_d3d = [](std::string_view module_path_lower) {
        return module_path_lower.ends_with("d3d11.dll") ||
               module_path_lower.ends_with("d3d12.dll") ||
               module_path_lower.ends_with("d3d12core.dll") ||
               module_path_lower.ends_with("dxgi.dll") ||
               module_path_lower.ends_with("d3d12sdklayers.dll") ||
               module_path_lower.ends_with("d3d11_1sdklayers.dll") ||
               module_path_lower.ends_with("d3d11_2sdklayers.dll") ||
               module_path_lower.ends_with("d3d11_3sdklayers.dll") ||
               module_path_lower.ends_with("d3d11on12.dll");
    };

    auto should_resolve_now = [&]() {
        if (vtable_index) {
            return false;
        }

        const auto now = GetTickCount64();
        return last_resolve_attempt_ms == 0 || (now - last_resolve_attempt_ms) >= RESOLVE_RETRY_INTERVAL_MS;
    };

    auto try_get_module_path_lower = [&](void* object) -> std::optional<std::string> {
        if (object == nullptr || IsBadReadPtr(object, sizeof(void*))) {
            return std::nullopt;
        }

        const auto potential_vtable = *(void**)object;
        if (potential_vtable == nullptr || IsBadReadPtr(potential_vtable, sizeof(void*))) {
            return std::nullopt;
        }

        const auto module_within = utility::get_module_within(potential_vtable);
        if (!module_within) {
            return std::nullopt;
        }

        const auto module_path = utility::get_module_path(*module_within);
        if (!module_path) {
            return std::nullopt;
        }

        auto module_path_lower = std::string(*module_path);
        std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);
        return module_path_lower;
    };

    auto try_resolve_direct_or_wrapped = [&](void* candidate, std::array<uint8_t, 0x100>& filler_data) -> bool {
        constexpr uintptr_t WRAPPED_RESOURCE_SCAN_END = 0x80;

        auto try_direct = [&](void* ptr) -> bool {
            const auto module_path_lower = try_get_module_path_lower(ptr);
            return module_path_lower && is_vtable_d3d(*module_path_lower);
        };

        const auto out_ptr = *(void**)filler_data.data();
        const auto out_begin = (uintptr_t)filler_data.data();
        const auto out_end = out_begin + filler_data.size();
        const auto candidate_addr = (uintptr_t)candidate;
        const auto candidate_points_into_out_buffer = candidate_addr >= out_begin && candidate_addr < out_end;

        if (try_direct(candidate)) {
            offset_to_resource.reset();
            return true;
        }

        // Some variants return a pointer to the output payload itself.
        if (candidate_points_into_out_buffer && try_direct(out_ptr)) {
            offset_to_resource.reset();
            return true;
        }

        // Other variants write through the out parameter while returning an unrelated status/wrapper.
        if (try_direct(out_ptr)) {
            offset_to_resource.reset();
            return true;
        }

        // Old UE can return a wrapper object that stores the real resource deeper inside.
        for (uintptr_t offset = sizeof(void*); offset <= WRAPPED_RESOURCE_SCAN_END; offset += sizeof(void*)) {
            if (candidate == nullptr || IsBadReadPtr((void*)((uintptr_t)candidate + offset), sizeof(void*))) {
                continue;
            }

            const auto wrapped = *(void**)((uintptr_t)candidate + offset);
            const auto wrapped_module_path_lower = try_get_module_path_lower(wrapped);

            if (wrapped_module_path_lower && is_vtable_d3d(*wrapped_module_path_lower)) {
                SPDLOG_INFO("Found wrapped resource at offset {}", offset);
                offset_to_resource = offset;
                return true;
            }
        }

        // Some wrappers return in-place structs where the first pointer-sized field is the object.
        if (try_direct(out_ptr)) {
            offset_to_resource.reset();
            return true;
        }

        return false;
    };

    if (should_resolve_now()) {
        ZoneScopedN("FRHITexture::get_native_resource static init");
        SPDLOG_INFO("Attempting to get vtable index for FRHITexture::GetNativeResource");
        last_resolve_attempt_ms = GetTickCount64();
        vtable_index.reset();
        offset_to_resource.reset();

        constexpr size_t VTABLE_SCAN_START = 2;
        constexpr size_t VTABLE_SCAN_END = 96;
        const auto vtable = *(void* (***)(const FRHITexture*, void*))this;

        if (vtable != nullptr) {
            const auto vtable_module = utility::get_module_within(vtable);

            if (vtable_module) {
                SPDLOG_INFO(" Vtable: {:x} (rel {:x})", (uintptr_t)vtable, (uintptr_t)vtable - (uintptr_t)*vtable_module);
            } else {
                SPDLOG_INFO(" Vtable: {:x} (could not detect module)", (uintptr_t)vtable);
            }

            std::unordered_set<uintptr_t> seen_functions{};

            for (size_t i = VTABLE_SCAN_START; i < VTABLE_SCAN_END; ++i) {
                const auto func = vtable[i];

                if (func == nullptr) {
                    continue;
                }

                if (!seen_functions.insert((uintptr_t)func).second) {
                    // Repeated pointers are common in UE vtables; keep scanning.
                    continue;
                }

                if (IsBadReadPtr(func, 1)) {
                    SPDLOG_WARN("Skipping bad function pointer at index {}", i);
                    continue;
                }

                std::array<uint8_t, 0x100> filler_data{};
                void* potential_resource{};

                try {
                    potential_resource = func(this, filler_data.data());
                } catch (...) {
                    SPDLOG_WARN("Encountered exception when calling function at index {}", i);
                    continue;
                }

                if (try_resolve_direct_or_wrapped(potential_resource, filler_data)) {
                    SPDLOG_INFO("Found vtable index {} for FRHITexture::GetNativeResource", i);
                    vtable_index = i;
                    break;
                }
            }
        } else {
            SPDLOG_ERROR("FRHITexture vtable is null");
        }

        if (!vtable_index) {
            SPDLOG_WARN("Failed to resolve FRHITexture::GetNativeResource vtable index; will retry.");
        }
    }

    if (!vtable_index) {
        return nullptr;
    }

    const auto vtable = *(void* (***)(const FRHITexture*, void*))this;

    if (vtable == nullptr) {
        vtable_index.reset();
        offset_to_resource.reset();
        return nullptr;
    }

    const auto func = vtable[*vtable_index];

    if (func == nullptr || IsBadReadPtr(func, 1)) {
        vtable_index.reset();
        offset_to_resource.reset();
        return nullptr;
    }

    std::array<uint8_t, 0x100> filler_data{};
    void* result{};
    try {
        result = func(this, filler_data.data());
    } catch (...) {
        vtable_index.reset();
        offset_to_resource.reset();
        return nullptr;
    }

    const auto out_ptr = *(void**)filler_data.data();
    const auto out_begin = (uintptr_t)filler_data.data();
    const auto out_end = out_begin + filler_data.size();
    const auto result_addr = (uintptr_t)result;
    const auto result_points_into_out_buffer = result_addr >= out_begin && result_addr < out_end;

    auto is_direct_native = [&](void* ptr) -> bool {
        const auto module_path_lower = try_get_module_path_lower(ptr);
        return module_path_lower && is_vtable_d3d(*module_path_lower);
    };

    // Some implementations return the output buffer itself; promote the real native pointer.
    if (result_points_into_out_buffer) {
        result = out_ptr;
    }

    // Some implementations write through an out-arg and return a wrapper/status.
    if ((result == nullptr || !is_direct_native(result)) && is_direct_native(out_ptr)) {
        result = out_ptr;
    }

    if (result == nullptr) {
        vtable_index.reset();
        offset_to_resource.reset();
        return nullptr;
    }

    if (offset_to_resource) {
        const auto resource_ptr_location = (void**)((uintptr_t)result + *offset_to_resource);
        if (IsBadReadPtr(resource_ptr_location, sizeof(void*))) {
            vtable_index.reset();
            offset_to_resource.reset();
            return nullptr;
        }
        return *resource_ptr_location;
    }

    return result;
}

void FRHITexture2D::set_vtable(void* vtable) {
    FRHITexture2D::s_vtable = vtable;
}

void* FRHITexture2D::get_vtable() {
    return FRHITexture2D::s_vtable;
}
