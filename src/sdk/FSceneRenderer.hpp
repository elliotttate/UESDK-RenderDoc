#pragma once

#include <cstdint>
#include <optional>

namespace sdk {
class FSceneViewFamily;

class FSceneRenderer {
public:
    static bool update_offsets(const sdk::FSceneRenderer* renderer);
    static void set_scene_view_family_offset(uint32_t offset) {
        s_scene_view_family_offset = offset;
    }

    static void* get_vtable() {
        return s_vtable.has_value() ? (void*)*s_vtable : nullptr;
    }

    static FSceneRenderer* create_scene_renderer(sdk::FSceneViewFamily* view_family, void* hit_proxy_consumer = nullptr);

public:
    virtual ~FSceneRenderer() = default;
    virtual void render(void* cmd_list) = 0;

public:
    sdk::FSceneViewFamily* get_view_family() const {
        if (!s_scene_view_family_offset.has_value()) {
            return nullptr;
        }

        return (sdk::FSceneViewFamily*)((uintptr_t)this + *s_scene_view_family_offset);
    }

protected:
    static inline bool s_attempted_update{false};
    static inline std::optional<uintptr_t> s_vtable{};
    static inline std::optional<uint32_t> s_scene_view_family_offset{};

    using ConstructorFn = void (*)(sdk::FSceneRenderer*, sdk::FSceneViewFamily*);
    using CreateSceneRendererFn = sdk::FSceneRenderer* (*)(sdk::FSceneViewFamily*, void*);
    static inline ConstructorFn s_constructor_fn{};
    static inline CreateSceneRendererFn s_create_scene_renderer_fn{};
};
}