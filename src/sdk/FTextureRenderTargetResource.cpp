#include <spdlog/spdlog.h>

#include <utility/Module.hpp>

#include "Utility.hpp"
#include "FTextureRenderTargetResource.hpp"

namespace sdk {
bool FTextureRenderTargetResource::update_render_target_vtable_offset(FTextureRenderTargetResource* tex) {
    if (s_render_target_vtable_offset) {
        return true;
    }

    if (tex == nullptr) {
        return false;
    }

    const auto module = utility::get_module_within((void*)*(uintptr_t*)tex).value_or(nullptr);

    if (module != nullptr) {
        if (const auto cached = discovery_cache::load_entry("ftexture_render_target_resource_vtable_offset", module)) {
            const auto offset = cached->value("offset", UINT32_MAX);

            if (offset != UINT32_MAX && offset >= sizeof(void*) && offset < 0x200) {
                const auto candidate_vtable = *(void***)((uintptr_t)tex + offset);

                if (candidate_vtable != nullptr &&
                    !IsBadReadPtr(candidate_vtable, sizeof(void*)) &&
                    *candidate_vtable != nullptr &&
                    !IsBadReadPtr(*candidate_vtable, sizeof(void*)) &&
                    utility::get_module_within((uintptr_t)candidate_vtable) &&
                    utility::get_module_within((uintptr_t)*candidate_vtable))
                {
                    s_render_target_vtable_offset = offset;
                    SPDLOG_DEBUG("Reused cached FTextureRenderTargetResource::FRenderTarget vtable offset: {:x}", offset);
                    return true;
                }
            }

            discovery_cache::invalidate_entry("ftexture_render_target_resource_vtable_offset");
        }
    }

    for (uint32_t i = sizeof(void*); i < 0x200; i += sizeof(void*)) try {
        const auto candidate_vtable = *(void***)((uintptr_t)tex + i);

        if (candidate_vtable == nullptr || IsBadReadPtr(candidate_vtable, sizeof(void*))) {
            continue;
        }

        // We should always have a function here
        if (*candidate_vtable == nullptr || IsBadReadPtr(*candidate_vtable, sizeof(void*))) {
            continue;
        }

        if (!utility::get_module_within((uintptr_t)candidate_vtable) || !utility::get_module_within((uintptr_t)*candidate_vtable)) {
            continue;
        }

        // First vtable we find after sizeof(void*) SHOULD be the render target vtable
        // if not, then idk
        s_render_target_vtable_offset = i;
        SPDLOG_INFO("Found FTextureRenderTargetResource::FRenderTarget vtable offset: {:x}", i);

        if (module != nullptr) {
            discovery_cache::save_entry("ftexture_render_target_resource_vtable_offset", module, {
                {"offset", i}
            });
        }

        return true;
    } catch(...) {

    }

    return false;
}
}
