#include <spdlog/spdlog.h>

#include "StereoStuff.hpp"

#include "FTexture.hpp"

namespace sdk {
bool FTexture::update_rhi_resource_offset_texture2d(FTexture* tex) {
    if (s_rhi_resource_offset) {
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

    // UE5.4 titles can place TextureRHI past the legacy first 0x100 bytes.
    // Probe a wider span so render-resource discovery can converge.
    constexpr uint32_t probe_limit = 0x400;

    for (uint32_t j = 0; j < probe_limit; j += sizeof(void*)) try {
        const auto candidate = *(void***)((uintptr_t)tex + j);

        if (candidate == nullptr) {
            continue;
        }

        const auto candidate_vtable = *candidate;
        if (candidate_vtable == nullptr) {
            continue;
        }

        if (candidate_vtable == vtable) {
            SPDLOG_INFO("Found FTexture::TextureRHI offset: {:x}", j);
            s_rhi_resource_offset = j;
            return true;
        }
    } catch(...) {

    }

    return false;
}
}
