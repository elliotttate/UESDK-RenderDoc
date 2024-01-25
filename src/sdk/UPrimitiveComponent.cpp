#include "UObjectArray.hpp"

#include "UPrimitiveComponent.hpp"

namespace sdk {
UClass* UPrimitiveComponent::static_class() {
    static auto ptr = sdk::find_uobject<UClass>(L"Class /Script/Engine.PrimitiveComponent");
    return ptr;
}
} 