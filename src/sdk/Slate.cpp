#include <spdlog/spdlog.h>

#include <array>
#include <algorithm>
#include <vector>
#include <limits>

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

        const auto get_distance_to_ret = [](uintptr_t addr) -> size_t {
            size_t distance_to_ret = 0;

            utility::exhaustive_decode((uint8_t*)addr, 1000, [&](utility::ExhaustionContext& ctx) -> utility::ExhaustionResult {
                ++distance_to_ret;

                // Calls can branch into unrelated regions; treat them as stepped-over blocks.
                if (ctx.instrux.BranchInfo.IsBranch && std::string_view{ctx.instrux.Mnemonic}.starts_with("CALL")) {
                    return utility::ExhaustionResult::STEP_OVER;
                }

                return utility::ExhaustionResult::CONTINUE;
            });

            return distance_to_ret;
        };

        const auto gather_displacement_refs = [&](std::wstring_view marker) -> std::vector<uintptr_t> {
            std::vector<uintptr_t> refs{};

            auto datas = utility::scan_strings(module, marker.data(), true);
            if (datas.empty()) {
                datas = utility::scan_strings(module, marker.data(), false);
            }

            for (const auto data : datas) {
                auto disp_refs = utility::scan_displacement_references(module, data);
                refs.insert(refs.end(), disp_refs.begin(), disp_refs.end());
            }

            std::sort(refs.begin(), refs.end());
            refs.erase(std::unique(refs.begin(), refs.end()), refs.end());
            return refs;
        };

        std::vector<uintptr_t> refs{};

        auto slate_render_to_target_refs = gather_displacement_refs(L"SlateRenderToTarget");
        refs.insert(refs.end(), slate_render_to_target_refs.begin(), slate_render_to_target_refs.end());

        auto slate3d_refs = gather_displacement_refs(L"Slate3D");
        refs.insert(refs.end(), slate3d_refs.begin(), slate3d_refs.end());

        std::sort(refs.begin(), refs.end());
        refs.erase(std::unique(refs.begin(), refs.end()), refs.end());

        if (refs.empty()) {
            SPDLOG_ERROR("Failed to find any string references for Slate3DRenderer::DrawWindowToTarget_RenderThread");
            return std::nullopt;
        }

        SPDLOG_INFO("Found {} candidate string references for Slate3D renderer", refs.size());

        int64_t best_score = std::numeric_limits<int64_t>::lowest();
        std::optional<uintptr_t> best{};

        const auto evaluate_ref = [&](uintptr_t ref) {
            std::vector<uintptr_t> starts{};

            const auto push_unique = [&](const std::optional<uintptr_t>& value) {
                if (!value.has_value() || *value == 0) {
                    return;
                }

                starts.push_back(*value);
            };

            push_unique(utility::find_function_start(ref));
            push_unique(utility::find_function_start_unwind(ref));
            push_unique(utility::find_function_start_with_call(ref));

            const auto initial_count = starts.size();

            // Walk one or more chained unwind ranges backwards to recover the true top-level start.
            // SHf has been observed returning a mid-function start here.
            for (size_t i = 0; i < initial_count; ++i) {
                auto current = starts[i];

                for (size_t step = 0; step < 8; ++step) {
                    if (current <= 1) {
                        break;
                    }

                    const auto previous = utility::find_function_start_unwind(current - 1);

                    if (!previous || *previous >= current) {
                        break;
                    }

                    // Avoid wandering into unrelated far-away functions.
                    if ((current - *previous) > 0x1000) {
                        break;
                    }

                    starts.push_back(*previous);
                    current = *previous;
                }
            }

            std::sort(starts.begin(), starts.end());
            starts.erase(std::unique(starts.begin(), starts.end()), starts.end());

            for (const auto start : starts) {
                if (start > ref || (ref - start) > 0x4000) {
                    continue;
                }

                const auto distance_to_ret = get_distance_to_ret(start);

                // Wrappers/thunks are very short and unstable hook targets for this path.
                if (distance_to_ret < 90) {
                    continue;
                }

                const bool has_target_marker = utility::find_string_reference_in_path(start, L"SlateRenderToTarget", false).has_value();
                const bool has_slate3d_marker = utility::find_string_reference_in_path(start, L"Slate3D", false).has_value();

                int64_t score = static_cast<int64_t>(distance_to_ret);

                if (has_target_marker) {
                    score += 10000;
                }

                if (has_slate3d_marker) {
                    score += 2500;
                }

                score -= static_cast<int64_t>((ref - start) / 8);

                if (score > best_score) {
                    best_score = score;
                    best = start;
                }
            }
        };

        for (const auto ref : refs) {
            evaluate_ref(ref);
        }

        if (!best) {
            SPDLOG_ERROR("Failed to resolve stable function start for Slate3DRenderer::DrawWindowToTarget_RenderThread");
            return std::nullopt;
        }

        SPDLOG_INFO("Found Slate3DRenderer::DrawWindowToTarget_RenderThread at {:x}", *best);
        return *best;
    }();

    return result;
}
}
}
