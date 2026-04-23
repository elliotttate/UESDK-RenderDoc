#include <spdlog/spdlog.h>

#include <Windows.h>

#include <utility/Scan.hpp>
#include <utility/Module.hpp>

#include "Utility.hpp"
#include "FRenderTarget.hpp"

namespace sdk {
void FRenderTarget::update_offsets(const FRenderTarget* rt) {
    if (rt != nullptr && (!s_display_gamma_index || !s_get_render_target_texture_index)) {
        const auto vtable = *(uintptr_t**)rt;
        const auto module = vtable != nullptr ? utility::get_module_within(vtable).value_or(nullptr) : nullptr;

        if (module != nullptr) {
            if (const auto cached = discovery_cache::load_entry("frendertarget_vtable_indices", module)) {
                const auto display_gamma_index = cached->value("display_gamma_index", UINT32_MAX);
                const auto render_target_texture_index = cached->value("render_target_texture_index", UINT32_MAX);

                auto validate_display_gamma_index = [&](uint32_t index) {
                    if (index < 2 || index > 6) {
                        return false;
                    }

                    using GenericFloatFn = float (*)(const FRenderTarget*, void* rdx, void* r8, void* r9);
                    const auto fn = (*(GenericFloatFn**)rt)[index];

                    if (fn == nullptr || IsBadReadPtr(fn, sizeof(void*))) {
                        return false;
                    }

                    try {
                        uint8_t garbage_data[0x100]{};
                        const auto value = fn(rt, garbage_data, garbage_data, garbage_data);
                        return value > 0.0f && value <= 5.0f;
                    } catch (...) {
                        return false;
                    }
                };

                auto validate_rt_texture_index = [&](uint32_t index) {
                    if (index < 1 || index > 6) {
                        return false;
                    }

                    const auto fn = (*(uintptr_t**)rt)[index];

                    if (fn == 0 || IsBadReadPtr((void*)fn, sizeof(void*))) {
                        return false;
                    }

                    const auto decoded = utility::decode_one((uint8_t*)fn);

                    if (!decoded) {
                        return false;
                    }

                    return std::string_view{decoded->Mnemonic}.starts_with("LEA") &&
                           decoded->Operands[0].Type == ND_OP_REG &&
                           decoded->Operands[0].Info.Register.Reg == NDR_RAX &&
                           decoded->Operands[1].Type == ND_OP_MEM &&
                           decoded->Operands[1].Info.Memory.HasBase &&
                           decoded->Operands[1].Info.Memory.Base == NDR_RCX &&
                           decoded->Operands[1].Info.Memory.HasDisp;
                };

                if (validate_display_gamma_index(display_gamma_index) && validate_rt_texture_index(render_target_texture_index)) {
                    s_display_gamma_index = display_gamma_index;
                    s_get_render_target_texture_index = render_target_texture_index;
                    SPDLOG_INFO("Reused cached FRenderTarget vtable indices");
                    return;
                }

                discovery_cache::invalidate_entry("frendertarget_vtable_indices");
            }
        }
    }

    update_get_display_gamma_index(rt);
    update_get_render_target_texture_index(rt);

    if (rt != nullptr && s_display_gamma_index && s_get_render_target_texture_index) {
        const auto vtable = *(uintptr_t**)rt;
        const auto module = vtable != nullptr ? utility::get_module_within(vtable).value_or(nullptr) : nullptr;

        if (module != nullptr) {
            discovery_cache::save_entry("frendertarget_vtable_indices", module, {
                {"display_gamma_index", *s_display_gamma_index},
                {"render_target_texture_index", *s_get_render_target_texture_index}
            });
        }
    }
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

    const auto version = sdk::get_file_version_info();

    if (version.dwFileVersionMS == 0x00050005 || version.dwFileVersionMS == 0x00050006) {
        SPDLOG_WARN("Failed to pattern-match FRenderTarget::GetRenderTargetTexture; defaulting UE5.5/5.6 to vtable index 2");
        s_get_render_target_texture_index = 2;
        return true;
    }

    SPDLOG_WARN("Failed to find FRenderTarget::GetRenderTargetTexture vtable index, defaulting to 1");
    s_get_render_target_texture_index = 1;

    return false;
}
}
