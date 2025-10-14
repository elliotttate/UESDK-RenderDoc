#pragma once

#include "UTexture.hpp"
#include "FTextureRenderTargetResource.hpp"

namespace sdk {
class UTextureRenderTarget2D : public UTexture {
public:
    static UClass* static_class();

    FTextureRenderTargetResource* GetRenderTargetResource() const;
    FTextureRenderTargetResource* GameThread_GetRenderTargetResource() const { return GetRenderTargetResource(); }
};
}
