#pragma once

#include <optional>
#include <cstdint>

#include "StereoStuff.hpp"
#include "FRenderResource.hpp"

namespace sdk {
class FTexture : public FRenderResource {
public:
    // AKA TextureRHI
    static bool update_rhi_resource_offset_texture2d(FTexture* tex); // Must be called on render thread

    FRHITexture2D* get_texture_rhi() const {
        if (!s_rhi_resource_offset) {
            return nullptr;
        }

        return *(FRHITexture2D**)((uintptr_t)this + s_rhi_resource_offset.value());
    }

private:
    static inline std::optional<uint32_t> s_rhi_resource_offset{};
};
}
