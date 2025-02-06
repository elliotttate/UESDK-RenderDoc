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

    for (uint32_t j = 0; j < 0x100; j += sizeof(void*)) try {
        const auto candidate = *(void***)((uintptr_t)tex + j);

        if (candidate == nullptr) {
            continue;
        }

        if (*candidate == vtable) {
            SPDLOG_INFO("Found FTexture::TextureRHI offset: {:x}", j);
            s_rhi_resource_offset = j;
            return true;
        }
    } catch(...) {

    }

    return false;
}
}