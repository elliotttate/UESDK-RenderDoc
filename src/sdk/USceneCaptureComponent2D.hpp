#pragma once

#include "Math.hpp"
#include "USceneComponent.hpp"

namespace sdk {
struct FPostProcessSettings;

class USceneCaptureComponent2D : public USceneComponent {
public:
    static UClass* static_class();

public:
    FPostProcessSettings* get_post_process_settings() const;
    float* get_post_process_blend_weight() const;
    uint64_t* get_engine_show_flags() const; // not reflected
    uint8_t* get_capture_source() const;
    glm::mat4* get_custom_projection_matrix() const;
    bool* get_use_custom_projection_matrix() const;

private:
};
}