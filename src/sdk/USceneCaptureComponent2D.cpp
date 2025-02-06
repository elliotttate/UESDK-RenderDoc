#include "UObjectArray.hpp"
#include "UClass.hpp"
#include "FProperty.hpp"

#include "USceneCaptureComponent2D.hpp"

namespace sdk {
UClass* USceneCaptureComponent2D::static_class() {
    static auto c = sdk::find_uobject<sdk::UClass>(L"Class /Script/Engine.SceneCaptureComponent2D");
    return c;
}

FPostProcessSettings* USceneCaptureComponent2D::get_post_process_settings() const {
    static const auto post_process_prop = static_class()->find_property(L"PostProcessSettings");

    if (post_process_prop == nullptr) {
        return nullptr;
    }

    return post_process_prop->get_data<FPostProcessSettings>(this);
}

float* USceneCaptureComponent2D::get_post_process_blend_weight() const {
    static const auto blend_weight_prop = static_class()->find_property(L"PostProcessBlendWeight");

    if (blend_weight_prop == nullptr) {
        return nullptr;
    }

    return blend_weight_prop->get_data<float>(this);
}

uint64_t* USceneCaptureComponent2D::get_engine_show_flags() const {
    static const auto show_flag_settings_prop = static_class()->find_property(L"ShowFlagSettings");

    if (show_flag_settings_prop == nullptr) {
        return nullptr;
    }

    const auto offset = show_flag_settings_prop->get_offset();

    // The real show flags are one TArray ahead of the ShowFlagSettings property
    return (uint64_t*)((uintptr_t)this + offset + sizeof(sdk::TArray<void*>));
}

uint8_t* USceneCaptureComponent2D::get_capture_source() const {
    static const auto capture_source_prop = static_class()->find_property(L"CaptureSource");

    if (capture_source_prop == nullptr) {
        return nullptr;
    }

    return capture_source_prop->get_data<uint8_t>(this);
}

glm::mat4* USceneCaptureComponent2D::get_custom_projection_matrix() const {
    static const auto custom_projection_matrix_prop = static_class()->find_property(L"CustomProjectionMatrix");

    if (custom_projection_matrix_prop == nullptr) {
        return nullptr;
    }

    return custom_projection_matrix_prop->get_data<glm::mat4>(this);
}

bool* USceneCaptureComponent2D::get_use_custom_projection_matrix() const {
    static const auto use_custom_projection_matrix_prop = static_class()->find_property(L"bUseCustomProjectionMatrix");

    if (use_custom_projection_matrix_prop == nullptr) {
        return nullptr;
    }

    return use_custom_projection_matrix_prop->get_data<bool>(this);
}

UTexture** USceneCaptureComponent2D::get_texture_target() const {
    static const auto texture_target_prop = static_class()->find_property(L"TextureTarget");

    if (texture_target_prop == nullptr) {
        return nullptr;
    }

    return texture_target_prop->get_data<UTexture*>(this);
}
}