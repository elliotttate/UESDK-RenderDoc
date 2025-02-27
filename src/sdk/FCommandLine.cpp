#include <spdlog/spdlog.h>

#include <utility/Scan.hpp>
#include <utility/Emulation.hpp>
#include <utility/Module.hpp>
#include <utility/String.hpp>
#include <utility/ScopeGuard.hpp>

#include <bdshemu.h>

#include "EngineModule.hpp"
#include "FCommandLine.hpp"

namespace sdk {
wchar_t* FCommandLine::get() {
    update_set();

    static auto result = []() -> wchar_t* {
        SPDLOG_INFO("[FCommandLine] Searching for global command line...");

        if (s_set_fn == nullptr) {
            SPDLOG_ERROR("[FCommandLine] Set function is not available! Cannot retrieve command line.");
            return nullptr;
        }

        SPDLOG_INFO("[FCommandLine] Emulating Set function to retrieve command line...");

        auto emu = utility::ShemuContext{*utility::get_module_within(s_set_fn)};

        emu.ctx->Registers.RegRax = 0;
        emu.ctx->Registers.RegRip = (ND_UINT64)s_set_fn;
        emu.ctx->MemThreshold = 100;

        wchar_t* out = nullptr;
        bool fooled_cmp = false;
        bool command_line_already_initialized = false;

        while(true) {
            if (emu.ctx->InstructionsCount > 200) {
                break;
            }

            const auto ip = emu.ctx->Registers.RegRip;
            const auto bytes = (uint8_t*)ip;
            const auto decoded = utility::decode_one((uint8_t*)ip);

            if (!decoded) {
                SPDLOG_ERROR("[FCommandLine] Failed to decode instruction at {:x}", (uintptr_t)ip);
                break;
            }
                
            const auto is_call = std::string_view{decoded->Mnemonic}.starts_with("CALL");

            if ((decoded->MemoryAccess & ND_ACCESS_ANY_WRITE) || is_call) {
                // Skip writes to memory and calls
                SPDLOG_INFO("[FCommandLine] Skipping write to memory instruction at {:x} ({:x} bytes, landing at {:x})", (uintptr_t)ip, decoded->Length, (uintptr_t)ip + decoded->Length);
                emu.ctx->Registers.RegRip += decoded->Length;
                emu.ctx->Instruction = *decoded; // pseudo-emulate the instruction
                ++emu.ctx->InstructionsCount;
                continue;
            }

            utility::ScopeGuard emu_guard([&]() {
                if (emu.emulate() != SHEMU_SUCCESS) {
                    SPDLOG_INFO("Emulation failed at {:x} ({:x} bytes, landing at {:x})", ip, decoded->Length, ip + decoded->Length);
                    // instead of just adding it onto the RegRip, we need to use the ip we had previously from the decode
                    // because the emulator can move the instruction pointer after emulate() is called
                    emu.ctx->Registers.RegRip = ip + decoded->Length;
                }
            });

            // Wait until we hit a cmp instruction
            // then we modify the register in a way that skips over the !bInitialized check
            // if bInitialized is already true, we don't need to do this.
            if (std::string_view{decoded->Mnemonic}.starts_with("CMP") && !fooled_cmp) {
                const auto memory_address = utility::resolve_displacement(ip);

                if (memory_address && decoded->Operands[1].Type == ND_OPERAND_TYPE::ND_OP_REG) {
                    bool* reg = (bool*)&((uint64_t*)&emu.ctx->Registers.RegRax)[decoded->Operands[1].Info.Register.Reg];
                    bool* memory = (bool*)*memory_address;

                    command_line_already_initialized = *memory;
                    s_is_initialized = memory;

                    SPDLOG_INFO("[FCommandLine] Found bInitialized at {:x}->{:x}", (uintptr_t)memory, *memory);

                    // If bInitialized is false, we invert the register to fool the cmp instruction
                    if (*memory == false) {
                        *reg = !*reg;
                        SPDLOG_INFO("[FCommandLine] Fooling CMP instruction at {:x} (register: {}, memory: {:x}->{})", (uintptr_t)ip, *reg, (uintptr_t)memory, *memory);
                    }

                    fooled_cmp = true;
                    SPDLOG_INFO("[FCommandLine] Found cmp [mem], reg instruction at {:x}", (uintptr_t)ip);
                }

                continue;
            }

            // Now look for the first instruction that references global memory (usually a LEA instruction)
            if (fooled_cmp && decoded->IsRipRelative && !decoded->BranchInfo.IsBranch) {
                const auto memory_address = utility::resolve_displacement(ip);

                if (memory_address) {
                    SPDLOG_INFO("[FCommandLine] Found global command line at {:x}->{:x}", ip, (uintptr_t)*memory_address);
                    out = (wchar_t*)*memory_address;
                    break;
                }
            }
        }

        if (out == nullptr) {
            SPDLOG_ERROR("[FCommandLine] Failed to retrieve command line!");
            return nullptr;
        }

        SPDLOG_INFO("[FCommandLine] Retrieved command line: {:x}", (uintptr_t)out);

        if (command_line_already_initialized) {
            SPDLOG_INFO("[FCommandLine] Current command line: {}", utility::narrow(out));
        } else {
            SPDLOG_INFO("[FCommandLine] Command line is not initialized, cannot print.");
        }

        return out;
    }();

    return result;
}

bool FCommandLine::set(const wchar_t* cmd) {
    update_set();

    if (s_set_fn != nullptr) {
        return s_set_fn(cmd);
    }

    return false;
}

void FCommandLine::update_set() {
    if (s_set_fn != nullptr) {
        return;
    }

    static auto result = []() -> SetFn {
        SPDLOG_INFO("[FCommandLine] Searching for Set function...");

        const auto core = sdk::get_ue_module(L"Core");

        if (core == nullptr) {
            return nullptr;
        }
        
        const auto str = utility::scan_string(core, L"ComdLineHasInvalidChar", true);

        if (!str) {
            SPDLOG_ERROR("[FCommandLine] Failed to find ComdLineHasInvalidChar string!");
            return nullptr;
        }

        SPDLOG_INFO("[FCommandLine] ComdLineHasInvalidChar string: {:x}", (uintptr_t)*str);

        const auto ref = utility::scan_displacement_reference(core, *str);

        if (!ref) {
            SPDLOG_ERROR("[FCommandLine] Failed to find ComdLineHasInvalidChar reference!");
            return nullptr;
        }

        SPDLOG_INFO("[FCommandLine] ComdLineHasInvalidChar reference: {:x}", (uintptr_t)*ref);

        const auto fn = utility::find_function_start_with_call(*ref);

        if (!fn) {
            SPDLOG_ERROR("[FCommandLine] Failed to find Set function!");
            return nullptr;
        }

        SPDLOG_INFO("[FCommandLine] Found Set function at {:x}", (uintptr_t)*fn);
        s_set_fn = (SetFn)*fn;
        return (SetFn)*fn;
    }();
}
}