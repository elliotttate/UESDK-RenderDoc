#include "UObjectArray.hpp"

#include "UMotionControllerComponent.hpp"

namespace sdk {
UClass* UMotionControllerComponent::static_class() {
    static auto result = sdk::find_uobject<UClass>(L"Class /Script/HeadMountedDisplay.MotionControllerComponent");
    return result;
}
}