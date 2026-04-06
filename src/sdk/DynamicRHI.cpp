#include <string_view>
#include <spdlog/spdlog.h>

#include <utility/Scan.hpp>
#include <utility/Module.hpp>

#include "EngineModule.hpp"

#include "DynamicRHI.hpp"

namespace sdk {
namespace {
using RHICreateTexture2DRenderThreadFn = void (*)(
    FDynamicRHI*,
    FTexture2DRHIRef*,
    uintptr_t,
    uint32_t,
    uint32_t,
    uint8_t,
    uint32_t,
    uint32_t,
    ETextureCreateFlags,
    void*);

bool call_create_texture_2d(
    FDynamicRHI* dynamic_rhi,
    RHICreateTexture2DRenderThreadFn fn,
    FTexture2DRHIRef* out,
    uintptr_t command_list,
    uint32_t w,
    uint32_t h,
    uint8_t format,
    uint32_t mips,
    uint32_t samples,
    ETextureCreateFlags flags,
    void* create_info)
{
    __try {
        fn(dynamic_rhi, out, command_list, w, h, format, mips, samples, flags, create_info);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
}

FDynamicRHI* FDynamicRHI::get() {
    static FDynamicRHI** instance = []() -> FDynamicRHI** {
        SPDLOG_INFO("Searching for FDynamicRHI instance...");

        // Scans for a string reference inside InitNullRHI
        const auto module = sdk::get_ue_module(L"RHI");
        const auto str = utility::scan_string(module, L"NullDrvFailure");

        if (!str) {
            SPDLOG_ERROR("Failed to find FDynamicRHI instance (no string)");
            return nullptr;
        }

        const auto ref = utility::scan_displacement_reference(module, *str);

        if (!ref) {
            SPDLOG_ERROR("Failed to find FDynamicRHI instance (no string reference)");
            return nullptr;
        }

        const auto resolved = utility::resolve_instruction(*ref);

        if (!resolved) {
            SPDLOG_ERROR("Failed to find FDynamicRHI instance (cannot resolve instruction)");
            return nullptr;
        }

        auto ip = (uint8_t*)resolved->addr;

        for (auto i = 0; i < 100; ++i) {
            const auto ix = utility::decode_one(ip);

            if (!ix) {
                SPDLOG_ERROR("Failed to find FDynamicRHI instance (failed to decode instruction @ {:x})", (uintptr_t)ip);
                return nullptr;
            }

            if (std::string_view{ix->Mnemonic}.starts_with("MOV") && 
                ix->Operands[0].Type == ND_OP_MEM &&
                ix->Operands[1].Type == ND_OP_REG && 
                ix->Operands[1].Info.Register.Reg == NDR_RAX &&
                ix->Operands[1].Size == sizeof(void*)) 
            {
                const auto result = utility::resolve_displacement((uintptr_t)ip);
                if (result) {
                    SPDLOG_INFO("Found FDynamicRHI instance at {:x} (referenced at {:x})", *result, (uintptr_t)ip);
                    return (FDynamicRHI**)*result;
                }

                SPDLOG_ERROR("Failed to find FDynamicRHI instance @ {:x}", (uintptr_t)ip);
            }

            ip += ix->Length;
        }

        return nullptr;
    }();
    
    if (instance == nullptr) {
        return nullptr;
    }

    return *instance;
}

std::unique_ptr<FTexture2DRHIRef>
FDynamicRHI::create_texture_2d(
    uintptr_t command_list,
    uint32_t w,
    uint32_t h,
    uint8_t format,
    uint32_t mips,
    uint32_t samples,
    ETextureCreateFlags flags,
    FCreateInfo& create_info) 
{
    auto out = std::make_unique<FTexture2DRHIRef>();

    if (this == nullptr || command_list == 0) {
        SPDLOG_ERROR("FDynamicRHI::create_texture_2d called with invalid state");
        return nullptr;
    }

    constexpr size_t create_texture_2d_vtable_index = 178;

    auto* vtable = *reinterpret_cast<RHICreateTexture2DRenderThreadFn**>(this);

    if (vtable == nullptr || vtable[create_texture_2d_vtable_index] == nullptr) {
        SPDLOG_ERROR("FDynamicRHI::create_texture_2d could not resolve the RHICreateTexture2D vtable entry");
        return nullptr;
    }

    const auto fn = vtable[create_texture_2d_vtable_index];

    if (!utility::get_module_within((uintptr_t)fn).has_value()) {
        SPDLOG_ERROR("FDynamicRHI::create_texture_2d rejected invalid vtable entry {:x}", (uintptr_t)fn);
        return nullptr;
    }

    if (!call_create_texture_2d(this, fn, out.get(), command_list, w, h, format, mips, samples, flags, &create_info)) {
        SPDLOG_ERROR("FDynamicRHI::create_texture_2d threw while creating [{}x{}]", w, h);
        return nullptr;
    }

    if (out->texture == nullptr) {
        SPDLOG_ERROR("FDynamicRHI::create_texture_2d returned a null texture");
        return nullptr;
    }

    return out;
}
}
