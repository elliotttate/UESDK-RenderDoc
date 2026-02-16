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
    static std::optional<uintptr_t> offset_to_resource{};
    static std::optional<size_t> vtable_index{};

    auto resolve_vtable_index = [&](const FRHITexture* tex) -> std::optional<size_t> {
        ZoneScopedN("FRHITexture::get_native_resource resolve_vtable_index");
        SPDLOG_INFO("Attempting to get vtable index for FRHITexture::GetNativeResource");

        auto vtable = *(void* (***)(const FRHITexture*, void*))tex;

        if (vtable == nullptr) {
            SPDLOG_ERROR("FRHITexture vtable is null");
            return std::nullopt;
        }

        const auto vtable_module = utility::get_module_within(vtable);

        if (vtable_module) {
            SPDLOG_INFO(" Vtable: {:x} (rel {:x})", (uintptr_t)vtable, (uintptr_t)vtable - (uintptr_t)*vtable_module);
        } else {
            SPDLOG_INFO(" Vtable: {:x} (could not detect module)", (uintptr_t)vtable);
        }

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

        std::unordered_set<uintptr_t> seen_vtables{};

        constexpr auto kFirstProbeIndex = 2;
        constexpr auto kMaxProbeIndex = 32;
        constexpr uintptr_t kMaxWrapperScanOffset = 0x200;

        // Start at 1 to skip over the destructor.
        // Start at 2 to skip over some weird function that also calls the destructor.
        for (auto i = kFirstProbeIndex; i < kMaxProbeIndex; ++i) {
            SPDLOG_INFO(" Examining index {}", i);

            const auto func = vtable[i];

            if (func == nullptr) {
                SPDLOG_INFO(" Encountered null function pointer at index {}, ending probe", i);
                break;
            }

            if (IsBadReadPtr(func, 1)) {
                SPDLOG_WARN(" Encountered bad function pointer at index {}, skipping", i);
                continue;
            }

            // Pass in dummy data in-case the function has an out parameter so we don't crash.
            uint8_t filler_data[0x100]{};
            void* potential_resource = nullptr;

            try {
                potential_resource = func(tex, &filler_data);
            } catch (...) {
                SPDLOG_WARN(" Encountered exception when calling function at index {}, skipping", i);
                continue;
            }

            if (potential_resource == nullptr || IsBadReadPtr(potential_resource, sizeof(void*))) {
                continue;
            }

            const auto potential_vtable = *(void**)potential_resource;

            if (potential_vtable == nullptr || IsBadReadPtr(potential_vtable, sizeof(void*))) {
                continue;
            }

            if (seen_vtables.contains((uintptr_t)potential_vtable)) {
                continue;
            }

            seen_vtables.insert((uintptr_t)potential_vtable);

            if (potential_vtable == vtable) {
                SPDLOG_INFO(" Index {} returned a pointer with the same vtable as FRHITexture", i);
                continue;
            }

            const auto module_within = utility::get_module_within(potential_vtable);

            if (!module_within) {
                continue;
            }

            const auto module_path = utility::get_module_path(*module_within);

            if (!module_path) {
                continue;
            }

            auto module_path_lower = std::string(*module_path);
            std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);

            SPDLOG_INFO(" Function at {} returned a pointer with a vtable in {}", i, *module_path);
            SPDLOG_INFO(" vtable: {:x} (rel {:x})", (uintptr_t)potential_vtable, (uintptr_t)potential_vtable - (uintptr_t)*module_within);

            // Standard path for semi-newer UE versions.
            if (is_vtable_d3d(module_path_lower)) {
                SPDLOG_INFO(" Found vtable index {} for FRHITexture::GetNativeResource", i);
                return (size_t)i;
            }

            const auto returned_object = potential_resource;

            // Older UE versions can wrap the native resource. Scan wrapper fields for a D3D vtable.
            for (uintptr_t offset = sizeof(void*); offset <= kMaxWrapperScanOffset; offset += sizeof(void*)) {
                const auto wrapped_resource = *(void**)((uintptr_t)returned_object + offset);

                if (wrapped_resource == nullptr || IsBadReadPtr(wrapped_resource, sizeof(void*))) {
                    continue;
                }

                const auto wrapped_vtable = *(void***)wrapped_resource;

                if (wrapped_vtable == nullptr || IsBadReadPtr(wrapped_vtable, sizeof(void*))) {
                    continue;
                }

                const auto wrapped_module = utility::get_module_within(wrapped_vtable);

                if (!wrapped_module) {
                    continue;
                }

                const auto wrapped_module_path = utility::get_module_path(*wrapped_module);

                if (!wrapped_module_path) {
                    continue;
                }

                auto wrapped_module_path_lower = std::string(*wrapped_module_path);
                std::transform(wrapped_module_path_lower.begin(), wrapped_module_path_lower.end(), wrapped_module_path_lower.begin(), ::tolower);

                SPDLOG_INFO(" Offset {} contains a pointer to a vtable in {}", offset, *wrapped_module_path);
                SPDLOG_INFO(" vtable: {:x} (rel {:x})", (uintptr_t)wrapped_vtable, (uintptr_t)wrapped_vtable - (uintptr_t)*wrapped_module);

                if (is_vtable_d3d(wrapped_module_path_lower)) {
                    SPDLOG_INFO(" Found vtable index {} for FRHITexture::GetNativeResource", i);
                    SPDLOG_INFO(" Wrapper offset to native resource: {}", offset);
                    offset_to_resource = offset;
                    return (size_t)i;
                }
            }
        }

        SPDLOG_ERROR("Failed to find vtable index for FRHITexture::GetNativeResource");
        return std::nullopt;
    };

    if (!vtable_index) {
        vtable_index = resolve_vtable_index(this);

        if (!vtable_index) {
            return nullptr;
        }
    }

    const auto vtable = *(void* (***)(const FRHITexture*))this;

    if (vtable == nullptr || IsBadReadPtr(vtable, sizeof(void*) * (*vtable_index + 1))) {
        SPDLOG_WARN("FRHITexture vtable became invalid; will retry GetNativeResource index resolution");
        vtable_index.reset();
        return nullptr;
    }

    const auto func = vtable[*vtable_index];

    if (func == nullptr || IsBadReadPtr(func, 1)) {
        SPDLOG_WARN("FRHITexture::GetNativeResource function pointer at index {} is invalid; will retry", *vtable_index);
        vtable_index.reset();
        return nullptr;
    }

    void* result = nullptr;

    try {
        result = func(this);
    } catch (...) {
        SPDLOG_WARN("FRHITexture::GetNativeResource call at index {} threw; resetting cached index", *vtable_index);
        vtable_index.reset();
        return nullptr;
    }

    if (result == nullptr || IsBadReadPtr(result, sizeof(void*))) {
        return nullptr;
    }

    if (offset_to_resource) {
        const auto resource_ptr = (uintptr_t)result + *offset_to_resource;

        if (IsBadReadPtr((void*)resource_ptr, sizeof(void*))) {
            return nullptr;
        }

        return *(void**)resource_ptr;
    }

    return result;
}

void FRHITexture2D::set_vtable(void* vtable) {
    FRHITexture2D::s_vtable = vtable;
}

void* FRHITexture2D::get_vtable() {
    return FRHITexture2D::s_vtable;
}
