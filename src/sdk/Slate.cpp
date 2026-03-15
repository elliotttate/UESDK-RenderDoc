#include <array>

#include <spdlog/spdlog.h>
#include <utility/String.hpp>

#include <utility/Scan.hpp>
#include <tracy/Tracy.hpp>

#include "EngineModule.hpp"
#include "CVar.hpp"
#include "Slate.hpp"

namespace sdk {
namespace slate {
namespace {
enum class OwnerRefKind : uint8_t {
    Any,
    CallLike,
    NonCallLike,
};

static std::optional<uintptr_t> find_owner_function(HMODULE module, uintptr_t target, OwnerRefKind kind) {
    const auto refs = utility::scan_displacement_references(module, target);

    for (const auto ref : refs) {
        const auto resolved = utility::resolve_instruction(ref);

        if (!resolved) {
            continue;
        }

        const auto mnemonic = std::string_view{resolved->instrux.Mnemonic};
        const bool is_call_like = mnemonic.starts_with("CALL") || mnemonic.starts_with("JMP");

        if (kind == OwnerRefKind::CallLike && !is_call_like) {
            continue;
        }

        if (kind == OwnerRefKind::NonCallLike && is_call_like) {
            continue;
        }

        const auto owner = utility::find_function_start_unwind(ref);

        if (!owner || *owner == target) {
            continue;
        }

        return owner;
    }

    return std::nullopt;
}

static uintptr_t maybe_promote_draw_window_owner(HMODULE module, uintptr_t seed, std::string_view source_label) {
    auto promoted = seed;

    if (const auto owner = find_owner_function(module, promoted, OwnerRefKind::CallLike)) {
        SPDLOG_INFO("Promoting {} seed {:x} to direct call owner {:x}", source_label, promoted, *owner);
        promoted = *owner;
    }

    if (const auto owner = find_owner_function(module, promoted, OwnerRefKind::CallLike)) {
        SPDLOG_INFO("Promoting {} seed {:x} to second-level call owner {:x}", source_label, promoted, *owner);
        promoted = *owner;
    }

    if (const auto owner = find_owner_function(module, promoted, OwnerRefKind::NonCallLike)) {
        SPDLOG_INFO("Promoting {} seed {:x} to outer non-call owner {:x}", source_label, promoted, *owner);
        promoted = *owner;
    }

    return promoted;
}
}

std::optional<uintptr_t> locate_draw_window_renderthread_fn_alternate() {
    static auto result = []() -> std::optional<uintptr_t> {
        ZoneScopedN("sdk::slate::locate_draw_window_renderthread_fn_alternate static init");
        SPDLOG_INFO("Attempting to locate SlateRHIRenderer::DrawWindow_RenderThread (alternate scan)");

        const auto module = sdk::get_ue_module(L"SlateRHIRenderer");

        if (!module) {
            SPDLOG_ERROR("Failed to get module");
            return std::nullopt;
        }

        static constexpr std::array explicit_strings{
            L"SlateRHIRenderer::DrawWindow_RenderThread",
        };
        static constexpr std::array fallback_strings_narrow{
            "Slate::DrawWindow_RenderThread",
        };
        static constexpr std::array helper_strings{
            L"UITargetRT",
            L"SlateBatches",
            L"SlateOutputTexture",
            L"SlateOutputTarget",
        };

        for (const auto& str : explicit_strings) {
            SPDLOG_INFO("Trying to locate SlateRHIRenderer::DrawWindow_RenderThread via {}", utility::narrow(str));
            const auto ref = utility::find_function_from_string_ref(module, str, true);

            if (ref) {
                SPDLOG_INFO("Found explicit DrawWindow string owner at {:x}", *ref);
                return *ref;
            }
        }

        for (const auto& str : fallback_strings_narrow) {
            SPDLOG_INFO("Trying to locate SlateRHIRenderer::DrawWindow_RenderThread via {}", str);
            const auto ref = utility::find_function_from_string_ref(module, str, true);

            if (ref) {
                SPDLOG_INFO("Found explicit DrawWindow string owner at {:x}", *ref);
                return *ref;
            }
        }

        for (const auto& str : helper_strings) {
            SPDLOG_INFO("Trying to locate SlateRHIRenderer::DrawWindow_RenderThread via {}", utility::narrow(str));
            const auto ref = utility::find_function_from_string_ref(module, str, true);

            if (!ref) {
                continue;
            }

            const auto promoted = maybe_promote_draw_window_owner(module, *ref, utility::narrow(str));

            SPDLOG_INFO("Found SlateRHIRenderer::DrawWindow_RenderThread at {:x}", promoted);
            return promoted;
        }

        SPDLOG_WARN("String based search failed; falling back to Slate.DrawToVRRenderTarget usage scan");
        return locate_draw_window_renderthread_fn();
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
}
}
