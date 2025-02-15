#include <spdlog/spdlog.h>

#include <Windows.h>

#include <utility/Scan.hpp>

#include "FRenderTarget.hpp"

namespace sdk {
void FRenderTarget::update_offsets(const FRenderTarget* rt) {
    update_get_display_gamma_index(rt);
    update_get_render_target_texture_index(rt);
}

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

// The only reason I'm doing this instead of using index 1
// is because on pre-compiled builds of UE5, the index is not 1 for some reason, it's 2.
// Or there are some compiler shenanigans going on, I'm not sure.
// Also, this function in particular is meant to be called on the base FRenderTarget,
// not overrides.
bool FRenderTarget::update_get_render_target_texture_index(const FRenderTarget* rt) {
    if (s_get_render_target_texture_index) {
        return true;
    }

    if (rt == nullptr) {
        return false;
    }

    SPDLOG_INFO("Attempting to find FRenderTarget::GetRenderTargetTexture vtable index");

    // Skip the destructor
    for (uint32_t i = 1; i <= 6; ++i) try {
        const auto fn = (*(uintptr_t**)rt)[i];

        if (fn == 0 || IsBadReadPtr((void*)fn, sizeof(void*))) {
            break; // We've gone too far
        }

        // Literally just look for a lea rax, [rcx + ?] instruction
        // This might be kind of naive, we could do a deeper scan, but should work on UE5.
        const auto decoded = utility::decode_one((uint8_t*)fn);

        if (!decoded) {
            break; // We've gone too far
        }

        if (!std::string_view{decoded->Mnemonic}.starts_with("LEA")) {
            continue;
        }

        // The lea reg part
        if (decoded->Operands[0].Type != ND_OP_REG || decoded->Operands[0].Info.Register.Reg != NDR_RAX) {
            continue;
        }

        // The memory part
        if (decoded->Operands[1].Type != ND_OP_MEM || !decoded->Operands[1].Info.Memory.HasBase || decoded->Operands[1].Info.Memory.Base != NDR_RCX) {
            continue;
        }

        // The offset/displacement
        if (!decoded->Operands[1].Info.Memory.HasDisp) {
            continue;
        }

        SPDLOG_INFO("Found FRenderTarget::GetRenderTargetTexture vtable index: {}", i);
        s_get_render_target_texture_index = i;
        return true;
    } catch(...) {

    }

    SPDLOG_WARN("Failed to find FRenderTarget::GetRenderTargetTexture vtable index, defaulting to 1");
    s_get_render_target_texture_index = 1;

    return false;
}
}