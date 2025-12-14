#pragma once

#include <cstdint>

#include "StereoStuff.hpp"

namespace sdk {
struct FSlateResource {
    virtual FRHITexture2D* get_typed_resource() = 0;

    FRHITexture2D*& get_mutable_resource();
    static inline uint32_t resource_offset = sizeof(void*);
};

struct IViewportRenderTargetProvider {
    virtual FSlateResource* get_viewport_render_target_texture() = 0;
};

// UE5.5+ (updated for UE5.7 virtual layout)
//
// This stub is only used for vtable-slot alignment when bruteforcing
// GetViewportRenderTargetTexture; it is not instantiated or linked into
// the hook, so expanding the signatures to match the 5.7 layout is a
// no-op outside of improving offset clarity.
struct ISlateViewport {
    virtual ~ISlateViewport() = default;
    virtual void OnDrawViewport(...) = 0;
    virtual void GetSize() = 0;
    virtual FSlateResource* GetViewportRenderTargetTexture() const = 0;
    virtual void GetSceneTargetFormat();
    virtual bool IsViewportTextureAlphaOnly();
    virtual bool IsStereoscopic3D();
    virtual bool UseSeparateRenderTarget();
    virtual void GetViewportDynamicRange();
    virtual void Tick(...);
    virtual bool RequiresVsync() = 0;
    virtual bool AllowScaling();
    virtual void OnCursorQuery(...);
    virtual void OnMapCursor(...);
    virtual bool IsSoftwareCursorVisible();
    virtual void GetSoftwareCursorPosition();
    virtual void OnMouseButtonDown(...);
    virtual void OnMouseButtonUp(...);
    virtual void OnMouseEnter(...);
    virtual void OnMouseLeave(...);
    virtual void OnMouseMove(...);
    virtual void OnMouseWheel(...);
    virtual void OnMouseButtonDoubleClick(...);
    virtual void OnKeyDown(...);
    virtual void OnKeyUp(...);
    virtual void OnAnalogValueChanged(...);
    virtual void OnKeyChar(...);
    virtual void OnFocusReceived(...);
    virtual void OnTouchStarted(...);
    virtual void OnTouchMoved(...);
    virtual void OnTouchEnded(...);
    virtual void OnTouchForceChanged(...);
    virtual void OnTouchFirstMove(...);
    virtual void OnTouchGesture(...);
    virtual void OnMotionDetected(...);
    virtual void OnQueryShowFocus(...);
    virtual void OnFinishedPointerInput();
    virtual void OnQueryPopupMethod();
    virtual void OnNavigation(...);
    virtual bool HandleNavigation(...);
    virtual void OnFocusLost(...);
    virtual void OnRequestWindowClose();
    virtual void OnViewportClosed();
    virtual void GetWidget();
    virtual void OnViewportActivated(...);
    virtual void OnViewportDeactivated(...);
};

class FViewportInfo {
public:
    // The known_tex is used to bruteforce the offset for it.
    // This is one of those things that's hard to just make a pattern for,
    // so bruteforcing is the next best option.
    IViewportRenderTargetProvider* get_rt_provider(FRHITexture2D* known_tex);
};
}