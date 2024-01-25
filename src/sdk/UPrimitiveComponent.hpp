#pragma once

#include "USceneComponent.hpp"

namespace sdk {
class UPrimitiveComponent : public USceneComponent {
public:
    static UClass* static_class();

public:
    void set_render_in_main_pass(bool value);
};
}