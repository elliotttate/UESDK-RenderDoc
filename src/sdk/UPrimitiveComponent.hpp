#pragma once

#include "USceneComponent.hpp"

namespace sdk {
class UPrimitiveComponent : public USceneComponent {
public:
    static UClass* static_class();
};
}