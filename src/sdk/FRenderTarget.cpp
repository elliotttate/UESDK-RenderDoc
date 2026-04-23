#include <spdlog/spdlog.h>

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <mutex>
#include <string_view>

#include <utility/Module.hpp>
#include <utility/Scan.hpp>

#include "FRenderTarget.hpp"

namespace {
bool is_shf_executable() {
    static const bool cached = []() {
        const auto path = utility::get_module_path(utility::get_executable());

        if (!path) {
            return false;
        }

        auto lowered = *path;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), ::tolower);
        return lowered.find("shf-win64-shipping.exe") != std::string::npos;
    }();

    return cached;
}

uintptr_t resolve_jmp_target(uintptr_t fn) {
    auto current = fn;

    for (uint32_t depth = 0; depth < 6; ++depth) {
        if (current == 0 || IsBadReadPtr((void*)current, 16)) {
            break;
        }

        const auto ix = utility::decode_one((uint8_t*)current);
        if (!ix) {
            break;
        }

        const auto mnemonic = std::string_view{ix->Mnemonic};
        if (!mnemonic.starts_with("JMP")) {
            break;
        }

        const auto resolved = utility::resolve_instruction(current);
        if (!resolved || resolved->addr == 0 || resolved->addr == current || IsBadReadPtr((void*)resolved->addr, 16)) {
            break;
        }

        current = resolved->addr;
    }

    return current;
}

int score_getter_shape(uintptr_t fn, std::optional<int32_t>& out_disp) {
    if (fn == 0 || IsBadReadPtr((void*)fn, 16)) {
        return (std::numeric_limits<int>::min)();
    }

    int score = 0;
    bool found_getter_mov = false;
    auto ip = fn;

    for (uint32_t step = 0; step < 12; ++step) {
        const auto ix = utility::decode_one((uint8_t*)ip);
        if (!ix) {
            break;
        }

        const auto mnemonic = std::string_view{ix->Mnemonic};
        const auto writes_mem = ix->Operands[0].Type == ND_OP_MEM;

        if (writes_mem) {
            score -= 40;
        }

        if (mnemonic.starts_with("CALL")) {
            score -= 120;
            break;
        }

        if (mnemonic.starts_with("MOV") || mnemonic.starts_with("LEA")) {
            if (ix->Operands[0].Type == ND_OP_REG &&
                ix->Operands[0].Info.Register.Reg == NDR_RAX &&
                ix->Operands[1].Type == ND_OP_MEM &&
                ix->Operands[1].Info.Memory.HasBase &&
                ix->Operands[1].Info.Memory.Base == NDR_RCX)
            {
                found_getter_mov = true;
                score += 120;

                if (ix->Operands[1].Info.Memory.HasDisp) {
                    out_disp = static_cast<int32_t>(ix->Operands[1].Info.Memory.Disp);
                    score += 20;
                }
            }
        }

        if (ix->Instruction == ND_INS_RETN) {
            score += found_getter_mov ? 30 : -20;
            break;
        }

        if (ip > (std::numeric_limits<uintptr_t>::max)() - ix->Length) {
            break;
        }

        ip += ix->Length;
    }

    return score;
}

struct RuntimeProbeResult {
    int score{(std::numeric_limits<int>::min)()};
    sdk::FRenderTarget::RenderTargetTextureGetterMode mode{sdk::FRenderTarget::RenderTargetTextureGetterMode::DirectRef};
};

const char* getter_mode_to_string(sdk::FRenderTarget::RenderTargetTextureGetterMode mode) {
    return mode == sdk::FRenderTarget::RenderTargetTextureGetterMode::OutParamRef ? "out-param" : "direct";
}

