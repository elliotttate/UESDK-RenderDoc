#pragma once

#include "StereoStuff.hpp"

namespace sdk {
class FRenderTarget {
public:
    static bool update_get_display_gamma_index(const FRenderTarget* rt);
    static std::optional<uint32_t> get_display_gamma_index() {
        return s_display_gamma_index;
    }

public:
    virtual ~FRenderTarget() {};

    FRHITexture2D** get_render_target_texture() const {
        FRHITexture2D** out = nullptr;
        auto actual_result = get_render_target_texture_internal(&out);

        if (out != nullptr) {
            return out;
        }

        return actual_result;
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

private:
    virtual FRHITexture2D** get_render_target_texture_internal(FRHITexture2D*** out) const = 0;
    // All virtuals past this are unstable and need dynamic analysis to determine the correct vtable index

protected:
    static inline std::optional<uint32_t> s_display_gamma_index{};
};
}