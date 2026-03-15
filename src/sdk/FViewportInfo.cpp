#include <windows.h>
#include <optional>

#include <algorithm>
#include <array>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <spdlog/spdlog.h>

#include <bdshemu.h>

#include <utility/Emulation.hpp>
#include <utility/Module.hpp>
#include <utility/Scan.hpp>

#include "FViewportInfo.hpp"
#include "DynamicRHI.hpp"
#include "Utility.hpp"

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

bool is_tq2_executable() {
    static const bool cached = []() {
        const auto path = utility::get_module_path(utility::get_executable());
        if (!path) {
            return false;
        }

        std::string lower = *path;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
            return (char)std::tolower(c);
        });

        return lower.find("tq2-win64-shipping.exe") != std::string::npos;
    }();

    return cached;
}

bool is_ue57_executable() {
    static const bool cached = []() {
        if (const auto version = sdk::search_for_version(utility::get_executable());
            version && version->find(L"5.7") != std::wstring::npos)
        {
            return true;
        }

        const auto file_version = sdk::get_file_version_info();
        const auto major = HIWORD(file_version.dwFileVersionMS);
        const auto minor = LOWORD(file_version.dwFileVersionMS);

        return major == 5 && minor == 7;
    }();

    return cached;
}

constexpr std::array<uint32_t, 16> k_shf_direct_texture_offsets{
    0xA0, 0xA8, 0x98, 0xB0, 0x50,
    0x2F0, 0x2E8, 0x2E0, 0x2D8, 0x2D0, 0x2C8, 0x2C0, 0x300, 0x308, 0x268, 0x258
};

bool is_shf_preferred_direct_texture_offset(uint32_t offset) {
    return std::find(k_shf_direct_texture_offsets.begin(), k_shf_direct_texture_offsets.end(), offset) !=
        k_shf_direct_texture_offsets.end();
}

