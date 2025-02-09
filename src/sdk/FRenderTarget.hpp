#pragma once

#include "StereoStuff.hpp"

namespace sdk {
class FRenderTarget {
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

private:
    virtual FRHITexture2D** get_render_target_texture_internal(FRHITexture2D*** out) const = 0;
};
}