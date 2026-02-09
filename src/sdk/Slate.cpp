#include <spdlog/spdlog.h>

#include <array>
#include <algorithm>

#include <utility/Scan.hpp>
#include <tracy/Tracy.hpp>

#include "EngineModule.hpp"
#include "CVar.hpp"
#include "Slate.hpp"

namespace sdk {
namespace slate {
std::optional<uintptr_t> locate_draw_window_renderthread_fn_alternate() {
    static auto result = []() -> std::optional<uintptr_t> {
        ZoneScopedN("sdk::slate::locate_draw_window_renderthread_fn_alternate static init");
        SPDLOG_INFO("Attempting to locate SlateRHIRenderer::DrawWindow_RenderThread (alternate scan)");

        const auto module = sdk::get_ue_module(L"SlateRHIRenderer");

        if (!module) {
            SPDLOG_ERROR("Failed to get module");
            return std::nullopt;
        }

        // UE5.4
        auto ref = utility::find_function_from_string_ref(module, L"UITargetRT", true);

        // Generic UE5
        if (!ref) {
            SPDLOG_INFO("Failed to find UITargetRT, trying SlateBatches");
            ref = utility::find_function_from_string_ref(module, L"SlateBatches", true);
        }

        // >= UE5.5
        if (!ref) {
            SPDLOG_INFO("Failed to find SlateBatches, trying SlateOutputTexture (>= UE 5.5)");
            ref = utility::find_function_from_string_ref(module, L"SlateOutputTexture", true);
        }

        const auto looks_like_sane_target = [](uintptr_t candidate) -> bool {
            size_t distance_to_ret = 0;

            utility::exhaustive_decode((uint8_t*)candidate, 1000, [&](utility::ExhaustionContext& ctx) -> utility::ExhaustionResult {
                ++distance_to_ret;

                if (ctx.instrux.BranchInfo.IsBranch && std::string_view{ctx.instrux.Mnemonic}.starts_with("CALL")) {
                    return utility::ExhaustionResult::STEP_OVER;
                }

                return utility::ExhaustionResult::CONTINUE;
            });

            // Alternate scan should only hook a substantial function body.
            // Small wrappers often resolve to the wrong Slate entry point.
            if (distance_to_ret < 120u) {
                return false;
            }

            if (const auto slate3d = locate_draw_window_to_target_renderthread_fn(); slate3d.has_value()) {
                const auto delta = (candidate > *slate3d) ? (candidate - *slate3d) : (*slate3d - candidate);
                if (delta <= 0x2000) {
                    return false;
                }
            }

            return true;
        };

        if (ref) {
            const std::array<std::optional<uintptr_t>, 2> candidates{
                utility::find_function_start(*ref),
                utility::find_function_start_with_call(*ref)
            };

            for (const auto& candidate : candidates) {
                if (!candidate) {
                    continue;
                }

                if (!looks_like_sane_target(*candidate)) {
                    SPDLOG_WARN("Rejecting alternate Slate draw candidate {:x} (failed sanity checks).", *candidate);
                    continue;
                }

                SPDLOG_INFO("Found SlateRHIRenderer::DrawWindow_RenderThread at {:x}", *candidate);
                return candidate;
            }
        }

        SPDLOG_ERROR("Failed to locate SlateRHIRenderer::DrawWindow_RenderThread (alternate scan)");

        return std::nullopt;
    }();

    return result;
}

std::optional<uintptr_t> locate_draw_window_renderthread_fn() {
    static auto result = []() -> std::optional<uintptr_t> {
        ZoneScopedN("sdk::slate::locate_draw_window_renderthread_fn static init");
        SPDLOG_INFO("Attempting to locate SlateRHIRenderer::DrawWindow_RenderThread");

        const auto module = sdk::get_ue_module(L"SlateRHIRenderer");

        if (!module) {
            SPDLOG_ERROR("Failed to get module");
            return std::nullopt;
        }

        // This is in the middle of the function. We need to scan backwards until
        // we run into something that looks like the start of a function.
        const auto draw_to_vr_rt_usage_location = sdk::vr::get_slate_draw_to_vr_render_target_usage_location();

        if (!draw_to_vr_rt_usage_location) {
            SPDLOG_ERROR("Failed to get draw to vr rt usage location, cannot continue");
            return std::nullopt;
        }

        for (auto func = utility::find_function_start(*draw_to_vr_rt_usage_location);
            func.has_value();
            func = utility::find_function_start(*func - 1))
        {
            SPDLOG_INFO("Checking if {:x} is SlateRHIRenderer::DrawWindow_RenderThread", *func);
            auto ref = utility::scan_displacement_reference(module, *func);

            if (!ref) {
                // Fallback scan for obfuscated binaries
                SPDLOG_INFO("Performing fallback scan for obfuscated binaries");

                // Function wrapper that just jmps into the function we are looking for
                // protected/obfuscated binaries usually generate this.
                try {
                    ref = utility::scan_relative_reference_strict(module, *func, "E9");

                    if (ref) {
                        ref = utility::scan_displacement_reference(module, *ref - 1);
                    }
                } catch(...) {

                }

                if (!ref) {
                    SPDLOG_INFO(" No reference found");
                    continue;
                }
            }

            SPDLOG_INFO(" Displacement found at {:x}", *ref);

            const auto resolved = utility::resolve_instruction(*ref);

            if (!resolved) {
                SPDLOG_INFO(" Could not resolve instruction");
                continue;
            }

            if (std::string_view{resolved->instrux.Mnemonic}.starts_with("CALL")) {
                SPDLOG_INFO("Found SlateRHIRenderer::DrawWindow_RenderThread at {:x}", *func);
                return *func;
            }
        }

        SPDLOG_ERROR("Failed to locate SlateRHIRenderer::DrawWindow_RenderThread");
        return std::nullopt;
    }();

    return result;
}

std::optional<uintptr_t> locate_draw_window_to_target_renderthread_fn() {
    static auto result = []() -> std::optional<uintptr_t> {
        ZoneScopedN("sdk::slate::locate_draw_window_to_target_renderthread_fn static init");
        SPDLOG_INFO("Attempting to locate Slate3DRenderer::DrawWindowToTarget_RenderThread");

        const auto module = sdk::get_ue_module(L"SlateRHIRenderer");

        if (!module) {
            SPDLOG_ERROR("Failed to get module");
            return std::nullopt;
        }

        // SHf/UE5.4 path tends to carry this literal in the function body.
        auto ref = utility::find_function_from_string_ref(module, L"SlateRenderToTarget", true);

        // Fallback marker for nearby rendering flow.
        if (!ref) {
            SPDLOG_INFO("Failed to find SlateRenderToTarget, trying Slate3D");
            ref = utility::find_function_from_string_ref(module, L"Slate3D", true);
        }

        if (!ref) {
            SPDLOG_ERROR("Failed to locate Slate3DRenderer::DrawWindowToTarget_RenderThread");
            return std::nullopt;
        }

        auto func = utility::find_function_start(*ref);

        if (!func) {
            SPDLOG_ERROR("Failed to resolve function start for Slate3DRenderer::DrawWindowToTarget_RenderThread");
            return std::nullopt;
        }

        SPDLOG_INFO("Found Slate3DRenderer::DrawWindowToTarget_RenderThread at {:x}", *func);
        return *func;
    }();

    return result;
}
}
}
