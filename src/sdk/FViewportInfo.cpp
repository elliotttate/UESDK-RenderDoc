#include <windows.h>

#include <algorithm>
#include <array>
#include <mutex>
#include <optional>
#include <string>

#include <spdlog/spdlog.h>

#include <bdshemu.h>

#include <utility/Emulation.hpp>
#include <utility/Module.hpp>
#include <utility/Scan.hpp>

#include "FViewportInfo.hpp"
#include "DynamicRHI.hpp"

namespace {
bool is_likely_d3d_or_dxgi_module(std::string_view module_path_lower) {
    return module_path_lower.ends_with("d3d11.dll") ||
        module_path_lower.ends_with("d3d12.dll") ||
        module_path_lower.ends_with("d3d12core.dll") ||
        module_path_lower.ends_with("dxgi.dll") ||
        module_path_lower.ends_with("d3d12sdklayers.dll") ||
        module_path_lower.ends_with("d3d11_1sdklayers.dll") ||
        module_path_lower.ends_with("d3d11_2sdklayers.dll") ||
        module_path_lower.ends_with("d3d11_3sdklayers.dll") ||
        module_path_lower.ends_with("d3d11on12.dll");
}

std::optional<uintptr_t> get_dynamic_rhi_module_base() {
    static std::optional<uintptr_t> cached{};
    static bool attempted = false;

    if (attempted) {
        return cached;
    }

    attempted = true;

    auto* rhi = sdk::FDynamicRHI::get();
    if (rhi == nullptr) {
        return cached;
    }

    void* vtable = nullptr;
    __try {
        vtable = *(void**)rhi;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        vtable = nullptr;
    }

    if (vtable == nullptr) {
        return cached;
    }

    if (const auto module = utility::get_module_within(vtable); module) {
        cached = reinterpret_cast<uintptr_t>(*module);
    }

    return cached;
}

bool is_probable_rhi_object(uintptr_t ptr) {
    if (ptr == 0 || IsBadReadPtr((void*)ptr, sizeof(void*))) {
        return false;
    }

    const auto vtable = *(uintptr_t*)ptr;
    if (vtable == 0 || IsBadReadPtr((void*)vtable, sizeof(void*))) {
        return false;
    }

    const auto first_func = *(uintptr_t*)vtable;
    if (first_func == 0 || IsBadReadPtr((void*)first_func, sizeof(void*))) {
        return false;
    }

    const auto module_within = utility::get_module_within(first_func);
    if (!module_within) {
        return false;
    }

    if (const auto rhi_module = get_dynamic_rhi_module_base(); rhi_module &&
        *rhi_module == reinterpret_cast<uintptr_t>(*module_within)) {
        return true;
    }

    const auto module_path = utility::get_module_path(*module_within);
    if (!module_path) {
        return false;
    }

    auto module_path_lower = *module_path;
    std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);
    return is_likely_d3d_or_dxgi_module(module_path_lower);
}

