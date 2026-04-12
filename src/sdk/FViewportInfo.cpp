#include <windows.h>

#include <chrono>

#include <spdlog/spdlog.h>

#include <bdshemu.h>
#include <bddisasm.h>

#include <utility/Emulation.hpp>
#include <utility/Module.hpp>
#include <utility/Scan.hpp>

#include "FViewportInfo.hpp"

namespace sdk {
IViewportRenderTargetProvider* FViewportInfo::get_rt_provider(FRHITexture2D* known_tex) {
    if (known_tex == nullptr) {
        static bool logged_null_known_texture = false;

        if (!logged_null_known_texture) {
            logged_null_known_texture = true;
            SPDLOG_WARN("Cannot resolve FViewportInfo::GetRenderTargetProvider offset yet because known_tex is null; waiting for a Slate or render-target texture candidate");
        }

        return nullptr;
    }

    auto resolve_offset = [this](FRHITexture2D* known_tex) -> uint32_t {
        // cannot bruteforce!
        if (known_tex == nullptr) {
            return 0;
        }

        SPDLOG_INFO("Searching for FViewportInfo::GetRenderTargetProvider offset...");

        for (auto i = 0; i < 0x500; i += sizeof(void*)) {
            SPDLOG_INFO(" Examining offset 0x{:x}", i);

            const auto ptr = *(uintptr_t*)((uintptr_t)this + i);

            if (ptr == 0 || IsBadReadPtr((void*)ptr, sizeof(void*))) {
                SPDLOG_INFO("  Invalid pointer at offset 0x{:x}", i);
                continue;
            }

            const auto vtable = *(uintptr_t*)ptr;

            if (vtable == 0 || IsBadReadPtr((void*)vtable, sizeof(void*))) {
                SPDLOG_INFO("  Invalid vtable at offset 0x{:x}", i);
                continue;
            }

            const auto first_func = *(uintptr_t*)vtable;

            if (first_func == 0 || IsBadReadPtr((void*)first_func, sizeof(void*))) {
                SPDLOG_INFO("  Invalid first function at offset 0x{:x}", i);
                continue;
            }
            
            const auto module = utility::get_module_within(first_func);

            if (!module) {
                SPDLOG_INFO("  Invalid module at offset 0x{:x}", i);
                continue;
            }

            const auto rel = first_func - (uintptr_t)*module;
            SPDLOG_INFO("  About to emulate 0x{:x} (0x{:x})", rel, first_func);
            
            utility::ShemuContext emu{*module};

            emu.ctx->MemThreshold = 100;
            emu.ctx->Registers.RegRcx = ptr;
            emu.ctx->Registers.RegRip = first_func;

            while (emu.ctx->InstructionsCount <= 100) {
                const auto ip = (uintptr_t)emu.ctx->Registers.RegRip;
                const auto ix = utility::decode_one((uint8_t*)ip);

                if (!ix) {
                    break;
                }

                const auto mnemonic = std::string_view{ix->Mnemonic};

                // Do not let the emulator write into arbitrary engine memory while probing this virtual.
                if ((ix->MemoryAccess & ND_ACCESS_ANY_WRITE) != 0) {
                    SPDLOG_INFO("  Skipping memory-write instruction at 0x{:x}", ip);
                    emu.ctx->Registers.RegRip += ix->Length;
                    emu.ctx->Instruction = *ix;
                    ++emu.ctx->InstructionsCount;
                    continue;
                }

                // Skip calls and pretend they returned success.
                if (mnemonic.starts_with("CALL")) {
                    SPDLOG_INFO("  Found call at 0x{:x}, skipping it", ip);
                    emu.ctx->Registers.RegRip += ix->Length;
                    emu.ctx->Registers.RegRax = 1;
                    emu.ctx->Instruction = *ix;
                    ++emu.ctx->InstructionsCount;
                    continue;
                }

                if (emu.emulate() != SHEMU_SUCCESS) {
                    break;
                }
            }

            SPDLOG_INFO("  Emu status: {}", emu.status);

            const auto rax = emu.ctx->Registers.RegRax;

            if (rax != 0 && !IsBadReadPtr((void*)rax, sizeof(void*) + 0x20)) {
                const auto resource = (sdk::FSlateResource*)rax;

                if (auto result = utility::scan_ptr((uintptr_t)resource + sizeof(void*), 0x20, (uintptr_t)known_tex)) {
                    FSlateResource::resource_offset = *result - (uintptr_t)resource;
                    SPDLOG_INFO("  Found FViewportInfo::GetRenderTargetProvider offset: 0x{:x}", i);
                    SPDLOG_INFO("  Found FSlateResource::Resource offset: 0x{:x}", FSlateResource::resource_offset);
                    return i;
                }
            } else {
                SPDLOG_INFO("  Invalid return value at offset 0x{:x} ({:x})", i, rax);
            }
        }
        
        SPDLOG_INFO("Failed to find FViewportInfo::GetRenderTargetProvider offset!");

        return 0x0; // PLACEHOLDER
    };

    static uint32_t offset = 0;
    static FRHITexture2D* last_failed_known_tex = nullptr;
    static std::chrono::steady_clock::time_point last_failed_known_tex_at{};

    // Keep trying to resolve it until we get a valid offset.
    if (offset == 0) {
        const auto now = std::chrono::steady_clock::now();

        if (known_tex == last_failed_known_tex &&
            last_failed_known_tex_at.time_since_epoch().count() != 0 &&
            now - last_failed_known_tex_at < std::chrono::seconds(2))
        {
            return nullptr;
        }

        offset = resolve_offset(known_tex);

        if (offset == 0) {
            last_failed_known_tex = known_tex;
            last_failed_known_tex_at = std::chrono::steady_clock::now();
            SPDLOG_ERROR("Failed to resolve FViewportInfo::GetRenderTargetProvider offset!");
            return nullptr;
        }

        last_failed_known_tex = nullptr;
        last_failed_known_tex_at = {};
    }

    return *(IViewportRenderTargetProvider**)((uintptr_t)this + offset);
}

FRHITexture2D*& FSlateResource::get_mutable_resource() {
    return *(FRHITexture2D**)((uintptr_t)this + resource_offset);
}

}
