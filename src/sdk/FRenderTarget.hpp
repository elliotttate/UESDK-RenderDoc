#pragma once

#include "StereoStuff.hpp"

namespace sdk {
class FRenderTarget {
public:
    static void update_offsets(const FRenderTarget* rt);
    static bool update_get_display_gamma_index(const FRenderTarget* rt);
    static bool update_get_render_target_texture_index(const FRenderTarget* rt);
    static std::optional<uint32_t> get_display_gamma_index() {
        return s_display_gamma_index;
    }

    static std::optional<uint32_t> get_render_target_texture_index() {
        return s_get_render_target_texture_index;
    }

public:
    virtual ~FRenderTarget() {};

    FRHITexture2D** get_render_target_texture() const {
        if (!s_get_render_target_texture_index) {
            update_get_render_target_texture_index(this);

            if (!s_get_render_target_texture_index) {
                return nullptr;
            }
        }

        return (*(GetRenderTargetTextureFn**)this)[*s_get_render_target_texture_index](this);
    }

    float get_display_gamma() const {
        if (!s_display_gamma_index) {
            update_get_display_gamma_index(this);

            if (!s_display_gamma_index) {
                return 1.0f; // Linear
            }
        }

        using GetGammaFn = float (*)(const FRenderTarget*);
        const auto vtable = *(GetGammaFn**)(this);

        return vtable[s_display_gamma_index.value()](this);
    }

protected:
    using GetRenderTargetTextureFn = FRHITexture2D** (*)(const FRenderTarget*);
    static inline std::optional<uint32_t> s_display_gamma_index{};
    static inline std::optional<uint32_t> s_get_render_target_texture_index{};
};
}
