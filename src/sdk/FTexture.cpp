#include <spdlog/spdlog.h>

#include <utility/Module.hpp>

#include "Utility.hpp"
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

    const auto module = utility::get_module_within((void*)vtable).value_or(utility::get_executable());

    if (const auto cached = discovery_cache::load_entry("ftexture_rhi_resource_offset", module)) {
        const auto offset = cached->value("offset", UINT32_MAX);

        if (offset < 0x100) {
            try {
                const auto candidate = *(void***)((uintptr_t)tex + offset);

                if (candidate != nullptr && *candidate == vtable) {
                    s_rhi_resource_offset = offset;
                    SPDLOG_INFO("Reused cached FTexture::TextureRHI offset: {:x}", offset);
                    return true;
                }
            } catch (...) {

            }
        }

        discovery_cache::invalidate_entry("ftexture_rhi_resource_offset");
    }

    for (uint32_t j = 0; j < 0x100; j += sizeof(void*)) try {
        const auto candidate = *(void***)((uintptr_t)tex + j);

        if (candidate == nullptr) {
            continue;
        }

        if (*candidate == vtable) {
            SPDLOG_INFO("Found FTexture::TextureRHI offset: {:x}", j);
            s_rhi_resource_offset = j;
            discovery_cache::save_entry("ftexture_rhi_resource_offset", module, {
                {"offset", j}
            });
            return true;
        }
    } catch(...) {

    }

    return false;
}
}
