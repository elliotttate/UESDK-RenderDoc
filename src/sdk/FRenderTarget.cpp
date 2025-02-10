#include <spdlog/spdlog.h>

#include <Windows.h>

#include "FRenderTarget.hpp"

namespace sdk {
bool FRenderTarget::update_get_display_gamma_index(const FRenderTarget* rt) {
    if (s_display_gamma_index) {
        return true;
    }

    if (rt == nullptr) {
        return false;
    }

    SPDLOG_INFO("Attempting to find FRenderTarget::GetDisplayGamma vtable index");

    using GenericFloatFn = float (*)(const FRenderTarget*, void* rdx, void* r8, void* r9);

    // Skip the destructor and GetRenderTargetTexture
    for (uint32_t i = 2; i <= 6; ++i) try {
        uint8_t garbage_data[0x100]{};
        const auto fn = (*(GenericFloatFn**)rt)[i];

        if (fn == nullptr || IsBadReadPtr(fn, sizeof(void*))) {
            break; // We've gone too far
        }

        const auto potential_valid_float = fn(rt, garbage_data, garbage_data, garbage_data);

        if (potential_valid_float > 0.0f && potential_valid_float <= 5.0f) {
            s_display_gamma_index = i;
            SPDLOG_INFO("Found FRenderTarget::GetDisplayGamma vtable index: {}, returned {}", s_display_gamma_index.value(), potential_valid_float);
            return true;
        }
    } catch(...) {

    }

    SPDLOG_WARN("Failed to find FRenderTarget::GetDisplayGamma vtable index");

    return false;
}
}