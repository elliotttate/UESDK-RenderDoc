#include <spdlog/spdlog.h>

#include <utility/Module.hpp>
#include <utility/Scan.hpp>

#include "FMalloc.hpp"

#include "FSceneRenderer.hpp"

namespace sdk {
bool FSceneRenderer::update_offsets(const sdk::FSceneRenderer* renderer) try {
    if (s_attempted_update) {
        return true;
    }

    if (renderer == nullptr) {
        return false;
    }

    s_attempted_update = true;

    SPDLOG_INFO("[FSceneRenderer] Attempting to find offsets for FSceneRenderer");

    if (IsBadReadPtr(renderer, sizeof(void*))) {
        SPDLOG_ERROR("[FSceneRenderer] Invalid renderer pointer");
        return false;
    }

    s_vtable = *(uintptr_t*)renderer;
    SPDLOG_INFO("[FSceneRenderer] Vtable: 0x{:x}", *s_vtable);

    // We're assuming this is FDeferredShadingSceneRenderer for now
    const auto renderer_module = utility::get_module_within(*s_vtable);

    if (!renderer_module) {
        SPDLOG_ERROR("[FSceneRenderer] Failed to find module for renderer vtable");
        return false;
    }
    
    const auto vtable_ref = utility::scan_displacement_reference(*renderer_module, *s_vtable);

    if (!vtable_ref) {
        SPDLOG_ERROR("[FSceneRenderer] Failed to find reference to renderer vtable");
        return false;
    }

    const auto constructor_fn = utility::find_function_start_with_call(*vtable_ref);

    if (!constructor_fn) {
        SPDLOG_ERROR("[FSceneRenderer] Failed to find constructor function");
        return false;
    }

    s_constructor_fn = (ConstructorFn)*constructor_fn;
    SPDLOG_INFO("[FSceneRenderer] Constructor function: 0x{:x}", (uintptr_t)*s_constructor_fn);

    /*const auto constructor_ref = utility::scan_displacement_reference(*renderer_module, *constructor_fn, [](const uintptr_t ip) -> bool {
        return *(uint8_t*)(ip - 1) == 0xE8; // call
    });

    if (!constructor_ref) {
        SPDLOG_ERROR("[FSceneRenderer] Failed to find reference to constructor function");
        return false;
    }

    const auto create_scene_renderer_fn = utility::find_function_start_with_call(*constructor_ref);

    if (!create_scene_renderer_fn) {
        SPDLOG_ERROR("[FSceneRenderer] Failed to find create_scene_renderer function");
        return false;
    }

    s_create_scene_renderer_fn = (CreateSceneRendererFn)*create_scene_renderer_fn;
    SPDLOG_INFO("[FSceneRenderer] CreateSceneRenderer function: 0x{:x}", (uintptr_t)*s_create_scene_renderer_fn);*/

    return true;
} catch(...) {
    SPDLOG_ERROR("[FSceneRenderer] Failed to find offsets for FSceneRenderer, unknown exception");
    return false;
}

FSceneRenderer* FSceneRenderer::create_scene_renderer(sdk::FSceneViewFamily* view_family, void* hit_proxy_consumer) {
    if (!s_constructor_fn) {
        return nullptr;
    }

    /*if (s_create_scene_renderer_fn == nullptr) {
        return nullptr;
    }

    return s_create_scene_renderer_fn(view_family, hit_proxy_consumer);*/

    // lets just create enough memory that's probably enough
    auto res = (sdk::FSceneRenderer*)sdk::FMalloc::get()->malloc(0x2000);
    s_constructor_fn(res, view_family);

    return res;
}
}