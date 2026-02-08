#include <algorithm>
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
    static bool vtable_index_resolved{false};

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

    if (!vtable_index_resolved) {
        ZoneScopedN("FRHITexture::get_native_resource static init");
        SPDLOG_INFO("Attempting to get vtable index for FRHITexture::GetNativeResource");

        constexpr size_t VTABLE_SCAN_START = 2;
        constexpr size_t VTABLE_SCAN_END = 96;
        constexpr uintptr_t WRAPPED_RESOURCE_SCAN_END = 0x80;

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
                    SPDLOG_INFO("Reached null vtable entry at index {}", i);
                    break;
                }

                if (!seen_functions.insert((uintptr_t)func).second) {
                    SPDLOG_INFO("Reached repeated vtable entry at index {}", i);
                    break;
                }

                if (IsBadReadPtr(func, 1)) {
                    SPDLOG_WARN("Skipping bad function pointer at index {}", i);
                    continue;
                }

                uint8_t filler_data[0x100]{};
                void* potential_resource{};

                try {
                    potential_resource = func(this, &filler_data);
                } catch (...) {
                    SPDLOG_WARN("Encountered exception when calling function at index {}", i);
                    continue;
                }

                auto module_path_lower = try_get_module_path_lower(potential_resource);

                if (module_path_lower && is_vtable_d3d(*module_path_lower)) {
                    SPDLOG_INFO("Found vtable index {} for FRHITexture::GetNativeResource", i);
                    vtable_index = i;
                    break;
                }

                // Old UE can return a wrapper object that stores the real resource deeper inside.
                for (uintptr_t offset = sizeof(void*); offset <= WRAPPED_RESOURCE_SCAN_END; offset += sizeof(void*)) {
                    if (potential_resource == nullptr || IsBadReadPtr((void*)((uintptr_t)potential_resource + offset), sizeof(void*))) {
                        continue;
                    }

                    const auto wrapped = *(void**)((uintptr_t)potential_resource + offset);
                    const auto wrapped_module_path_lower = try_get_module_path_lower(wrapped);

                    if (wrapped_module_path_lower && is_vtable_d3d(*wrapped_module_path_lower)) {
                        SPDLOG_INFO("Found wrapped resource at offset {} for vtable index {}", offset, i);
                        vtable_index = i;
                        offset_to_resource = offset;
                        break;
                    }
                }

                if (vtable_index) {
                    break;
                }
            }
        } else {
            SPDLOG_ERROR("FRHITexture vtable is null");
        }

        if (!vtable_index) {
            SPDLOG_WARN("Failed to resolve FRHITexture::GetNativeResource vtable index; returning null native resources.");
        }

        vtable_index_resolved = true;
    }

    if (!vtable_index) {
        return nullptr;
    }

    const auto vtable = *(void* (***)(const FRHITexture*))this;

    if (vtable == nullptr) {
        return nullptr;
    }

    const auto func = vtable[*vtable_index];

    if (func == nullptr || IsBadReadPtr(func, 1)) {
        return nullptr;
    }

    void* result{};
    try {
        result = func(this);
    } catch (...) {
        return nullptr;
    }

    if (result == nullptr) {
        return nullptr;
    }

    if (offset_to_resource) {
        const auto resource_ptr_location = (void**)((uintptr_t)result + *offset_to_resource);
        if (IsBadReadPtr(resource_ptr_location, sizeof(void*))) {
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
