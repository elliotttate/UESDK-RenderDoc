#include "UObjectArray.hpp"
#include "UClass.hpp"

#include "UPrimitiveComponent.hpp"

namespace sdk {
UClass* UPrimitiveComponent::static_class() {
    static auto ptr = sdk::find_uobject<UClass>(L"Class /Script/Engine.PrimitiveComponent");
    return ptr;
}

std::expected<bool, bool> UPrimitiveComponent::set_render_in_main_pass(bool value) {
    const auto c = UPrimitiveComponent::static_class();
    if (c == nullptr) {
        return std::unexpected(false);
    }

    static const auto func = c->find_function(L"SetRenderInMainPass");
    if (func == nullptr) {
        return std::unexpected(false);
    }

    struct {
        bool value{};
    } params{};

    params.value = value;

    this->process_event(func, &params);
    return true;
}

bool UPrimitiveComponent::is_rendering_in_main_pass() const {
    return this->get_bool_property(L"bRenderInMainPass");
}

std::expected<bool, bool> UPrimitiveComponent::set_render_custom_depth(bool value) {
    const auto c = UPrimitiveComponent::static_class();
    if (c == nullptr) {
        return std::unexpected(false);
    }

    static const auto func = c->find_function(L"SetRenderCustomDepth");
    if (func == nullptr) {
        return std::unexpected(false);
    }

    struct {
        bool value{};
    } params{};

    params.value = value;

    this->process_event(func, &params);
    return true;
}

bool UPrimitiveComponent::is_rendering_custom_depth() const {
    return this->get_bool_property(L"bRenderCustomDepth");
}
}