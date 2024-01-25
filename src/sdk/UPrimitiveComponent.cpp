#include "UObjectArray.hpp"
#include "UClass.hpp"

#include "UPrimitiveComponent.hpp"

namespace sdk {
UClass* UPrimitiveComponent::static_class() {
    static auto ptr = sdk::find_uobject<UClass>(L"Class /Script/Engine.PrimitiveComponent");
    return ptr;
}

void UPrimitiveComponent::set_render_in_main_pass(bool value) {
    const auto c = UPrimitiveComponent::static_class();
    if (c == nullptr) {
        return;
    }

    static const auto func = c->find_function(L"SetRenderInMainPass");
    if (func == nullptr) {
        return;
    }

    struct {
        bool value{};
    } params{};

    params.value = value;

    this->process_event(func, &params);
}
}