RuntimeProbeResult score_runtime_probe(const sdk::FRenderTarget* rt, uintptr_t fn) {
    using ProbeFn = FRHITexture2D** (*)(const sdk::FRenderTarget*, void*, void*, void*);

    RuntimeProbeResult result{};
    uint8_t scratch[0x80]{};
    FRHITexture2D** texture_ref = nullptr;

    __try {
        texture_ref = ((ProbeFn)fn)(rt, scratch, scratch, scratch);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        result.score = -300;
        return result;
    }

    if (texture_ref == nullptr) {
        result.score = -30;
        return result;
    }

    const auto scratch_ref = reinterpret_cast<FRHITexture2D**>(scratch);
    const auto returned_scratch = texture_ref == scratch_ref;

    if (returned_scratch) {
        result.mode = sdk::FRenderTarget::RenderTargetTextureGetterMode::OutParamRef;
    }

    if ((((uintptr_t)texture_ref) & (sizeof(void*) - 1)) != 0) {
        result.score = -220;
        return result;
    }

    if (IsBadReadPtr(texture_ref, sizeof(void*))) {
        result.score = -220;
        return result;
    }

    int score = 20;
    if (returned_scratch) {
        // Returning our scratch pointer means the function is likely using an out-parameter ABI.
        score += 110;
    } else {
        const auto texture_ref_ptr = (uintptr_t)texture_ref;
        const auto rt_ptr = (uintptr_t)rt;

        // FRenderTarget::GetRenderTargetTexture should normally return an address to
        // a pointer field on the target object. If it's far away from `this`, treat
        // it as suspicious to avoid selecting unrelated getters with similar shape.
        if (texture_ref_ptr >= rt_ptr && texture_ref_ptr < rt_ptr + 0x4000) {
            score += 80;
        } else {
            score -= 60;
        }
    }

    auto* texture = *texture_ref;

    if (texture == nullptr) {
        // Null may still be valid (for example before first render).
        result.score = score + 5;
        return result;
    }

    const auto texture_ptr = (uintptr_t)texture;
    if (texture_ptr < 0x10000 || IsBadReadPtr((void*)texture_ptr, sizeof(void*))) {
        result.score = -160;
        return result;
    }

    score += 30;

    // Render-target texture objects should normally be heap allocations. If we
    // land on module image memory here, this is often a false-positive getter.
    if (const auto texture_module = utility::get_module_within(texture_ptr); texture_module.has_value()) {
        const auto module_addr = reinterpret_cast<uintptr_t>(*texture_module);

        if (module_addr == reinterpret_cast<uintptr_t>(utility::get_executable())) {
            score -= is_shf_executable() ? 220 : 140;
        } else {
            score -= 90;
        }
    }

    uintptr_t vtable = 0;
    __try {
        vtable = *(uintptr_t*)texture_ptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        result.score = -160;
        return result;
    }

    if (vtable == 0 || IsBadReadPtr((void*)vtable, sizeof(void*))) {
        result.score = -140;
        return result;
    }

    score += 25;

    if (utility::get_module_within((uintptr_t)vtable).has_value()) {
        score += 20;
    }

    __try {
        auto* native = texture->get_native_resource();
        if (native != nullptr && native != reinterpret_cast<void*>(-1)) {
            score += 120;
        } else {
            score += 10;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        score -= 30;
    }

    result.score = score;
    return result;
}
}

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

    if (is_shf_executable()) {
        static std::once_flag s_shf_skip_log_once{};
        std::call_once(s_shf_skip_log_once, []() {
            SPDLOG_WARN("SHf detected: skipping FRenderTarget::GetRenderTargetTexture vtable probing for stability.");
        });
        return false;
    }

    static std::atomic<uint64_t> s_last_scan_tick{0};

    const auto now = GetTickCount64();
    const auto last_tick = s_last_scan_tick.load(std::memory_order_relaxed);

    if (last_tick != 0 && (now - last_tick) < 1000) {
        return false;
    }

    s_last_scan_tick.store(now, std::memory_order_relaxed);
    SPDLOG_INFO("Attempting to find FRenderTarget::GetRenderTargetTexture vtable index");

    int best_score = (std::numeric_limits<int>::min)();
    int best_probe = (std::numeric_limits<int>::min)();
    uint32_t best_index = 0;
    uintptr_t best_fn = 0;
    std::optional<int32_t> best_disp{};
    RenderTargetTextureGetterMode best_mode = RenderTargetTextureGetterMode::DirectRef;

    // Skip destructor slots and probe a larger range.
    for (uint32_t i = 1; i <= 48; ++i) try {
        const auto fn = (*(uintptr_t**)rt)[i];

        if (fn == 0 || IsBadReadPtr((void*)fn, sizeof(void*))) {
            continue;
        }

        const auto resolved_fn = resolve_jmp_target(fn);
        std::optional<int32_t> disp{};
        const auto shape_score = score_getter_shape(resolved_fn, disp);

        if (shape_score < 60) {
            continue;
        }

        const auto probe = score_runtime_probe(rt, resolved_fn);
        const auto probe_score = probe.score;
        const auto total_score = shape_score + probe_score;

        SPDLOG_INFO(
            "  FRenderTarget::GetRenderTargetTexture candidate vtable[{}]: fn={:x} shape={} probe={} total={} disp={} mode={}",
            i,
            resolved_fn,
            shape_score,
            probe_score,
            total_score,
            disp.has_value() ? std::to_string(*disp) : std::string{"n/a"},
            getter_mode_to_string(probe.mode)
        );

        if (probe_score > best_probe || (probe_score == best_probe && total_score > best_score)) {
            best_probe = probe_score;
            best_score = total_score;
            best_index = i;
            best_fn = resolved_fn;
            best_disp = disp;
            best_mode = probe.mode;
        }

        const bool strong_confidence = probe_score >= 160 || (probe_score >= 120 && total_score >= 220);
        const bool shf_confidence =
            is_shf_executable() &&
            probe_score >= 40 &&
            total_score >= 170 &&
            disp.has_value() &&
            *disp >= 0x200 &&
            *disp <= 0x400;

        if (strong_confidence || shf_confidence) {
            SPDLOG_INFO("Found FRenderTarget::GetRenderTargetTexture vtable index: {} (shape {} probe {} total {} mode {})", i, shape_score, probe_score, total_score, getter_mode_to_string(probe.mode));
            s_get_render_target_texture_index = i;
            s_get_render_target_texture_mode = probe.mode;
            return true;
        }
    } catch(...) {

    }

    // Keep a softer fallback when runtime validation is decent.
    const bool shf_soft_fallback =
        is_shf_executable() &&
        best_probe >= 40 &&
        best_score >= 160 &&
        best_disp.has_value() &&
        *best_disp >= 0x200 &&
        *best_disp <= 0x400;

    if (best_index != 0 && (best_probe >= 80 || shf_soft_fallback)) {
        SPDLOG_WARN(
            "Using best-effort FRenderTarget::GetRenderTargetTexture vtable index {} (probe {}, total {}, fn {:x}, disp {}).",
            best_index,
            best_probe,
            best_score,
            best_fn,
            best_disp.has_value() ? std::to_string(*best_disp) : std::string{"n/a"}
        );
        s_get_render_target_texture_index = best_index;
        s_get_render_target_texture_mode = best_mode;
        return true;
    }

    if (best_index != 0) {
        SPDLOG_WARN(
            "Failed to confidently resolve FRenderTarget::GetRenderTargetTexture vtable index (best index {} probe {} total {} fn {:x} disp {}).",
            best_index,
            best_probe,
            best_score,
            best_fn,
            best_disp.has_value() ? std::to_string(*best_disp) : std::string{"n/a"}
        );
    } else {
        SPDLOG_WARN("Failed to find FRenderTarget::GetRenderTargetTexture vtable index (no viable candidates)");
    }

    const auto version = sdk::get_file_version_info();

    if (version.dwFileVersionMS == 0x00050005 || version.dwFileVersionMS == 0x00050006) {
        SPDLOG_WARN("Failed to pattern-match FRenderTarget::GetRenderTargetTexture; defaulting UE5.5/5.6 to vtable index 2");
        s_get_render_target_texture_index = 2;
        s_get_render_target_texture_mode = RenderTargetTextureGetterMode::DirectRef;
        return true;
    }

    return false;
}
}
