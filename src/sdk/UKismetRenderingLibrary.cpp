#include "UObjectArray.hpp"
#include "UFunction.hpp"
#include "FProperty.hpp"

#include "UKismetRenderingLibrary.hpp"

namespace sdk {
UKismetRenderingLibrary* UKismetRenderingLibrary::get() {
    return static_class()->get_class_default_object<UKismetRenderingLibrary>();
}

sdk::UClass* UKismetRenderingLibrary::static_class() {
    return sdk::find_uobject<sdk::UClass>(L"Class /Script/Engine.KismetRenderingLibrary");
}

UTexture* UKismetRenderingLibrary::create_render_target_2d(sdk::UWorld* world, uint32_t width, uint32_t height, uint8_t format, const float color[4], bool create_mips) {
    static const auto func = static_class()->find_function(L"CreateRenderTarget2D");

    if (func == nullptr) {
        return nullptr;
    }

    static bool initialized_param_size{false};
    static std::vector<uint8_t> params{};

    if (!initialized_param_size) {
        const auto ps = func->get_properties_size();
        const auto ma = func->get_min_alignment();

        if (ma > 1) {
            params.resize(((ps + ma - 1) / ma) * ma);
        } else {
            params.resize(ps);
        }

        initialized_param_size = true;
    }

    static const auto world_context_object_prop = func->find_property(L"WorldContextObject");
    static const auto width_prop = func->find_property(L"Width");
    static const auto height_prop = func->find_property(L"Height");
    static const auto format_prop = func->find_property(L"Format");
    static const auto color_prop = func->find_property(L"ClearColor");
    static const auto create_mips_prop = func->find_property(L"bAutoGenerateMips");
    static const auto return_prop = func->find_property(L"ReturnValue");

    if (world_context_object_prop != nullptr) {
        *world_context_object_prop->get_data<UWorld*>(params.data()) = world;
    }

    if (width_prop != nullptr) {
        *width_prop->get_data<uint32_t>(params.data()) = width;
    }

    if (height_prop != nullptr) {
        *height_prop->get_data<uint32_t>(params.data()) = height;
    }

    if (format_prop != nullptr) {
        *format_prop->get_data<uint8_t>(params.data()) = format;
    }

    if (color_prop != nullptr && color != nullptr) {
        memcpy(color_prop->get_data<float>(params.data()), color, 4 * sizeof(float));
    }

    if (create_mips_prop != nullptr) {
        *create_mips_prop->get_data<bool>(params.data()) = create_mips;
    }

    this->process_event(func, params.data());

    if (return_prop != nullptr) {
        return *return_prop->get_data<UTexture*>(params.data());
    }

    return nullptr;
}
}