bool has_valid_rhi_header(uintptr_t ptr) {
    __try {
        const auto ref_count = *(int32_t*)(ptr + 0x8);
        const auto rhi_type = *(uint8_t*)(ptr + 0xC);

        if (ref_count < 0 || ref_count > 0x3FFFFFFF) {
            return false;
        }

        // UE5 texture-like FRHIResource types observed in SHf:
        // 0x14 = FRHITexture, 0x19 = FRHITextureReference.
        // Keep a small contiguous range for nearby engine variants.
        return rhi_type >= 0x14 && rhi_type <= 0x1B;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::optional<uintptr_t> get_dynamic_rhi_module_base() {
    static std::optional<uintptr_t> cached{};
    if (cached) {
        return cached;
    }

    auto* rhi = sdk::FDynamicRHI::get();
    if (rhi == nullptr) {
        return {};
    }

    void* vtable = nullptr;
    __try {
        vtable = *(void**)rhi;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        vtable = nullptr;
    }

    if (vtable == nullptr) {
        return {};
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

    // Monolithic UE builds may place FRHI* implementations in the game module.
    // Accept executable-backed objects only when the FRHI header/tag looks valid.
    if (reinterpret_cast<uintptr_t>(*module_within) == reinterpret_cast<uintptr_t>(utility::get_executable())) {
        return has_valid_rhi_header(ptr);
    }

    const auto module_path = utility::get_module_path(*module_within);
    if (!module_path) {
        return false;
    }

    auto module_path_lower = *module_path;
    std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);

    // D3D/DXGI-backed pointers can appear in viewport-adjacent fields and are
    // not necessarily FRHITexture objects. Require a plausible FRHI header too.
    return is_likely_d3d_or_dxgi_module(module_path_lower) && has_valid_rhi_header(ptr);
}

bool shemu_emulate_once_safe(utility::ShemuContext* emu) {
    __try {
        return emu->emulate() == SHEMU_SUCCESS;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_executable_pointer_in_module(uintptr_t rip, HMODULE module, size_t module_size) {
    if (rip == 0 || rip == std::numeric_limits<uintptr_t>::max()) {
        return false;
    }

    if (module == nullptr || module_size == 0) {
        return false;
    }

    const auto module_begin = reinterpret_cast<uintptr_t>(module);
    const auto module_end = module_begin + module_size;

    if (rip < module_begin || rip >= module_end) {
        return false;
    }

    if (IsBadReadPtr((void*)rip, 16)) {
        return false;
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery((void*)rip, &mbi, sizeof(mbi)) == 0) {
        return false;
    }

    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
        return false;
    }

    const auto protection = mbi.Protect & 0xFF;
    return protection == PAGE_EXECUTE ||
        protection == PAGE_EXECUTE_READ ||
        protection == PAGE_EXECUTE_READWRITE ||
        protection == PAGE_EXECUTE_WRITECOPY;
}

bool decode_one_safe(uint8_t* ip, INSTRUX& out_ix, size_t max_size = 1000) {
    if (ip == nullptr || max_size == 0 || IsBadReadPtr(ip, 16)) {
        return false;
    }

    __try {
        const auto status = NdDecodeEx(&out_ix, ip, max_size, ND_CODE_64, ND_DATA_64);
        return ND_SUCCESS(status);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool try_read_u64(uintptr_t address, uintptr_t& out_value) {
    __try {
        out_value = *(uintptr_t*)address;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_value = 0;
        return false;
    }
}

bool is_viable_rhi_texture(uintptr_t ptr) {
    if (ptr == 0 || IsBadReadPtr((void*)ptr, sizeof(void*))) {
        return false;
    }

    const auto probable_rhi_object = is_probable_rhi_object(ptr);

    // SHf can hit heap-corruption paths when repeatedly probing native resources
    // on speculative pointers during startup. Keep the viability gate structural.
    return probable_rhi_object;
}

FRHITexture2D* try_resolve_texture_pointer(uintptr_t value) {
    if (value == 0) {
        return nullptr;
    }

    std::array<uintptr_t, 4> probes{};
    size_t probe_count = 0;

    const auto push_probe = [&](uintptr_t candidate) {
        if (candidate == 0) {
            return;
        }

        for (size_t i = 0; i < probe_count; ++i) {
            if (probes[i] == candidate) {
                return;
            }
        }

        if (probe_count < probes.size()) {
            probes[probe_count++] = candidate;
        }
    };

    push_probe(value);
    push_probe(value & ~uintptr_t{0x1});
    push_probe(value & ~uintptr_t{0xF});
    if ((value & uintptr_t{0x1}) != 0 && value > uintptr_t{0x1}) {
        push_probe(value - uintptr_t{0x1});
    }

    for (size_t i = 0; i < probe_count; ++i) {
        const auto probe = probes[i];

        if (is_viable_rhi_texture(probe)) {
            return (FRHITexture2D*)probe;
        }

        if (is_shf_executable() && is_probable_rhi_object(probe)) {
            return (FRHITexture2D*)probe;
        }

        if (probe <= (std::numeric_limits<uintptr_t>::max)() - 0x60) {
            uintptr_t referenced_texture = 0;
            if (try_read_u64(probe + 0x60, referenced_texture) && is_viable_rhi_texture(referenced_texture)) {
                return (FRHITexture2D*)referenced_texture;
            }

            if (try_read_u64(probe + 0x60, referenced_texture) &&
                is_shf_executable() &&
                is_probable_rhi_object(referenced_texture)) {
                return (FRHITexture2D*)referenced_texture;
            }
        }
    }

    return nullptr;
}

FRHITexture2D* resolve_direct_texture_candidate(uintptr_t raw_ptr) {
    if (raw_ptr == 0) {
        return nullptr;
    }

    std::array<uintptr_t, 16> candidates{};
    size_t candidate_count = 0;

    const auto push_candidate = [&](uintptr_t value) {
        if (value == 0) {
            return;
        }

        for (size_t i = 0; i < candidate_count; ++i) {
            if (candidates[i] == value) {
                return;
            }
        }

        if (candidate_count < candidates.size()) {
            candidates[candidate_count++] = value;
        }
    };

    const auto aligned_ptr = raw_ptr & ~uintptr_t{0xF};

    push_candidate(raw_ptr);
    push_candidate(aligned_ptr);
    push_candidate(raw_ptr & ~uintptr_t{0x1});

    if ((raw_ptr & uintptr_t{0x1}) != 0) {
        push_candidate(raw_ptr - uintptr_t{0x1});
    }

    uintptr_t first_level = 0;
    if (try_read_u64(raw_ptr, first_level)) {
        push_candidate(first_level);
    }

    if (aligned_ptr != raw_ptr && try_read_u64(aligned_ptr, first_level)) {
        push_candidate(first_level);
    }

    if (raw_ptr <= (std::numeric_limits<uintptr_t>::max)() - sizeof(uintptr_t) &&
        try_read_u64(raw_ptr + sizeof(uintptr_t), first_level)) {
        push_candidate(first_level);
    }

    for (size_t i = 0; i < candidate_count; ++i) {
        const auto candidate = candidates[i];

        if (const auto resolved = try_resolve_texture_pointer(candidate); resolved != nullptr) {
            return resolved;
        }

        // Some viewport fields point to wrappers (for example FSlateRenderTargetRHI)
        // that contain the FRHI texture pointer in an inner member.
        const auto nested_scan_limit = is_shf_executable() ? 0x180u : 0x80u;
        if (candidate <= (std::numeric_limits<uintptr_t>::max)() - nested_scan_limit) {
            for (uint32_t offset = sizeof(uintptr_t); offset < nested_scan_limit; offset += sizeof(uintptr_t)) {
                uintptr_t nested_value = 0;
                if (!try_read_u64(candidate + offset, nested_value)) {
                    continue;
                }

                if (const auto nested = try_resolve_texture_pointer(nested_value); nested != nullptr) {
                    return nested;
                }

                // Some wrappers chain one more pointer indirection before
                // exposing an FRHITexture.
                uintptr_t nested_indirect = 0;
                if (try_read_u64(nested_value, nested_indirect)) {
                    if (const auto nested = try_resolve_texture_pointer(nested_indirect); nested != nullptr) {
                        return nested;
                    }
                }
            }
        }
    }

    return nullptr;
}

}

namespace sdk {
static uint32_t g_rt_provider_vfunc_index = 0;
static uint32_t g_rt_provider_offset = 0;
static uint32_t g_direct_texture_offset = 0;
static bool g_direct_texture_offset_from_scan = false;
static uint64_t g_last_provider_resolve_attempt_ms = 0;
static uint64_t g_last_provider_call_exception_ms = 0;
static uint32_t g_provider_resolve_failures = 0;

IViewportRenderTargetProvider* FViewportInfo::get_rt_provider(FRHITexture2D* known_tex) {
    // If the caller does not have a known UI/render texture yet, fall back to
    // the direct viewport texture anchor. This keeps provider discovery working
    // during startup without forcing every caller to seed known_tex first.
    if (known_tex == nullptr) {
        auto* direct_texture = get_direct_render_target_texture();

        // Avoid native-resource probing during startup; that path can be very
        // expensive on SHf and is not required to validate a likely FRHI texture.
        const bool allow_shf_direct_seed = !is_shf_executable() ||
            (g_direct_texture_offset != 0 && !g_direct_texture_offset_from_scan &&
                is_shf_preferred_direct_texture_offset(g_direct_texture_offset));

        const bool direct_texture_viable = direct_texture != nullptr && (
            is_viable_rhi_texture((uintptr_t)direct_texture) ||
            (is_shf_executable() && is_probable_rhi_object((uintptr_t)direct_texture)));

        if (allow_shf_direct_seed && direct_texture_viable) {
            known_tex = direct_texture;
            static std::once_flag s_seed_log_once{};
            std::call_once(s_seed_log_once, []() {
                SPDLOG_INFO("FViewportInfo::get_rt_provider seeding known_tex from direct viewport texture.");
            });
        }
    }

    // Provider probing without a known texture is unstable on SHf and can pick a
    // wrong FSlateResource field offset. Require a texture anchor there.
    const bool allow_anchorless_probe = !is_shf_executable();
    if (known_tex == nullptr && !allow_anchorless_probe) {
        return nullptr;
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

            const auto module_size = utility::get_module_size(*module).value_or(0);
            if (module_size == 0) {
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

                const auto rip = (uintptr_t)emu.ctx->Registers.RegRip;
                if (!is_executable_pointer_in_module(rip, *module, module_size)) {
                    return false;
                }

                // Skip nested calls that shemu cannot emulate and force success paths.
                INSTRUX ix{};
                if (!decode_one_safe((uint8_t*)rip, ix)) {
                    break;
                }

                if (std::string_view{ix.Mnemonic}.starts_with("CALL")) {
                    if (rip > std::numeric_limits<uintptr_t>::max() - ix.Length) {
                        return false;
                    }

                    const auto next_rip = rip + ix.Length;
                    if (!is_executable_pointer_in_module(next_rip, *module, module_size)) {
                        return false;
                    }

                    emu.ctx->Registers.RegRip = next_rip;
                    emu.ctx->Registers.RegRax = 1;
                    continue;
                }
            }

            const auto rax = emu.ctx->Registers.RegRax;

            if (rax == 0 || IsBadReadPtr((void*)rax, sizeof(void*) + 0x20)) {
                return false;
            }

            const auto resource = (sdk::FSlateResource*)rax;

            constexpr uint32_t resource_scan_bytes = 0x100;
            FRHITexture2D* first_resolved_texture = nullptr;
            uint32_t first_resolved_offset = 0;

            for (uint32_t field_offset = sizeof(void*); field_offset < resource_scan_bytes; field_offset += sizeof(void*)) {
                uintptr_t field_value = 0;
                if (!try_read_u64((uintptr_t)resource + field_offset, field_value)) {
                    continue;
                }

                auto* resolved_texture = resolve_direct_texture_candidate(field_value);
                if (resolved_texture == nullptr) {
                    continue;
                }

                if (first_resolved_texture == nullptr) {
                    first_resolved_texture = resolved_texture;
                    first_resolved_offset = field_offset;
                }

                if (known_tex != nullptr && resolved_texture == known_tex) {
                    FSlateResource::resource_offset = field_offset;
                    return true;
                }
            }

            // Some games do not expose a stable known texture for matching. When
            // we can still resolve any plausible texture field, use that offset.
            if (!is_shf_executable() && first_resolved_texture != nullptr) {
                if (known_tex != nullptr && first_resolved_texture != known_tex) {
                    SPDLOG_INFO(
                        "  Falling back to first resolved FSlateResource texture field at 0x{:x} (known_tex mismatch).",
                        first_resolved_offset
                    );
                }

                FSlateResource::resource_offset = first_resolved_offset;
                return true;
            }

            return false;
        };

        SPDLOG_INFO("Searching for FViewportInfo::GetRenderTargetProvider offset... known_tex={:x}", (uintptr_t)known_tex);

        const auto max_object_scan = is_shf_executable() ? 0x400 : 0x800;
        for (auto i = 0; i < max_object_scan; i += sizeof(void*)) {
            const auto ptr = *(uintptr_t*)((uintptr_t)this + i);

            if (ptr == 0 || IsBadReadPtr((void*)ptr, sizeof(void*))) {
                continue;
            }

            uintptr_t vtable{};
            if (!try_read_u64(ptr, vtable)) {
                SPDLOG_INFO("  Failed to read vtable at offset 0x{:x}", i);
                continue;
            }

            if (vtable == 0 || IsBadReadPtr((void*)vtable, sizeof(void*))) {
                continue;
            }

            // Some games place helper methods/dtors in early slots.
            // Probe multiple entries to find GetViewportRenderTargetTexture-like behavior.
            const auto max_vfunc_probe = is_shf_executable() ? 32u : 24u;
            for (uint32_t vi = 0; vi < max_vfunc_probe; ++vi) {
                const auto vfunc = *(uintptr_t*)(vtable + (vi * sizeof(void*)));

                if (try_resolve_from_vfunc(ptr, vfunc)) {
                    out_vfunc_index = vi;
                    SPDLOG_INFO("  Found FViewportInfo::GetRenderTargetProvider offset: 0x{:x} (vfunc index {})", i, vi);
                    SPDLOG_INFO("  Found FSlateResource::Resource offset: 0x{:x}", FSlateResource::resource_offset);
                    return (uint32_t)i;
                }
            }
        }
        
        SPDLOG_INFO("Failed to find FViewportInfo::GetRenderTargetProvider offset!");
        return 0;
    };

    if (g_rt_provider_offset == 0) {
        const auto now_ms = GetTickCount64();
        const auto retry_interval_ms = uint64_t{1000} << (std::min)(g_provider_resolve_failures, 6u);
        bool attempted_resolve = false;

        // Prevent expensive brute-force scans from running every frame.
        if (g_last_provider_resolve_attempt_ms == 0 || now_ms - g_last_provider_resolve_attempt_ms >= retry_interval_ms) {
            g_last_provider_resolve_attempt_ms = now_ms;
            attempted_resolve = true;
            g_rt_provider_offset = resolve_offset(known_tex, g_rt_provider_vfunc_index);
        }

        if (g_rt_provider_offset == 0) {
            if (attempted_resolve) {
                ++g_provider_resolve_failures;
            }
            return nullptr;
        }

        g_provider_resolve_failures = 0;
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
        const bool is_shf = is_shf_executable();
        const bool is_tq2 = is_tq2_executable();
        const bool is_ue57 = is_ue57_executable();

        static constexpr std::array<uint32_t, 12> generic_offsets_default{
            0x2D8, 0x2E0, 0x2E8, 0x2F0, 0x2F8, 0x300, 0x308, 0x2D0, 0x2C8, 0x2C0, 0x268, 0x258
        };
        static constexpr std::array<uint32_t, 12> generic_offsets_tq2{
            0x2E0, 0x2D8, 0x2E8, 0x2F0, 0x2F8, 0x300, 0x308, 0x2D0, 0x2C8, 0x2C0, 0x268, 0x258
        };
        static constexpr std::array<uint32_t, 7> ue57_offsets_default{
            0x2D8, 0x2E0, 0x2E8, 0x2F0, 0x2F8, 0x300, 0x308
        };
        static constexpr std::array<uint32_t, 7> ue57_offsets_tq2{
            0x2E0, 0x2D8, 0x2E8, 0x2F0, 0x2F8, 0x300, 0x308
        };
        const auto& generic_offsets = is_tq2 ? generic_offsets_tq2 : generic_offsets_default;
        const auto& ue57_offsets = is_tq2 ? ue57_offsets_tq2 : ue57_offsets_default;
        std::unordered_set<uintptr_t> seen_candidates{};

        const auto try_offset = [&](uint32_t offset) -> bool {
            uintptr_t raw_ptr = 0;
            if (!try_read_u64((uintptr_t)this + offset, raw_ptr)) {
                return false;
            }

            if (is_shf) {
                uintptr_t raw_ptr_second = 0;
                if (!try_read_u64((uintptr_t)this + offset, raw_ptr_second) || raw_ptr_second != raw_ptr) {
                    return false;
                }
            }

            if (const auto candidate = resolve_direct_texture_candidate(raw_ptr); candidate != nullptr) {
                const auto candidate_ptr = (uintptr_t)candidate;
                const bool has_native_resource = is_viable_rhi_texture(candidate_ptr);
                const bool shf_provisional_candidate = is_shf && is_probable_rhi_object(candidate_ptr);

                if (seen_candidates.insert(candidate_ptr).second && (has_native_resource || shf_provisional_candidate)) {
                    if (shf_provisional_candidate && !has_native_resource) {
                        SPDLOG_INFO(
                            "Using provisional direct FViewportInfo texture offset: 0x{:x} (no native resource yet)",
                            offset
                        );
                    } else {
                        SPDLOG_INFO("Using direct FViewportInfo texture offset: 0x{:x}", offset);
                    }
                    return true;
                }
            }

            return false;
        };

        const auto is_preferred_offset = [&](uint32_t candidate_offset) -> bool {
            if (is_shf) {
                return is_shf_preferred_direct_texture_offset(candidate_offset);
            }

            return std::find(generic_offsets.begin(), generic_offsets.end(), candidate_offset) != generic_offsets.end();
        };

        if (is_shf) {
            for (const auto offset : k_shf_direct_texture_offsets) {
                if (try_offset(offset)) {
                    g_direct_texture_offset_from_scan = false;
                    return offset;
                }
            }
            static std::once_flag s_shf_direct_fallback_log_once{};
            std::call_once(s_shf_direct_fallback_log_once, []() {
                SPDLOG_WARN("Failed to resolve direct FViewportInfo texture offset for SHf; direct fallback disabled.");
            });
            g_direct_texture_offset_from_scan = false;
            return 0;
        }

        if (is_ue57) {
            for (const auto offset : ue57_offsets) {
                if (try_offset(offset)) {
                    g_direct_texture_offset_from_scan = false;
                    return offset;
                }
            }

            static std::once_flag s_ue57_scan_skip_log_once{};
            std::call_once(s_ue57_scan_skip_log_once, []() {
                SPDLOG_WARN("UE5.7: refusing broad FViewportInfo direct-texture scan; waiting for preferred offsets only.");
            });

            g_direct_texture_offset_from_scan = false;
            return 0;
        }

        for (const auto offset : generic_offsets) {
            if (try_offset(offset)) {
                g_direct_texture_offset_from_scan = false;
                return offset;
            }
        }

        // Keep fallback scan bounded. Very wide scans can hit unrelated pointers
        // and cause unstable offset choices.
        const auto scan_begin = 0x200u;
        const auto scan_end = 0x380u;
        for (uint32_t offset = scan_begin; offset < scan_end; offset += sizeof(void*)) {
            if (is_preferred_offset(offset)) {
                continue;
            }

            if (try_offset(offset)) {
                SPDLOG_INFO("Using scanned FViewportInfo texture offset: 0x{:x}", offset);
                g_direct_texture_offset_from_scan = true;
                return offset;
            }
        }

        static std::once_flag s_direct_offset_fail_log_once{};
        std::call_once(s_direct_offset_fail_log_once, []() {
            SPDLOG_WARN("Failed to resolve direct FViewportInfo texture offset from preferred candidates.");
        });

        g_direct_texture_offset_from_scan = false;
        return 0;
    };

    if (g_direct_texture_offset == 0) {
        g_direct_texture_offset = resolve_direct_offset();
    }

    if (g_direct_texture_offset == 0) {
        return nullptr;
    }

    uintptr_t raw_ptr = 0;
    if (!try_read_u64((uintptr_t)this + g_direct_texture_offset, raw_ptr)) {
        if (!is_shf_executable()) {
            g_direct_texture_offset = 0;
            g_direct_texture_offset_from_scan = false;
        }
        return nullptr;
    }

    auto* texture = resolve_direct_texture_candidate(raw_ptr);

    if (texture == nullptr) {
        if (!is_shf_executable()) {
            g_direct_texture_offset = 0;
            g_direct_texture_offset_from_scan = false;
        }
        return nullptr;
    }

    if (!is_viable_rhi_texture((uintptr_t)texture)) {
        if (is_shf_executable() && is_probable_rhi_object((uintptr_t)texture)) {
            static uint64_t s_last_provisional_log_ms{};
            const auto now_ms = GetTickCount64();
            if (s_last_provisional_log_ms == 0 || (now_ms - s_last_provisional_log_ms) >= 1000) {
                SPDLOG_INFO(
                    "Using provisional direct viewport texture at offset 0x{:x}; waiting for native resource.",
                    g_direct_texture_offset);
                s_last_provisional_log_ms = now_ms;
            }
            return texture;
        }

        if (!is_shf_executable()) {
            g_direct_texture_offset = 0;
            g_direct_texture_offset_from_scan = false;
        }
        return nullptr;
    }

    return texture;
}

FRHITexture2D*& FSlateResource::get_mutable_resource() {
    return *(FRHITexture2D**)((uintptr_t)this + resource_offset);
}
}
