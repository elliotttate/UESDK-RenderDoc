#pragma once

#include <optional>
#include <cstdint>
#include <cstring>

#include "Math.hpp"
#include "StereoStuff.hpp"

struct FIntRect;

namespace sdk {
struct FSceneViewFamily;
struct FSceneViewStateInterface;

struct FSceneViewInitOptionsBase {
public:
    static void update_offsets(FSceneViewInitOptionsBase* ptr);

public:
    sdk::FSceneViewFamily* get_view_family() const {
        if (!s_view_family_offset.has_value()) {
            return nullptr;
        }

        return *(sdk::FSceneViewFamily**)((uintptr_t)this + *s_view_family_offset);
    }

    void set_view_family(sdk::FSceneViewFamily* family) {
        if (!s_view_family_offset.has_value()) {
            return;
        }

        *(sdk::FSceneViewFamily**)((uintptr_t)this + *s_view_family_offset) = family;
    }

    sdk::FSceneViewStateInterface* get_scene_state() const {
        if (!s_scene_state_offset.has_value()) {
            return nullptr;
        }

        return *(sdk::FSceneViewStateInterface**)((uintptr_t)this + *s_scene_state_offset);
    }

    void set_scene_state(sdk::FSceneViewStateInterface* state) {
        if (!s_scene_state_offset.has_value()) {
            return;
        }

        *(sdk::FSceneViewStateInterface**)((uintptr_t)this + *s_scene_state_offset) = state;
    }

    uint32_t get_stereo_pass() const {
        if (!s_stereo_pass_offset.has_value()) {
            return 0;
        }

        return *(uint32_t*)((uintptr_t)this + *s_stereo_pass_offset);
    }

    void set_stereo_pass(uint32_t pass) {
        if (!s_stereo_pass_offset.has_value()) {
            return;
        }

        *(uint32_t*)((uintptr_t)this + *s_stereo_pass_offset) = pass;
    }

protected:
    static inline std::optional<uint32_t> s_view_family_offset{};
    static inline std::optional<uint32_t> s_scene_state_offset{};
    static inline std::optional<uint32_t> s_stereo_pass_offset{};
    static inline bool s_attempted_update{false};
};

template <typename T>
struct FSceneViewProjectionDataT : public FSceneViewInitOptionsBase {
    glm::vec<3, T> view_origin{};
    __declspec(align(16)) glm::mat<4, 4, T, glm::defaultp> view_rotation_matrix{};
    __declspec(align(16)) glm::mat<4, 4, T, glm::defaultp> projection_matrix{};

    int32_t view_rect[4];
    int32_t constrained_view_rect[4];
};

template <typename T>
struct FSceneViewInitOptionsT : public FSceneViewProjectionDataT<T> {
    FSceneViewFamily* family{nullptr};
    FSceneViewStateInterface* scene_view_state{nullptr};
    void* actor{nullptr};
    int32_t player_index{};

    void* view_element_drawer{};

    // FLinearColor
    float background_color[4]{};
    float overlay_color[4]{};
    float color_scale[4]{};

    // EStereoscopicPass
    uint32_t stereo_pass{};
};

using FSceneViewInitOptions = FSceneViewInitOptionsT<float>;
using FSceneViewInitOptionsUE4 = FSceneViewInitOptionsT<float>;
using FSceneViewInitOptionsUE5 = FSceneViewInitOptionsT<double>;

struct FSceneView {
    void constructor(const FSceneViewInitOptions* initOptions);
    static std::optional<uintptr_t> get_constructor_address();
};

struct FSceneViewInitOptionsHelpers {
    static ::FIntRect view_rect(const FSceneViewInitOptionsBase* options, bool is_ue5);
    static ::FIntRect constrained_view_rect(const FSceneViewInitOptionsBase* options, bool is_ue5);
    static void set_view_rect(FSceneViewInitOptionsBase* options, const ::FIntRect& rect, bool is_ue5);
    static void set_constrained_view_rect(FSceneViewInitOptionsBase* options, const ::FIntRect& rect, bool is_ue5);

    static size_t byte_size(bool is_ue5);
    static void copy_typed(FSceneViewInitOptionsBase* dst, const FSceneViewInitOptionsBase* src, bool is_ue5);
};
}
