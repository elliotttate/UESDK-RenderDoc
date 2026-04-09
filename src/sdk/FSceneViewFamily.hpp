#pragma once

#include <cstdint>
#include <optional>

#include "TArray.hpp"

#include "FScene.hpp"

namespace sdk {
class FRenderTarget;
class FSceneView;
class FSceneInterface;

class FSceneViewFamily {
public:
    static bool update_offsets(FSceneViewFamily* view_family, sdk::FRenderTarget* rt_in_family);
    static bool has_offsets() {
        return s_views_offset.has_value() && s_render_target_offset.has_value() && s_scene_interface_offset.has_value();
    }

    static void set_offsets(uint32_t views_offset, uint32_t render_target_offset, uint32_t scene_interface_offset) {
        s_views_offset = views_offset;
        s_render_target_offset = render_target_offset;
        s_scene_interface_offset = scene_interface_offset;
    }

    static void* get_vtable_ptr() {
        return s_vtable_ptr.has_value() ? (void*)*s_vtable_ptr : nullptr;
    }

    static bool has_vtable() {
        return s_has_vtable.value_or(false);
    }

    static void set_frame_count_offset(uint32_t offset) {
        s_frame_count_offset = offset;
    }

public:
    FRenderTarget* get_render_target() const {
        if (!s_render_target_offset.has_value()) {
            return nullptr;
        }

        return *(FRenderTarget**)((uintptr_t)this + *s_render_target_offset);
    }

    void set_render_target(FRenderTarget* target) {
        if (!s_render_target_offset.has_value()) {
            return;
        }

        *(FRenderTarget**)((uintptr_t)this + *s_render_target_offset) = target;
    }

    sdk::TArray<sdk::FSceneView*>* get_views() const {
        if (!s_views_offset.has_value()) {
            return nullptr;
        }

        return (sdk::TArray<sdk::FSceneView*>*)((uintptr_t)this + *s_views_offset);
    }

    uint32_t get_frame_count() const {
        if (!s_frame_count_offset.has_value()) {
            return 0;
        }

        return *(uint32_t*)((uintptr_t)this + *s_frame_count_offset);
    }

    FSceneInterface* get_scene_interface() const {
        if (!s_scene_interface_offset.has_value()) {
            return nullptr;
        }

        return *(FSceneInterface**)((uintptr_t)this + *s_scene_interface_offset);
    }

protected:
    static inline bool s_attempted_update{false};
    static inline bool s_attempted_update_with_rt{false};
    static inline std::optional<uintptr_t> s_vtable_ptr{};
    static inline std::optional<bool> s_has_vtable{};
    static inline std::optional<uint32_t> s_views_offset{};
    static inline std::optional<uint32_t> s_render_target_offset{};
    static inline std::optional<uint32_t> s_frame_count_offset{};
    static inline std::optional<uint32_t> s_scene_interface_offset{};
};
}
