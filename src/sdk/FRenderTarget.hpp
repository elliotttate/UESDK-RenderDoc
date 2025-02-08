#pragma once

#include "StereoStuff.hpp"

namespace sdk {
class FRenderTarget {
public:
    virtual ~FRenderTarget() {};
    virtual FRHITexture2D** get_render_target_texture() = 0;
};
}