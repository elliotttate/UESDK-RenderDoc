#pragma once

#include "StereoStuff.hpp"

namespace sdk {
struct FSlateResource {
    virtual FRHITexture2D* get_typed_resource() = 0;

    FRHITexture2D*& get_mutable_resource();
    static inline uint32_t resource_offset = sizeof(void*);
};

using FSlateShaderResource = FSlateResource;

struct IViewportRenderTargetProvider {
    virtual FSlateResource* get_viewport_render_target_texture() = 0;
};

// UE5.5+
// TODO (?) maybe add analysis to get the GetViewportRenderTargetTexture index.
struct ISlateViewport {
    virtual ~ISlateViewport() {}
    virtual void OnDrawViewport(...) = 0;
    virtual void GetSize() = 0;
    // Matches UE 5.5-5.7 layout (PDB confirms GetViewportRenderTargetTexture remains the fourth entry)
    virtual FSlateShaderResource* GetViewportRenderTargetTexture() = 0;
};

class FViewportInfo {
public:
    // The known_tex is used to bruteforce the offset for it.
    // This is one of those things that's hard to just make a pattern for,
    // so bruteforcing is the next best option.
    IViewportRenderTargetProvider* get_rt_provider(FRHITexture2D* known_tex);
    FSlateResource* get_viewport_rt_texture(IViewportRenderTargetProvider* provider);
    FRHITexture2D* get_direct_render_target_texture();
};
}
