#pragma once

#include <cstdint>
#include <optional>

namespace sdk {
class FCanvas;
}

namespace sdk {
class FViewport {
public:
    static std::optional<size_t> get_debug_canvas_index();

public:
    FCanvas* get_debug_canvas() const {
        const auto vtable = *(FCanvas* (***)(const FViewport*))this;
        if (vtable == nullptr) {
            return nullptr;
        }

        const auto index = get_debug_canvas_index();

        if (!index.has_value()) {
            return nullptr;
        }

        const auto func = vtable[index.value()];
        return func(this);
    }

private:
};
}