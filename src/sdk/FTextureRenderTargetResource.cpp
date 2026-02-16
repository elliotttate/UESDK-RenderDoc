#include <spdlog/spdlog.h>

#include <utility/Module.hpp>

#include "FTextureRenderTargetResource.hpp"

namespace sdk {
bool FTextureRenderTargetResource::update_render_target_vtable_offset(FTextureRenderTargetResource* tex) {
    if (s_render_target_vtable_offset) {
        return true;
    }

    if (tex == nullptr) {
        return false;
    }

    constexpr uint32_t probe_limit = 0x400;

    for (uint32_t i = sizeof(void*); i < probe_limit; i += sizeof(void*)) try {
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
        return true;
    } catch(...) {

    }

    return false;
}
}