bool shemu_emulate_once_safe(utility::ShemuContext* emu) {
    __try {
        return emu->emulate() == SHEMU_SUCCESS;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
}

namespace sdk {
static uint32_t g_rt_provider_vfunc_index = 0;
static uint32_t g_rt_provider_offset = 0;
static uint32_t g_direct_texture_offset = 0;
static uint64_t g_last_provider_resolve_attempt_ms = 0;
static uint64_t g_last_provider_call_exception_ms = 0;

IViewportRenderTargetProvider* FViewportInfo::get_rt_provider(FRHITexture2D* known_tex) {
    // If the caller does not have a known UI/render texture yet, fall back to
    // the direct viewport texture anchor. This keeps provider discovery working
    // during startup without forcing every caller to seed known_tex first.
    if (known_tex == nullptr) {
        auto* direct_texture = get_direct_render_target_texture();

        // Only seed from direct viewport texture when the candidate can resolve
        // to a native resource. This prevents false-positive offsets from
        // poisoning provider discovery.
        if (direct_texture != nullptr && direct_texture->get_native_resource() != nullptr) {
            known_tex = direct_texture;
            static std::once_flag s_seed_log_once{};
            std::call_once(s_seed_log_once, []() {
                SPDLOG_INFO("FViewportInfo::get_rt_provider seeding known_tex from direct viewport texture.");
            });
        }
    }

    auto resolve_offset = [this](FRHITexture2D* known_tex, uint32_t& out_vfunc_index) -> uint32_t {
        auto try_resolve_from_vfunc = [&](uintptr_t provider_ptr, uintptr_t vfunc) -> bool {
            if (vfunc == 0 || IsBadReadPtr((void*)vfunc, sizeof(void*))) {
                return false;
            }

            const auto module = utility::get_module_within(vfunc);

            if (!module) {
                return false;
            }

            utility::ShemuContext emu{*module};

            emu.ctx->MemThreshold = 100;
            emu.ctx->Registers.RegRcx = provider_ptr;
            emu.ctx->Registers.RegRip = vfunc;

            while (true) {
                if (!shemu_emulate_once_safe(&emu) || emu.ctx->InstructionsCount > 100) {
                    return false;
                }

                // Skip nested calls that shemu cannot emulate and force success paths.
                const auto ix = utility::decode_one((uint8_t*)emu.ctx->Registers.RegRip);

                if (!ix) {
                    break;
                }

                if (std::string_view{ix->Mnemonic}.starts_with("CALL")) {
                    emu.ctx->Registers.RegRip += ix->Length;
                    emu.ctx->Registers.RegRax = 1;
                    continue;
                }
            }

            const auto rax = emu.ctx->Registers.RegRax;

            if (rax == 0 || IsBadReadPtr((void*)rax, sizeof(void*) + 0x20)) {
                return false;
            }

            const auto resource = (sdk::FSlateResource*)rax;

            if (known_tex != nullptr) {
                if (auto result = utility::scan_ptr((uintptr_t)resource + sizeof(void*), 0x20, (uintptr_t)known_tex)) {
                    FSlateResource::resource_offset = (uint32_t)(*result - (uintptr_t)resource);
                    return true;
                }
            }

            // Some games never expose a stable known texture at startup.
            if (is_probable_rhi_object(*(uintptr_t*)((uintptr_t)resource + sizeof(void*)))) {
                FSlateResource::resource_offset = sizeof(void*);
                return true;
            }

            return false;
        };

        SPDLOG_INFO("Searching for FViewportInfo::GetRenderTargetProvider offset... known_tex={:x}", (uintptr_t)known_tex);

        // SHf's viewport structures can extend farther than older games.
        for (auto i = 0; i < 0x1000; i += sizeof(void*)) {
            const auto ptr = *(uintptr_t*)((uintptr_t)this + i);

            if (ptr == 0 || IsBadReadPtr((void*)ptr, sizeof(void*))) {
                continue;
            }

            const auto vtable = *(uintptr_t*)ptr;

            if (vtable == 0 || IsBadReadPtr((void*)vtable, sizeof(void*))) {
                continue;
            }

            // Some games place helper methods/dtors in early slots.
            // Probe multiple entries to find GetViewportRenderTargetTexture-like behavior.
            constexpr uint32_t max_vfunc_probe = 24;
            for (uint32_t vi = 0; vi < max_vfunc_probe; ++vi) {
                const auto vfunc = *(uintptr_t*)(vtable + (vi * sizeof(void*)));

                if (try_resolve_from_vfunc(ptr, vfunc)) {
                    out_vfunc_index = vi;
                    SPDLOG_INFO("  Found FViewportInfo::GetRenderTargetProvider offset: 0x{:x} (vfunc index {})", i, vi);
                    SPDLOG_INFO("  Found FSlateResource::Resource offset: 0x{:x}", FSlateResource::resource_offset);
                    return i;
                }
            }
        }
        
        SPDLOG_INFO("Failed to find FViewportInfo::GetRenderTargetProvider offset!");

        return 0x0; // PLACEHOLDER
    };

    if (g_rt_provider_offset == 0) {
        const auto now_ms = GetTickCount64();

        // Prevent expensive brute-force scans from running every frame.
        if (g_last_provider_resolve_attempt_ms == 0 || now_ms - g_last_provider_resolve_attempt_ms >= 1000) {
            g_last_provider_resolve_attempt_ms = now_ms;
            g_rt_provider_offset = resolve_offset(known_tex, g_rt_provider_vfunc_index);
        }

        if (g_rt_provider_offset == 0) {
            return nullptr;
        }
    }

    return *(IViewportRenderTargetProvider**)((uintptr_t)this + g_rt_provider_offset);
}

FSlateResource* FViewportInfo::get_viewport_rt_texture(IViewportRenderTargetProvider* provider) {
    if (provider == nullptr) {
        return nullptr;
    }

    const auto provider_ptr = (uintptr_t)provider;

    if (IsBadReadPtr((void*)provider_ptr, sizeof(void*))) {
        return nullptr;
    }

    const auto vtable = *(uintptr_t*)provider_ptr;

    if (vtable == 0 || IsBadReadPtr((void*)vtable, sizeof(void*))) {
        return nullptr;
    }

    const auto fn_ptr = *(uintptr_t*)(vtable + (g_rt_provider_vfunc_index * sizeof(void*)));

    if (fn_ptr == 0 || IsBadReadPtr((void*)fn_ptr, sizeof(void*))) {
        return nullptr;
    }

    using GetTextureFn = FSlateResource* (__fastcall*)(void*);
    const auto fn = (GetTextureFn)fn_ptr;

    __try {
        return fn((void*)provider_ptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        const auto now_ms = GetTickCount64();
        if (g_last_provider_call_exception_ms == 0 || (now_ms - g_last_provider_call_exception_ms) >= 1000) {
            SPDLOG_ERROR("Exception calling viewport RT provider vfunc index {}", g_rt_provider_vfunc_index);
            g_last_provider_call_exception_ms = now_ms;
        }

        // Force rediscovery on next call. Some titles expose a valid provider
        // pointer but a different vfunc index than what emulation selected.
        g_rt_provider_offset = 0;
        g_rt_provider_vfunc_index = 0;
        g_last_provider_resolve_attempt_ms = 0;
        return nullptr;
    }
}

FRHITexture2D* FViewportInfo::get_direct_render_target_texture() {
    auto resolve_direct_offset = [this]() -> uint32_t {
        // SHf (UE 5.4.x) has a stable texture-like pointer at +0x2E8 in FSceneViewport.
        // Keep neighboring offsets for nearby versions/build variants.
        constexpr std::array<uint32_t, 7> preferred_offsets{
            0x2E8, 0x2F0, 0x2D8, 0x2C8, 0x268, 0x258, 0x248
        };

        for (const auto offset : preferred_offsets) {
            const auto ptr = *(uintptr_t*)((uintptr_t)this + offset);
            if (is_probable_rhi_object(ptr)) {
                SPDLOG_INFO("Using direct FViewportInfo texture offset: 0x{:x}", offset);
                return offset;
            }
        }

        static std::once_flag s_direct_offset_fail_log_once{};
        std::call_once(s_direct_offset_fail_log_once, []() {
            SPDLOG_WARN("Failed to resolve direct FViewportInfo texture offset from preferred candidates.");
        });

        return 0;
    };

    if (g_direct_texture_offset == 0) {
        g_direct_texture_offset = resolve_direct_offset();
    }

    if (g_direct_texture_offset == 0) {
        return nullptr;
    }

    const auto ptr = *(uintptr_t*)((uintptr_t)this + g_direct_texture_offset);
    if (!is_probable_rhi_object(ptr)) {
        return nullptr;
    }

    return (FRHITexture2D*)ptr;
}

FRHITexture2D*& FSlateResource::get_mutable_resource() {
    return *(FRHITexture2D**)((uintptr_t)this + resource_offset);
}
}
