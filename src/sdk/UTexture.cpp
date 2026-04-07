#include <spdlog/spdlog.h>

#include "Utility.hpp"
#include "UObjectArray.hpp"
#include "StereoStuff.hpp"
#include "EngineModule.hpp"

#include "UTexture.hpp"

namespace sdk {
UClass* UTexture::static_class() {
    return sdk::find_uobject<sdk::UClass>(L"Class /Script/Engine.Texture");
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

    const auto module = sdk::get_ue_module(L"Engine");

    if (const auto cached = discovery_cache::load_entry("utexture_render_resource_offset", module)) {
        const auto offset = cached->value("offset", UINT32_MAX);

        if (offset >= sizeof(void*) && offset < 0x200) {
            try {
                const auto rtt_resource = *(sdk::FTexture**)((uintptr_t)tex + offset);

                if (rtt_resource != nullptr && sdk::FTexture::update_rhi_resource_offset_texture2d(rtt_resource)) {
                    s_render_resource_offset = offset;
                    SPDLOG_INFO("Reused cached UTexture::PrivateResource offset: {:x}", offset);
                    return true;
                }
            } catch (...) {

            }
        }

        discovery_cache::invalidate_entry("utexture_render_resource_offset");
    }

    for (uint32_t i = sizeof(void*); i < 0x200; i += sizeof(void*)) try {
        const auto rtt_resource = *(sdk::FTexture**)((uintptr_t)tex + i);

        if (rtt_resource == nullptr) {
            continue;
        }

        if (sdk::FTexture::update_rhi_resource_offset_texture2d(rtt_resource)) {
            s_render_resource_offset = i;
            SPDLOG_INFO("Found UTexture::PrivateResource offset: {:x}", i);
            discovery_cache::save_entry("utexture_render_resource_offset", module, {
                {"offset", i}
            });
            return true;
        }
    } catch(...) {

    }

    return false;
}
}
