#include <Windows.h>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <utility>

#include <utility/Module.hpp>

#include "UObjectArray.hpp"
#include "StereoStuff.hpp"

#include "UTexture.hpp"

namespace {
std::optional<uint32_t> s_texture_rhi_direct_offset{};
std::optional<std::pair<uint32_t, uint32_t>> s_texture_rhi_indirect_offsets{};

bool is_shf_executable() {
    static const bool cached = []() {
        const auto path = utility::get_module_path(utility::get_executable());

        if (!path) {
            return false;
        }

        auto lowered = *path;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), ::tolower);
        return lowered.find("shf-win64-shipping.exe") != std::string::npos;
    }();

    return cached;
}

bool try_read_ptr(uintptr_t address, uintptr_t& out_value) {
    if (address == 0) {
        out_value = 0;
        return false;
    }

    __try {
        out_value = *(uintptr_t*)address;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_value = 0;
        return false;
    }
}

bool has_plausible_rhi_header(uintptr_t candidate) {
    __try {
        const auto ref_count = *(int32_t*)(candidate + 0x8);
        const auto rhi_type = *(uint8_t*)(candidate + 0xC);

        if (ref_count < 0 || ref_count > 0x3FFFFFFF) {
            return false;
        }

        return rhi_type >= 0x14 && rhi_type <= 0x1B;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_plausible_rhi_vtable(uintptr_t vtable_ptr) {
    const auto module_within = utility::get_module_within(vtable_ptr);
    if (!module_within) {
        return false;
    }

    if ((uintptr_t)*module_within == reinterpret_cast<uintptr_t>(utility::get_executable())) {
        return true;
    }

    const auto module_path = utility::get_module_path(*module_within);
    if (!module_path) {
        return false;
    }

    auto lowered = *module_path;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(), ::tolower);
    return lowered.find("d3d12") != std::string::npos ||
        lowered.find("d3d11") != std::string::npos ||
        lowered.find("rhi") != std::string::npos;
}

FRHITexture2D* as_known_texture(uintptr_t candidate_value) {
    if (candidate_value == 0 || candidate_value == UINTPTR_MAX) {
        return nullptr;
    }

    const auto expected_vtable = (uintptr_t)FRHITexture2D::get_vtable();

    if (expected_vtable == 0) {
        return nullptr;
    }

    uintptr_t candidate_vtable = 0;
    if (!try_read_ptr(candidate_value, candidate_vtable)) {
        return nullptr;
    }

    if (candidate_vtable == expected_vtable) {
        return (FRHITexture2D*)candidate_value;
    }

    if (is_shf_executable() &&
        candidate_vtable != 0 &&
        has_plausible_rhi_header(candidate_value) &&
        is_plausible_rhi_vtable(candidate_vtable))
    {
        return (FRHITexture2D*)candidate_value;
    }

    return nullptr;
}
}

namespace sdk {
UClass* UTexture::static_class() {
    return sdk::find_uobject<sdk::UClass>(L"Class /Script/Engine.Texture");
}

FRHITexture2D* UTexture::get_texture_rhi() const {
    const bool shf_mode = is_shf_executable();

    if (const auto resource = get_resource(); resource != nullptr) {
        if (const auto texture_rhi = resource->get_texture_rhi(); texture_rhi != nullptr) {
            return texture_rhi;
        }
    }

    if (s_texture_rhi_direct_offset) {
        uintptr_t candidate = 0;
        if (try_read_ptr((uintptr_t)this + s_texture_rhi_direct_offset.value(), candidate)) {
            if (const auto texture = as_known_texture(candidate); texture != nullptr) {
                return texture;
            }
        }
    }

    if (s_texture_rhi_indirect_offsets) {
        uintptr_t holder = 0;
        if (try_read_ptr((uintptr_t)this + s_texture_rhi_indirect_offsets->first, holder)) {
            uintptr_t candidate = 0;
            if (try_read_ptr(holder + s_texture_rhi_indirect_offsets->second, candidate)) {
                if (const auto texture = as_known_texture(candidate); texture != nullptr) {
                    return texture;
                }
            }
        }
    }

    // SHf can expose TextureRHI via nested wrappers without a stable
    // UTexture::PrivateResource pointer. Scan once and cache the path.
    constexpr uint32_t outer_limit = 0x1000;
    constexpr uint32_t inner_limit = 0x400;

    for (uint32_t outer = sizeof(void*); outer < outer_limit; outer += sizeof(void*)) {
        if (shf_mode && outer < 0x20) {
            continue;
        }

        uintptr_t outer_value = 0;
        if (!try_read_ptr((uintptr_t)this + outer, outer_value)) {
            continue;
        }

        if (const auto direct_texture = as_known_texture(outer_value); direct_texture != nullptr) {
            s_texture_rhi_direct_offset = outer;
            SPDLOG_INFO("Found UTexture::TextureRHI direct offset: {:x}", outer);
            return direct_texture;
        }

        for (uint32_t inner = 0; inner < inner_limit; inner += sizeof(void*)) {
            if (shf_mode && inner < 0x40) {
                continue;
            }

            uintptr_t nested_value = 0;
            if (!try_read_ptr(outer_value + inner, nested_value)) {
                continue;
            }

            if (const auto nested_texture = as_known_texture(nested_value); nested_texture != nullptr) {
                s_texture_rhi_indirect_offsets = std::make_pair(outer, inner);
                SPDLOG_INFO("Found UTexture::TextureRHI nested path: {:x} -> {:x}", outer, inner);
                return nested_texture;
            }
        }
    }

    return nullptr;
}

bool UTexture::update_render_resource_offset_texture2d(UTexture* tex) {
    if (s_render_resource_offset) {
        return true;
    }

    if (tex == nullptr) {
        return false;
    }

    const auto vtable = FRHITexture2D::get_vtable();

    if (vtable == nullptr) {
        SPDLOG_ERROR("FRHITexture2D vtable is null, cannot update render resource offset");
        return false;
    }

    // UE5.4 can place the private render-resource pointer beyond 0x200.
    // Probe a wider span to avoid permanent "scene capture not ready" fallback.
    constexpr uint32_t probe_limit = 0x1000;

    for (uint32_t i = sizeof(void*); i < probe_limit; i += sizeof(void*)) try {
        const auto rtt_resource = *(sdk::FTexture**)((uintptr_t)tex + i);

        if (rtt_resource == nullptr) {
            continue;
        }

        if (sdk::FTexture::update_rhi_resource_offset_texture2d(rtt_resource)) {
            s_render_resource_offset = i;
            SPDLOG_INFO("Found UTexture::PrivateResource offset: {:x}", i);
            return true;
        }
    } catch(...) {

    }

    return false;
}
}
