#include <array>
#include <unordered_map>
#include <Windows.h>
#include <spdlog/spdlog.h>

#include <bdshemu.h>

#include <utility/Emulation.hpp>
#include <utility/Module.hpp>

#include "UGameViewportClient.hpp"

#include "FViewport.hpp"

namespace sdk {
namespace detail {
std::optional<size_t> debug_canvas_index{};
std::optional<size_t> viewport_size_xy_index{};
bool already_updated{false};

bool all_indices_found() {
    return debug_canvas_index.has_value() && viewport_size_xy_index.has_value();
}

std::optional<ND_UINT64> read_gpr(const SHEMU_CONTEXT* ctx, ND_UINT32 reg) {
    if (ctx == nullptr || reg >= 32) {
        return std::nullopt;
    }

    // bdshemu lays out the GPR fields in the same order used by bddisasm's
    // register ids. Other SDK scanners already rely on this mapping.
    return ((const ND_UINT64*)&ctx->Registers.RegRax)[reg];
}

bool is_sane_vtable_offset(ND_SIZET offset, size_t vtable_slots) {
    return offset >= 0 &&
        (offset % sizeof(void*)) == 0 &&
        (size_t)(offset / sizeof(void*)) < vtable_slots;
}

// Not a lambda because it makes the try catch block cleaner, less indentation
void update() try {
    if (already_updated) {
        return;
    }

    already_updated = true;

    SPDLOG_INFO("[FViewport] Finding GetDebugCanvas and GetViewportSizeXY indices...");

    // The code that calls InViewport->GetDebugCanvas() is in UGameViewportClient::Draw, so we need to find that function first
    // as well as GetViewportSizeXY
    const auto viewport_draw_fn = UGameViewportClient::get_draw_function();

    if (!viewport_draw_fn) {
        return;
    }

    const auto module_within = utility::get_module_within(*viewport_draw_fn);

    if (!module_within) {
        SPDLOG_ERROR("[FViewport] Failed to find module that FViewport::Draw is in");
        return;
    }

    utility::ShemuContext ctx{*module_within};
    
    // Set up our fake registers
    std::array<uint8_t, 0x200> fake_rcx{};
    std::array<uint8_t, 0x200> fake_rdx{};
    std::array<uint8_t, 0x200> fake_r8{};
    std::array<uint8_t, 0x200> fake_r9{};
    std::array<uintptr_t, 100> fake_vtable{};

    // Set up our fake RDX's vtable so we don't cause any access violations
    *(uintptr_t*)fake_rdx.data() = (uintptr_t)fake_vtable.data();

    // Set up our registers
    ctx.ctx->Registers.RegRip = *viewport_draw_fn;
    ctx.ctx->Registers.RegRcx = (ND_UINT64)fake_rcx.data();
    ctx.ctx->Registers.RegRdx = (ND_UINT64)fake_rdx.data();
    ctx.ctx->Registers.RegR8 = (ND_UINT64)fake_r8.data();
    ctx.ctx->Registers.RegR9 = (ND_UINT64)fake_r9.data();
    ctx.ctx->MemThreshold = 100;

    // Emulate until we find the FViewport vfunc calls. Most UE builds emit
    // call [vtable+disp], but some optimized UE4.25Plus builds load the vfunc
    // into a register first and then call reg. Track only that specific
    // "load from our fake vtable, then call the loaded register" shape.
    std::unordered_map<ND_UINT32, size_t> pending_vtable_call_indices{};

    auto accept_index = [](size_t index) -> utility::ExhaustionResult {
        // First one is always GetDebugCanvas.
        // Second one is always GetViewportSizeXY.
        if (!debug_canvas_index) {
            debug_canvas_index = index;
            SPDLOG_INFO("[FViewport] Found GetDebugCanvas index: {} (offset {:x})", *debug_canvas_index, *debug_canvas_index * sizeof(void*));
        } else if (!viewport_size_xy_index) {
            viewport_size_xy_index = index;
            SPDLOG_INFO("[FViewport] Found GetViewportSizeXY index: {} (offset {:x})", *viewport_size_xy_index, *viewport_size_xy_index * sizeof(void*));
        } else {
            SPDLOG_INFO("[FViewport] Found all indices");
            return utility::ExhaustionResult::BREAK;
        }

        return utility::ExhaustionResult::CONTINUE;
    };

    utility::emulate(*module_within, *viewport_draw_fn, 100, ctx, [&](const utility::ShemuContextExtended& ctx) -> utility::ExhaustionResult {
        SPDLOG_INFO("Emulating instruction: {:x}", ctx.ctx->ctx->Registers.RegRip);

        if (all_indices_found()) {
            return utility::ExhaustionResult::BREAK;
        }

        if (ctx.next.writes_to_memory) {
            // just do not care
            return utility::ExhaustionResult::STEP_OVER;
        }

        if (ctx.next.ix.OperandsCount > 0 && ctx.next.ix.Operands[0].Type == ND_OPERAND_TYPE::ND_OP_REG) {
            pending_vtable_call_indices.erase(ctx.next.ix.Operands[0].Info.Register.Reg);
        }

        if (std::string_view{ctx.next.ix.Mnemonic}.starts_with("MOV") && ctx.next.ix.OperandsCount >= 2) {
            const auto& dst = ctx.next.ix.Operands[0];
            const auto& src = ctx.next.ix.Operands[1];

            if (dst.Type == ND_OPERAND_TYPE::ND_OP_REG &&
                src.Type == ND_OPERAND_TYPE::ND_OP_MEM &&
                src.Info.Memory.HasBase &&
                src.Info.Memory.HasDisp &&
                is_sane_vtable_offset(src.Info.Memory.Disp, fake_vtable.size()))
            {
                const auto base_value = read_gpr(ctx.ctx->ctx.get(), src.Info.Memory.Base);

                if (base_value && *base_value == (ND_UINT64)fake_vtable.data()) {
                    const auto index = (size_t)(src.Info.Memory.Disp / sizeof(void*));
                    pending_vtable_call_indices[dst.Info.Register.Reg] = index;
                    SPDLOG_INFO("[FViewport] Tracked register-loaded FViewport vfunc candidate: reg {} index {} (offset {:x})",
                        (uint32_t)dst.Info.Register.Reg, index, index * sizeof(void*));
                }
            }
        }

        if (ctx.ctx->ctx->Registers.RegRcx == (uintptr_t)fake_rdx.data()) {
            SPDLOG_INFO("[FViewport] rip: {:x}, rcx: {:x}", ctx.ctx->ctx->Registers.RegRip, ctx.ctx->ctx->Registers.RegRcx);
        }

        if (std::string_view{ctx.next.ix.Mnemonic}.starts_with("CALL")) {
            SPDLOG_INFO("[FViewport] Examining CALL at {:x}", ctx.ctx->ctx->Registers.RegRip);

            if (ctx.next.ix.IsRipRelative) {
                // Null out RCX so we don't accidentally find something else on the next iteration
                // We can always assume that calls trample RCX so this is safe
                ctx.ctx->ctx->Registers.RegRcx = 0;

                SPDLOG_INFO("[FViewport] Skipping RIP-relative call");
                return utility::ExhaustionResult::STEP_OVER;
            }

            if (ctx.ctx->ctx->Registers.RegRcx == (ND_UINT64)fake_rdx.data() &&
                ctx.next.ix.OperandsCount > 0 &&
                ctx.next.ix.Operands[0].Type == ND_OPERAND_TYPE::ND_OP_REG)
            {
                const auto reg = ctx.next.ix.Operands[0].Info.Register.Reg;
                const auto pending_index = pending_vtable_call_indices.find(reg);

                if (pending_index != pending_vtable_call_indices.end()) {
                    const auto result = accept_index(pending_index->second);
                    pending_vtable_call_indices.erase(pending_index);

                    // Null out RCX so we do not accidentally find something
                    // else on the next iteration. Calls are allowed to trample
                    // RCX, so this mirrors the existing call handling.
                    ctx.ctx->ctx->Registers.RegRcx = 0;
                    return result == utility::ExhaustionResult::BREAK ? result : utility::ExhaustionResult::STEP_OVER;
                }
            }

            // Check if any opcode is a register
            for (auto i = 0; i < ctx.next.ix.OperandsCount; ++i) {
                const auto& op = ctx.next.ix.Operands[i];

                if (op.Type == ND_OPERAND_TYPE::ND_OP_MEM &&
                    op.Info.Memory.HasBase &&
                    op.Info.Memory.HasDisp &&
                    is_sane_vtable_offset(op.Info.Memory.Disp, fake_vtable.size()))
                {
                    if (ctx.ctx->ctx->Registers.RegRcx == (ND_UINT64)fake_rdx.data()) {
                        const auto offset = op.Info.Memory.Disp;
                        const auto index = offset / sizeof(void*);

                        if (const auto result = accept_index((size_t)index); result == utility::ExhaustionResult::BREAK) {
                            return result;
                        }
                    }
                }
            }

            // Null out RCX so we don't accidentally find something else on the next iteration
            // We can always assume that calls trample RCX so this is safe
            ctx.ctx->ctx->Registers.RegRcx = 0;
            
            // just do not care
            return utility::ExhaustionResult::STEP_OVER;
        }

        return utility::ExhaustionResult::CONTINUE;
    });

    if (!debug_canvas_index) {
        SPDLOG_ERROR("[FViewport] Failed to find GetDebugCanvas index");
    }

    if (!viewport_size_xy_index) {
        SPDLOG_ERROR("[FViewport] Failed to find GetViewportSizeXY index");
    }
} catch(...) {
    SPDLOG_ERROR("[FViewport] Failed to find GetDebugCanvas index, exception occurred during scan");
}
}

std::optional<size_t> FViewport::get_debug_canvas_index() {
    detail::update();

    return detail::debug_canvas_index;
}

std::optional<size_t> FViewport::get_viewport_size_xy_index() {
    detail::update();

    return detail::viewport_size_xy_index;
}

FRHITexture2D* FViewport::get_scene_viewport_render_target_texture_direct() const {
    // SHf/UE 5.4 FSceneViewport stores the actual scene FRHITexture on the FViewport base.
    // The similarly named Slate viewport texture fields are FSlateRenderTargetRHI and must not be used here.
    constexpr uintptr_t base_render_target_texture_offset = 0x08;
    constexpr uintptr_t buffered_render_targets_data_offset = 0x2C0;
    constexpr uintptr_t buffered_render_targets_count_offset = 0x2C8;
    constexpr uintptr_t render_thread_texture_offset = 0x2E0;
    constexpr uintptr_t buffered_render_targets_index_offset = 0x2F0;

    auto is_valid_texture = [](FRHITexture2D* texture) {
        if (texture == nullptr || IsBadReadPtr(texture, sizeof(void*))) {
            return false;
        }

        void* vtable{};

        try {
            vtable = *(void**)texture;
        } catch (...) {
            return false;
        }

        if (vtable == nullptr || IsBadReadPtr(vtable, sizeof(void*))) {
            return false;
        }

        if (!utility::get_module_within(vtable).has_value()) {
            return false;
        }

        FRHITexture2D::set_vtable(vtable);
        return true;
    };

    if (this == nullptr || IsBadReadPtr(this, buffered_render_targets_index_offset + sizeof(int32_t))) {
        return nullptr;
    }

    const auto render_thread_texture = *(FRHITexture2D**)((uintptr_t)this + render_thread_texture_offset);

    if (is_valid_texture(render_thread_texture)) {
        return render_thread_texture;
    }

    const auto base_render_target_texture = *(FRHITexture2D**)((uintptr_t)this + base_render_target_texture_offset);

    if (is_valid_texture(base_render_target_texture)) {
        return base_render_target_texture;
    }

    const auto count = *(int32_t*)((uintptr_t)this + buffered_render_targets_count_offset);
    const auto index = *(int32_t*)((uintptr_t)this + buffered_render_targets_index_offset);
    const auto data = *(FRHITexture2D***)((uintptr_t)this + buffered_render_targets_data_offset);

    if (count <= 0 || count > 8 || index < 0 || index >= count ||
        data == nullptr || IsBadReadPtr(data, sizeof(FRHITexture2D*) * count))
    {
        return nullptr;
    }

    const auto buffered_texture = data[index];

    if (is_valid_texture(buffered_texture)) {
        return buffered_texture;
    }

    return nullptr;
}
}
