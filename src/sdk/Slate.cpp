#include <spdlog/spdlog.h>

#include <cstdlib>
#include <cstring>
#include <array>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>
#include <locale>
#include <codecvt>

#include <spdlog/fmt/fmt.h>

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

        const auto env_override =
#ifdef _WIN32
            _wgetenv(L"UEVR_SLATE_DRAW_WINDOW_STRING_HINT");
#else
            []() -> const wchar_t* {
                if (const auto narrow_env = std::getenv("UEVR_SLATE_DRAW_WINDOW_STRING_HINT")) {
                    static std::wstring wide_env{};
                    wide_env.assign(narrow_env, narrow_env + std::strlen(narrow_env));
                    return wide_env.c_str();
                }

                return nullptr;
            }();
#endif

        const auto try_candidate = [&](const wchar_t* ref_string) -> std::optional<uintptr_t> {
            const auto ref_string_label = [&]() -> std::string {
                if (!ref_string) {
                    return {};
                }

                const std::wstring_view wide_ref{ref_string, std::wcslen(ref_string)};
                static std::wstring_convert<std::codecvt_utf8<wchar_t>> converter{};
                return converter.to_bytes(wide_ref.data(), wide_ref.data() + wide_ref.size());
            }();

            SPDLOG_INFO("Trying to find SlateRHIRenderer::DrawWindow_RenderThread via '{}'", ref_string_label);

            if (const auto ref = utility::find_function_from_string_ref(module, ref_string, true)) {
                SPDLOG_INFO(" Found reference via '{}'", ref_string_label);

                if (const auto func = utility::find_function_start_with_call(*ref)) {
                    SPDLOG_INFO("Found SlateRHIRenderer::DrawWindow_RenderThread at {:x}", *func);
                    return func;
                }

                SPDLOG_INFO(" Reference via '{}' did not resolve to function start", ref_string_label);
            }

            return std::nullopt;
        };

        if (env_override) {
            if (const auto func = try_candidate(env_override)) {
                return func;
            }
        }

        // Ordered from most specific to most generic to avoid false positives.
        const std::array fallback_strings{
            L"SlateWindowRT",      // UE5.7 (TRACE_CPUPROFILER_EVENT_SCOPE_TEXT renamed)
            L"SlateOutputTexture", // >= UE5.5
            L"SlateBatches",       // Generic UE5
            L"UITargetRT"           // UE5.4
        };

        for (const auto* ref_string : fallback_strings) {
            if (const auto func = try_candidate(ref_string)) {
                return func;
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
}
}