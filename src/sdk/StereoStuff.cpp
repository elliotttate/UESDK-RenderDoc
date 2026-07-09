#include <array>
#include <unordered_set>

#include <spdlog/spdlog.h>
#include <windows.h>

#include <utility/Module.hpp>
#include <tracy/Tracy.hpp>

#include "Utility.hpp"
#include "StereoStuff.hpp"

// The first pointer returned that we run into
// that has a vtable pointing into d3d11 or d3d12.dll
// is GetNativeResource.
void* FRHITexture::get_native_resource() const {
    static std::optional<uintptr_t> offset_to_resource{}; // this is some shit that happens on D3D12 on old UE versions
    static auto vtable_index = [](const FRHITexture* tex) -> size_t {
        ZoneScopedN("FRHITexture::get_native_resource static init");
        SPDLOG_INFO("Attempting to get vtable index for FRHITexture::GetNativeResource");

        auto vtable = *(void* (***)(const FRHITexture*, void*))tex;

        if (vtable == 0) {
            SPDLOG_ERROR("FRHITexture vtable is null");
            return 0;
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
            module_path_lower.ends_with("renderdoc.dll") ||
            module_path_lower.ends_with("d3d12sdklayers.dll") ||
            module_path_lower.ends_with("d3d11_1sdklayers.dll") ||
            module_path_lower.ends_with("d3d11_2sdklayers.dll") ||
            module_path_lower.ends_with("d3d11_3sdklayers.dll") ||
            module_path_lower.ends_with("d3d11on12.dll");
        };

        auto verify_native_resource = [&](void* resource) {
            if (resource == nullptr || IsBadReadPtr(resource, sizeof(void*))) {
                return false;
            }

            const auto potential_vtable = *(void**)resource;

            if (potential_vtable == nullptr || IsBadReadPtr(potential_vtable, sizeof(void*))) {
                return false;
            }

            const auto module_within = utility::get_module_within(potential_vtable);

            if (!module_within) {
                return false;
            }

            const auto module_path = utility::get_module_path(*module_within);

            if (!module_path) {
                return false;
            }

            auto module_path_lower = std::string(*module_path);
            std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);
            return is_vtable_d3d(module_path_lower);
        };

        auto find_ue55_ue56_texture_desc_offset = [&]() -> std::optional<uintptr_t> {
            if (tex == nullptr || IsBadReadPtr(tex, sizeof(void*))) {
                return std::nullopt;
            }

            // UE 5.5/5.6 shipping puts FRHITextureDesc at +0x20. Editor/validation
            // builds can insert RHIValidation state and move it to +0xf0.
            const auto texture_address = (uintptr_t)tex;
            constexpr std::array<uintptr_t, 2> desc_offsets{0x20, 0xf0};

            for (const auto desc_offset : desc_offsets) {
                if (texture_address + desc_offset < texture_address ||
                    IsBadReadPtr((void*)(texture_address + desc_offset), 0x38)) {
                    continue;
                }

                const auto extent_x = *(const int32_t*)(texture_address + desc_offset + 0x24);
                const auto extent_y = *(const int32_t*)(texture_address + desc_offset + 0x28);
                const auto num_mips = *(const uint8_t*)(texture_address + desc_offset + 0x30);
                const auto num_samples = *(const uint8_t*)(texture_address + desc_offset + 0x31);
                const auto dimension = *(const uint8_t*)(texture_address + desc_offset + 0x32);
                const auto format = *(const uint8_t*)(texture_address + desc_offset + 0x33);

                if (extent_x <= 0 || extent_y <= 0 || extent_x > 65536 || extent_y > 65536) {
                    continue;
                }

                if (num_mips == 0 || num_mips > 32) {
                    continue;
                }

                if (!(num_samples == 1 || num_samples == 2 || num_samples == 4 || num_samples == 8 || num_samples == 16)) {
                    continue;
                }

                if (dimension > 8 || format == 0 || format > 128) {
                    continue;
                }

                return desc_offset;
            }

            return std::nullopt;
        };

        auto call_direct_candidate = [&](size_t index, std::optional<uintptr_t> wrapper_offset, void** out_resource = nullptr) -> bool {
            if (index < 2 || index >= 15) {
                return false;
            }

            using DirectGetNativeResourceFn = void* (*)(const FRHITexture*);
            const auto func = (DirectGetNativeResourceFn)vtable[index];

            if (func == nullptr || IsBadReadPtr(func, 1)) {
                return false;
            }

            void* potential_resource = nullptr;

            try {
                potential_resource = func(tex);
            } catch (...) {
                return false;
            }

            if (potential_resource == nullptr || IsBadReadPtr(potential_resource, sizeof(void*))) {
                return false;
            }

            if (!wrapper_offset.has_value()) {
                if (!verify_native_resource(potential_resource)) {
                    return false;
                }

                if (out_resource != nullptr) {
                    *out_resource = potential_resource;
                }

                return true;
            }

            if (*wrapper_offset == 0 || *wrapper_offset > 0x30) {
                return false;
            }

            const auto nested_resource = *(void**)((uintptr_t)potential_resource + *wrapper_offset);
            if (!verify_native_resource(nested_resource)) {
                return false;
            }

            if (out_resource != nullptr) {
                *out_resource = nested_resource;
            }

            return true;
        };

        auto validate_cached_candidate = [&](size_t index, std::optional<uintptr_t> wrapper_offset) -> bool {
            return call_direct_candidate(index, wrapper_offset);
        };

        const auto is_d3d12_loaded = GetModuleHandleA("d3d12.dll") != nullptr || GetModuleHandleA("d3d12core.dll") != nullptr;
        const auto is_ue55_or_ue56 = []() {
            const auto version = sdk::get_file_version_info();
            return version.dwFileVersionMS == 0x00050005 || version.dwFileVersionMS == 0x00050006;
        }();

        if (vtable_module != nullptr && !(is_d3d12_loaded && is_ue55_or_ue56)) {
            if (const auto cached = sdk::discovery_cache::load_entry("frhitexture_get_native_resource", *vtable_module)) {
                const auto cached_index = cached->value("vtable_index", UINT32_MAX);
                std::optional<uintptr_t> cached_wrapper_offset{};

                if (cached->contains("wrapper_offset")) {
                    cached_wrapper_offset = cached->value("wrapper_offset", 0u);
                }

                if (validate_cached_candidate(cached_index, cached_wrapper_offset)) {
                    offset_to_resource = cached_wrapper_offset;
                    SPDLOG_DEBUG(" Reused cached vtable index {} for FRHITexture::GetNativeResource", cached_index);
                    return cached_index;
                }

                sdk::discovery_cache::invalidate_entry("frhitexture_get_native_resource");
            }
        }

        if (is_d3d12_loaded && is_ue55_or_ue56) {
            const auto desc_offset = find_ue55_ue56_texture_desc_offset();

            if (!desc_offset.has_value()) {
                SPDLOG_WARN("Refusing unsafe UE 5.5/5.6 D3D12 FRHITexture::GetNativeResource scan for non-texture candidate {:x}", (uintptr_t)tex);
                throw std::runtime_error("Refusing unsafe FRHITexture::GetNativeResource scan for non-texture candidate");
            }

            // UE 5.5/5.6 source puts GetNativeResource after GetDefaultBindlessHandle.
            // RHI resource-info builds add one base virtual before FRHITexture, shifting
            // the slot by one. Some shipping UE5.6 builds keep the validation-sized
            // FRHITextureDesc but not the shifted vtable tail, so try only the two
            // defensible slots and require a real D3D resource before accepting either.
            const std::array<size_t, 2> ue55_ue56_get_native_resource_indices = *desc_offset == 0xf0
                ? std::array<size_t, 2>{5ull, 4ull}
                : std::array<size_t, 2>{4ull, 5ull};

            for (const auto ue55_ue56_get_native_resource_index : ue55_ue56_get_native_resource_indices) {
                if (!call_direct_candidate(ue55_ue56_get_native_resource_index, std::nullopt)) {
                    continue;
                }

                SPDLOG_INFO(" Found UE 5.5/5.6 D3D12 direct vtable index {} for FRHITexture::GetNativeResource (desc offset 0x{:x})", ue55_ue56_get_native_resource_index, *desc_offset);

                if (vtable_module != nullptr) {
                    sdk::discovery_cache::save_entry("frhitexture_get_native_resource", *vtable_module, {
                        {"vtable_index", ue55_ue56_get_native_resource_index}
                    });
                }

                return ue55_ue56_get_native_resource_index;
            }

            SPDLOG_WARN("UE 5.5/5.6 D3D12 direct FRHITexture::GetNativeResource slots {} and {} did not return a valid D3D resource for {:x}",
                ue55_ue56_get_native_resource_indices[0], ue55_ue56_get_native_resource_indices[1], (uintptr_t)tex);
            throw std::runtime_error("UE 5.5/5.6 D3D12 FRHITexture::GetNativeResource direct slot failed");
        }

        std::optional<int> first_index_that_wasnt_self{};
        std::unordered_set<uintptr_t> seen_vtables{};

        // Start at 1 to skip over the destructor.
        // Start at 2 to skip over some weird function that also calls the destructor.
        for (auto i = 2; i < 15; ++i) {
            SPDLOG_INFO(" Examining index {}", i);

            const auto addr_of_func = (uintptr_t)&vtable[i];
            const auto func = vtable[i];

            if (seen_vtables.contains(addr_of_func) || func == nullptr) {
                SPDLOG_INFO("Reached the end of the vtable, falling back to first index that wasn't self: {}", *first_index_that_wasnt_self);
                return *first_index_that_wasnt_self;
            }

            if (func == nullptr || IsBadReadPtr(func, 1)) {
                SPDLOG_ERROR("Encountered bad function pointer at index {} before finding GetNativeResource", i);
                throw std::runtime_error("Encountered bad function pointer before finding GetNativeResource");
                return 0;
            }

            // Pass in dummy data in-case the function has an out parameter
            // so we don't cause a segfault.
            uint8_t filler_data[0x100]{};

            void* potential_resource = nullptr;

            try {
                potential_resource = func(tex, &filler_data);
            } catch(...) {
                SPDLOG_ERROR("Encountered exception when calling function at index {}", i);
                continue;
            }

            if (potential_resource == nullptr || IsBadReadPtr(potential_resource, sizeof(void*))) {
                continue;
            }

            const auto potential_vtable = *(void**)potential_resource;

            if (potential_vtable == nullptr || IsBadReadPtr(potential_vtable, sizeof(void*))) {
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

            seen_vtables.insert((uintptr_t)potential_vtable);
            
            if (potential_vtable != vtable && !first_index_that_wasnt_self) {
                first_index_that_wasnt_self = i;
                SPDLOG_INFO(" First index that wasn't self: {}", i);
            }

            if (potential_vtable == vtable) {
                SPDLOG_INFO(" Index {} returned a pointer with the same vtable as the FRHITexture", i);
                continue;
            }

            // create a lowercase copy of the module path
            auto module_path_lower = std::string(*module_path);
            std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);

            SPDLOG_INFO(" Function at {} returned a pointer with a vtable in {}", i, *module_path);
            SPDLOG_INFO(" vtable: {:x} (rel {:x})", (uintptr_t)potential_vtable, (uintptr_t)potential_vtable - (uintptr_t)*module_within);

            // Standard path for semi-newer UE versions
            if (is_vtable_d3d(module_path_lower)) {
                SPDLOG_INFO(" Found vtable index {} for FRHITexture::GetNativeResource", i);

                if (vtable_module != nullptr) {
                    sdk::discovery_cache::save_entry("frhitexture_get_native_resource", *vtable_module, {
                        {"vtable_index", i}
                    });
                }

                return i;
            }

            const auto returned_object = potential_resource;

            // now... to check if this is running old UE
            // we need to actually scan the memory of the returned object itself for a pointer to a vtable
            for (uintptr_t offset = sizeof(void*); offset <= 0x30; offset += sizeof(void*)) {
                const auto potential_resource = *(void**)((uintptr_t)returned_object + offset);

                if (potential_resource == nullptr || IsBadReadPtr(potential_resource, sizeof(void*))) {
                    continue;
                }

                const auto potential_vtable = *(void***)potential_resource;

                if (potential_vtable == nullptr || IsBadReadPtr(potential_vtable, sizeof(void*))) {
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

                // create a lowercase copy of the module path
                auto module_path_lower = std::string(*module_path);
                std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);

                SPDLOG_INFO(" Offset {} contains a pointer to a vtable in {}", offset, *module_path);
                SPDLOG_INFO(" vtable: {:x} (rel {:x})", (uintptr_t)potential_vtable, (uintptr_t)potential_vtable - (uintptr_t)*module_within);

                if (is_vtable_d3d(module_path_lower)) {
                    SPDLOG_INFO(" Found vtable index {} for FRHITexture::GetNativeResource", i);
                    SPDLOG_INFO(" Old UE detected, offset to resource within wrapper: {}", offset);
                    offset_to_resource = offset;

                    if (vtable_module != nullptr) {
                        sdk::discovery_cache::save_entry("frhitexture_get_native_resource", *vtable_module, {
                            {"vtable_index", i},
                            {"wrapper_offset", offset}
                        });
                    }

                    return i;
                }
            }
        }

        
        SPDLOG_ERROR("Failed to find vtable index for FRHITexture::GetNativeResource");
        throw std::runtime_error("Could not find vtable index for FRHITexture::GetNativeResource");
        return 0;
    }(this);

    const auto vtable = *(void* (***)(const FRHITexture*))this;
    const auto func = vtable[vtable_index];

    const auto result = func(this);

    if (result == nullptr) {
        return nullptr;
    }

    if (offset_to_resource) {
        return *(void**)((uintptr_t)result + *offset_to_resource);
    }

    return result;
}

void FRHITexture2D::set_vtable(void* vtable) {
    FRHITexture2D::s_vtable = vtable;
}

void* FRHITexture2D::get_vtable() {
    return FRHITexture2D::s_vtable;
}
