#include <utility/Scan.hpp>
#include <utility/Module.hpp>

#include <spdlog/spdlog.h>

#include "Utility.hpp"
#include "FScene.hpp"

namespace sdk {
bool FScene::update_offsets(FScene* scene) {
    enum class CacheValidationResult {
        Valid,
        StructuralMismatch,
        TransientFailure,
    };

    static uint32_t s_cached_retry_count{};

    if (scene == nullptr) {
        return false;
    }

    if (s_attempted_update && s_frame_count_offset.has_value()) {
        return true;
    }

    if (IsBadReadPtr(scene, sizeof(void*))) {
        SPDLOG_ERROR("[FScene] Invalid scene pointer");
        return false;
    }

    s_vtable = *(uintptr_t*)scene;
    const auto module = utility::get_module_within((void*)*s_vtable).value_or(nullptr);

    auto validate_cached_offsets = [&](uint32_t start_frame_index, uint32_t increment_index, uint32_t get_frame_index, uint32_t frame_count_offset) {
        // UE 5.7 titles can place FScene's frame count much deeper in the object than older builds.
        // The read/provenance checks below are the real safety checks, so keep the coarse upper bound wide enough
        // to accept valid 5.7 layouts like TQ2's 0x5040 offset.
        if (start_frame_index >= 200 || increment_index >= 200 || get_frame_index >= 200 || frame_count_offset == 0 || frame_count_offset > 0x10000) {
            return CacheValidationResult::StructuralMismatch;
        }

        const auto vtable = *(uintptr_t**)scene;

        for (const auto index : {start_frame_index, increment_index, get_frame_index}) {
            const auto fn = vtable[index];

            if (fn == 0 || IsBadReadPtr((void*)fn, sizeof(void*))) {
                return CacheValidationResult::TransientFailure;
            }

            const auto fn_module = utility::get_module_within(fn).value_or(nullptr);

            if (module != nullptr && fn_module != module) {
                return CacheValidationResult::StructuralMismatch;
            }
        }

        try {
            [[maybe_unused]] const auto current_frame_count = *(uint32_t*)((uintptr_t)scene + frame_count_offset);
        } catch (...) {
            return CacheValidationResult::TransientFailure;
        }

        return CacheValidationResult::Valid;
    };

    if (!s_frame_count_offset && module != nullptr) {
        if (const auto cached = discovery_cache::load_entry("fscene_offsets", module)) {
            const auto start_frame_index = cached->value("start_frame_vtable_index", UINT32_MAX);
            const auto increment_index = cached->value("increment_frame_count_vtable_index", UINT32_MAX);
            const auto get_frame_index = cached->value("get_frame_count_vtable_index", UINT32_MAX);
            const auto frame_count_offset = cached->value("frame_count_offset", UINT32_MAX);

            switch (validate_cached_offsets(start_frame_index, increment_index, get_frame_index, frame_count_offset)) {
            case CacheValidationResult::Valid:
                s_start_frame_vtable_index = start_frame_index;
                s_increment_frame_count_vtable_index = increment_index;
                s_get_frame_count_vtable_index = get_frame_index;
                s_frame_count_offset = frame_count_offset;
                s_attempted_update = true;
                s_cached_retry_count = 0;
                SPDLOG_DEBUG("[FScene] Reused cached frame-count discovery");
                return true;
            case CacheValidationResult::TransientFailure:
                ++s_cached_retry_count;
                if (s_cached_retry_count <= 8) {
                    SPDLOG_DEBUG("[FScene] Deferred cached frame-count reuse attempt {} due to transient validation failure", s_cached_retry_count);
                    return false;
                }

                SPDLOG_DEBUG("[FScene] Falling back to live FScene scan after {} transient cached validation failures", s_cached_retry_count);
                s_cached_retry_count = 0;
                break;
            case CacheValidationResult::StructuralMismatch:
                s_cached_retry_count = 0;
                discovery_cache::invalidate_entry("fscene_offsets");
                break;
            }
        }
    }

    if (s_attempted_update) {
        return s_frame_count_offset.has_value();
    }

    s_attempted_update = true;

    SPDLOG_DEBUG("[FScene] Attempting to find offsets for FScene");
    SPDLOG_DEBUG("[FScene] Vtable: 0x{:x}", *s_vtable);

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
            SPDLOG_DEBUG("[FScene] Reached end of vtable at index {}", i);
            break;
        }

        if (!utility::get_module_within(potential_fn)) {
            SPDLOG_DEBUG("[FScene] Reached end of vtable at index {}", i);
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

            SPDLOG_DEBUG("Found INC at {:x} ({}): Type={}, HasBase={}, Base={}, HasDisp={}, Disp={:x}",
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
                SPDLOG_DEBUG("[FScene] Found a potential increment frame count instruction at 0x{:x}, index {}", ctx.addr, i);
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

    if (module != nullptr && s_start_frame_vtable_index && s_increment_frame_count_vtable_index && s_get_frame_count_vtable_index && s_frame_count_offset) {
        discovery_cache::save_entry("fscene_offsets", module, {
            {"start_frame_vtable_index", *s_start_frame_vtable_index},
            {"increment_frame_count_vtable_index", *s_increment_frame_count_vtable_index},
            {"get_frame_count_vtable_index", *s_get_frame_count_vtable_index},
            {"frame_count_offset", *s_frame_count_offset}
        });
    }

    return true;
}
}
