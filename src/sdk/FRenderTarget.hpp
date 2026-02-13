#pragma once

#include "StereoStuff.hpp"

namespace sdk {
class FRenderTarget {
public:
    enum class RenderTargetTextureGetterMode : uint8_t {
        DirectRef = 0,
        OutParamRef = 1,
    };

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

        const auto index = *s_get_render_target_texture_index;

        if (s_get_render_target_texture_mode == RenderTargetTextureGetterMode::OutParamRef) {
            using OutParamFn = FRHITexture2D** (*)(const FRenderTarget*, FRHITexture2D**, void*, void*);

            thread_local FRHITexture2D* s_tls_texture{};
            FRHITexture2D* local_texture = nullptr;
            FRHITexture2D** returned_ref = nullptr;
            void* scratch0 = nullptr;
            void* scratch1 = nullptr;

            __try {
                returned_ref = (*(OutParamFn**)this)[index](this, &local_texture, &scratch0, &scratch1);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }

            s_tls_texture = local_texture;

            if (returned_ref != nullptr) {
                __try {
                    s_tls_texture = *returned_ref;
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    // Keep local_texture as fallback.
                }
            }

            return &s_tls_texture;
        }

        return (*(GetRenderTargetTextureFn**)this)[index](this);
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
    static inline RenderTargetTextureGetterMode s_get_render_target_texture_mode{RenderTargetTextureGetterMode::DirectRef};
};
}
