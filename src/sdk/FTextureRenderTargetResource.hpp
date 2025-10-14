#pragma once

#include "FRenderTarget.hpp"
#include "FTextureResource.hpp"

namespace sdk {
class FTextureRenderTargetResource : public FTextureResource {
public:
    static bool update_render_target_vtable_offset(FTextureRenderTargetResource* tex);

public:
    FRHITexture2D* GetTextureRHI() const {
        return get_texture_rhi();
    }

    FRenderTarget* GetRenderTarget() const {
        return as_render_target();
    }

    FRenderTarget* as_render_target() const {
        if (!s_render_target_vtable_offset) {
            return nullptr;
        }

        return (FRenderTarget*)((uintptr_t)this + s_render_target_vtable_offset.value());
    }
    

private:
    static inline std::optional<uint32_t> s_render_target_vtable_offset{};
};
}
