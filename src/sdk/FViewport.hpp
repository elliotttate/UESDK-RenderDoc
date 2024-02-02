#pragma once

#include <cstdint>
#include <optional>

namespace sdk {
class FViewport {
public:
    static std::optional<size_t> get_debug_canvas_index();

private:
};
}