#pragma once

#include <expected>

#include "USceneComponent.hpp"

namespace sdk {
class UPrimitiveComponent : public USceneComponent {
public:
    static UClass* static_class();

public:
    std::expected<bool, bool> set_render_in_main_pass(bool value);
    bool is_rendering_in_main_pass() const;

    std::expected<bool, bool> set_render_custom_depth(bool value);
    bool is_rendering_custom_depth() const;
};
}