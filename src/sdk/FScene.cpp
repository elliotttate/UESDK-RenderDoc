#include <utility/Scan.hpp>
#include <utility/Module.hpp>

#include <spdlog/spdlog.h>

#include "FScene.hpp"

namespace sdk {
bool FScene::update_offsets(FScene* scene) {
    if (s_attempted_update) {
        return true;
    }

    if (scene == nullptr) {
        return false;
    }

    s_attempted_update = true;

    SPDLOG_INFO("[FScene] Attempting to find offsets for FScene");

    if (IsBadReadPtr(scene, sizeof(void*))) {
        SPDLOG_ERROR("[FScene] Invalid scene pointer");
        return false;
    }

    s_vtable = *(uintptr_t*)scene;
    SPDLOG_INFO("[FScene] Vtable: 0x{:x}", *s_vtable);

    std::optional<uint32_t> last_potential{};
    std::optional<INSTRUX> last_potential_instr{};

    auto assign_frame_count = [&](std::optional<uint32_t> potential, std::optional<INSTRUX>& potential_instr) {
        if (potential.has_value() && potential_instr.has_value()) {
            s_start_frame_vtable_index = *potential - 1; // USUALLY.
            s_increment_frame_count_vtable_index = *potential;
            s_get_frame_count_vtable_index = *potential + 1; // USUALLY.
            s_frame_count_offset = (uint32_t)potential_instr->Operands[0].Info.Memory.Disp;

            SPDLOG_INFO("[FScene] Found start frame vtable index at {}", *s_start_frame_vtable_index);
            SPDLOG_INFO("[FScene] Found increment frame count vtable index at {}", *s_increment_frame_count_vtable_index);
            SPDLOG_INFO("[FScene] Found get frame count vtable index at {}", *s_get_frame_count_vtable_index);
            SPDLOG_INFO("[FScene] Found frame count offset at {:x}", *s_frame_count_offset);
        }
    };

    for (uint32_t i = 1; i < 200; ++i) try {
        if (s_increment_frame_count_vtable_index.has_value()) {
            break;
        }

        const auto potential_fn = (*(uintptr_t**)scene)[i];

        if (potential_fn == 0 || IsBadReadPtr((void*)potential_fn, sizeof(void*))) {
            SPDLOG_INFO("[FScene] Reached end of vtable at index {}", i);
            break;
        }

        if (!utility::get_module_within(potential_fn)) {
            SPDLOG_INFO("[FScene] Reached end of vtable at index {}", i);
            break;
        }

        uint32_t distance_from_ret{0};
        std::optional<uint32_t> potential{};
        std::optional<INSTRUX> potential_instr{};

        utility::exhaustive_decode((uint8_t*)potential_fn, 100, [&](utility::ExhaustionContext& ctx) -> utility::ExhaustionResult {
            ++distance_from_ret;

            if (std::string_view{ctx.instrux.Mnemonic}.starts_with("CALL")) {
                return utility::ExhaustionResult::STEP_OVER;
            }

            if (!std::string_view{ctx.instrux.Mnemonic}.starts_with("INC")) {
                return utility::ExhaustionResult::CONTINUE;
            }

            if (ctx.instrux.HasLock) {
                return utility::ExhaustionResult::CONTINUE; // We're not looking for atomic increments
            }

            auto& instr = ctx.instrux;

            SPDLOG_INFO("Found INC at {:x} ({}): Type={}, HasBase={}, Base={}, HasDisp={}, Disp={:x}",
                (uintptr_t)ctx.addr,
                i,
                (uint32_t)instr.Operands[0].Type,
                (bool)instr.Operands[0].Info.Memory.HasBase,
                (uint32_t)instr.Operands[0].Info.Memory.Base,
                (bool)instr.Operands[0].Info.Memory.HasDisp,
                (uint32_t)instr.Operands[0].Info.Memory.Disp
            );

            // Check if we have an inc dword ptr [rcx + ?]
            if (instr.Operands[0].Type != ND_OP_MEM || !instr.Operands[0].Info.Memory.HasBase || instr.Operands[0].Info.Memory.Base != NDR_RCX) {
                return utility::ExhaustionResult::CONTINUE;
            }

            if (!instr.Operands[0].Info.Memory.HasDisp) {
                return utility::ExhaustionResult::CONTINUE;
            }

            if (!potential) {
                SPDLOG_INFO("[FScene] Found a potential increment frame count instruction at 0x{:x}, index {}", ctx.addr, i);
                potential = i;
                potential_instr = instr;

                last_potential = potential;
                last_potential_instr = potential_instr;
            }

            return utility::ExhaustionResult::CONTINUE; // Continue to count instructions
        });

        if (potential.has_value() && distance_from_ret <= 10) {
            assign_frame_count(potential, potential_instr);
            break;
        }
    } catch(...) {

    }

    // Some games modify IncrementFrameNumber so we can just assume that the last
    // potential is the correct one.
    if (!s_increment_frame_count_vtable_index.has_value()) {
        assign_frame_count(last_potential, last_potential_instr);
    }

    if (!s_increment_frame_count_vtable_index.has_value()) {
        SPDLOG_ERROR("[FScene] Failed to find increment frame count vtable index");
        return false;
    }

    return true;
}
}