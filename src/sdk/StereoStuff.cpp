#include <algorithm>
#include <array>
#include <unordered_map>
#include <unordered_set>

#include <spdlog/spdlog.h>
#include <windows.h>

#include <utility/Module.hpp>
#include <tracy/Tracy.hpp>

#include "StereoStuff.hpp"

// Resolve FRHITexture::GetNativeResource across UE5.7 variants.
// Some games return a wrapper object and some keep the native resource at different vtable slots.
void* FRHITexture::get_native_resource() const {
    static std::unordered_map<uintptr_t, size_t> resolved_index_by_vtable{};
    static std::unordered_map<uintptr_t, size_t> resolved_member_offset_by_vtable{};
    static std::unordered_map<uintptr_t, std::optional<uintptr_t>> unwrap_offset_by_vtable{};
    static std::unordered_map<uintptr_t, uint64_t> failed_probe_timestamp_by_vtable{};
    static const bool tq2_guard = []() {
        const auto module_path = utility::get_module_path(utility::get_executable());
        if (!module_path.has_value() || module_path->empty()) {
            return false;
        }

        auto lower_path = *module_path;
        std::transform(lower_path.begin(), lower_path.end(), lower_path.begin(), [](unsigned char c) {
            return (char)std::tolower(c);
        });

        return lower_path.find("tq2-win64-shipping.exe") != std::string::npos ||
               lower_path.find("tq2_win64_shipping.exe") != std::string::npos;
    }();

    auto try_read_ptr_nothrow = [](uintptr_t address, void*& out) noexcept {
        __try {
            out = *(void**)address;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out = nullptr;
            return false;
        }
    };

    auto is_vtable_d3d = [](std::string_view module_path_lower) {
        return module_path_lower.ends_with("d3d11.dll") ||
            module_path_lower.ends_with("d3d12.dll") ||
            module_path_lower.ends_with("d3d12core.dll") ||
            module_path_lower.ends_with("dxgi.dll") ||
            module_path_lower.ends_with("d3d12sdklayers.dll") ||
            module_path_lower.ends_with("d3d11_1sdklayers.dll") ||
            module_path_lower.ends_with("d3d11_2sdklayers.dll") ||
            module_path_lower.ends_with("d3d11_3sdklayers.dll") ||
            module_path_lower.ends_with("d3d11on12.dll");
    };

    auto classify_native_resource = [&](void* potential_resource, std::optional<uintptr_t>& out_unwrap_offset) -> bool {
        out_unwrap_offset.reset();

        if (potential_resource == nullptr || IsBadReadPtr(potential_resource, sizeof(void*))) {
            return false;
        }

        void* potential_vtable{};
        if (!try_read_ptr_nothrow((uintptr_t)potential_resource, potential_vtable) ||
            potential_vtable == nullptr ||
            IsBadReadPtr(potential_vtable, sizeof(void*)))
        {
            return false;
        }

        const auto module_within = utility::get_module_within(potential_vtable);

        if (module_within) {
            if (const auto module_path = utility::get_module_path(*module_within)) {
                auto module_path_lower = std::string(*module_path);
                std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);

                if (is_vtable_d3d(module_path_lower)) {
                    return true;
                }
            }
        }

        // Some versions wrap the native resource; scan wrapper fields for a D3D-backed object.
        constexpr uintptr_t kMaxWrapperScanOffset = 0x800;

        for (uintptr_t offset = sizeof(void*); offset <= kMaxWrapperScanOffset; offset += sizeof(void*)) {
            void* wrapped_resource{};
            if (!try_read_ptr_nothrow((uintptr_t)potential_resource + offset, wrapped_resource)) {
                continue;
            }

            if (wrapped_resource == nullptr || IsBadReadPtr(wrapped_resource, sizeof(void*))) {
                continue;
            }

            void* wrapped_vtable_raw{};
            if (!try_read_ptr_nothrow((uintptr_t)wrapped_resource, wrapped_vtable_raw)) {
                continue;
            }

            auto wrapped_vtable = (void**)wrapped_vtable_raw;
            if (wrapped_vtable == nullptr || IsBadReadPtr(wrapped_vtable, sizeof(void*))) {
                continue;
            }

            const auto wrapped_module = utility::get_module_within(wrapped_vtable);

            if (!wrapped_module) {
                continue;
            }

            const auto wrapped_module_path = utility::get_module_path(*wrapped_module);

            if (!wrapped_module_path) {
                continue;
            }

            auto wrapped_module_path_lower = std::string(*wrapped_module_path);
            std::transform(wrapped_module_path_lower.begin(), wrapped_module_path_lower.end(), wrapped_module_path_lower.begin(), ::tolower);

            if (is_vtable_d3d(wrapped_module_path_lower)) {
                out_unwrap_offset = offset;
                return true;
            }
        }

        return false;
    };

    auto apply_unwrap = [&](void* candidate, const std::optional<uintptr_t>& unwrap_offset) -> void* {
        if (candidate == nullptr) {
            return nullptr;
        }

        if (!unwrap_offset) {
            return candidate;
        }

        const auto resource_ptr = (uintptr_t)candidate + *unwrap_offset;
        if (IsBadReadPtr((void*)resource_ptr, sizeof(void*))) {
            return nullptr;
        }

        return *(void**)resource_ptr;
    };

    const auto vtable = *(void* (***)(const FRHITexture*))this;

    if (vtable == nullptr || IsBadReadPtr(vtable, sizeof(void*) * 8)) {
        return nullptr;
    }

    const auto vtable_addr = (uintptr_t)vtable;

    // Ignore heap-like false positives.
    if (!utility::get_module_within(vtable).has_value()) {
        return nullptr;
    }

    auto call_get_native_candidate = [&](size_t index) -> void* {
        if (IsBadReadPtr(vtable, sizeof(void*) * (index + 1))) {
            return nullptr;
        }

        const auto fn_raw = vtable[index];
        if (fn_raw == nullptr || IsBadReadPtr(fn_raw, 1)) {
            return nullptr;
        }

        using CandidateFn = void* (__fastcall*)(const FRHITexture*);
        auto fn = (CandidateFn)fn_raw;

        void* result{};
        __try {
            result = fn(this);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }

        return result;
    };

    auto resolve_from_texture_members = [&](std::optional<uintptr_t>& out_unwrap_offset, size_t& out_member_offset) -> void* {
        constexpr size_t kMaxTextureScanOffset = 0x180;

        for (size_t offset = sizeof(void*); offset <= kMaxTextureScanOffset; offset += sizeof(void*)) {
            void* candidate{};
            if (!try_read_ptr_nothrow((uintptr_t)this + offset, candidate) || candidate == nullptr) {
                continue;
            }

            if (classify_native_resource(candidate, out_unwrap_offset)) {
                out_member_offset = offset;
                return candidate;
            }
        }

        return nullptr;
    };

    auto resolve_vtable_index = [&]() -> std::optional<size_t> {
        ZoneScopedN("FRHITexture::get_native_resource resolve_vtable_index");
        SPDLOG_INFO("Attempting to get vtable index for FRHITexture::GetNativeResource");

        try {
            const auto vtable_module = utility::get_module_within(vtable);

            if (vtable_module) {
                SPDLOG_INFO(" Vtable: {:x} (rel {:x})", (uintptr_t)vtable, (uintptr_t)vtable - (uintptr_t)*vtable_module);
            } else {
                SPDLOG_INFO(" Vtable: {:x} (could not detect module)", (uintptr_t)vtable);
            }

            // TQ2 is unstable when aggressively probing virtual slots; stay conservative there.
            if (tq2_guard) {
                constexpr std::array<size_t, 1> kConservativeIndices{7};
                for (const auto idx : kConservativeIndices) {
                    const auto candidate = call_get_native_candidate(idx);
                    std::optional<uintptr_t> unwrap_offset{};

                    if (classify_native_resource(candidate, unwrap_offset)) {
                        unwrap_offset_by_vtable[vtable_addr] = unwrap_offset;
                        SPDLOG_INFO(" Using FRHITexture::GetNativeResource index {}", idx);
                        return idx;
                    }
                }
            } else {
                constexpr std::array<size_t, 10> kPreferredIndices{7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
                for (const auto idx : kPreferredIndices) {
                    const auto candidate = call_get_native_candidate(idx);
                    std::optional<uintptr_t> unwrap_offset{};

                    if (classify_native_resource(candidate, unwrap_offset)) {
                        unwrap_offset_by_vtable[vtable_addr] = unwrap_offset;
                        SPDLOG_INFO(" Using FRHITexture::GetNativeResource index {}", idx);
                        return idx;
                    }
                }
            }
        } catch (...) {
            // keep this path non-fatal
        }

        SPDLOG_WARN("Failed to find vtable index for FRHITexture::GetNativeResource");
        return std::nullopt;
    };

    auto resolve_member_offset = [&]() -> void* {
        std::optional<uintptr_t> unwrap_offset{};
        size_t member_offset{};
        const auto candidate = resolve_from_texture_members(unwrap_offset, member_offset);

        if (candidate == nullptr) {
            return nullptr;
        }

        resolved_member_offset_by_vtable[vtable_addr] = member_offset;
        unwrap_offset_by_vtable[vtable_addr] = unwrap_offset;
        SPDLOG_INFO(" Found FRHITexture native resource through member offset 0x{:x}", member_offset);
        return apply_unwrap(candidate, unwrap_offset);
    };

    // First try cached member offset path (fast and avoids vfunc probing).
    if (const auto member_it = resolved_member_offset_by_vtable.find(vtable_addr); member_it != resolved_member_offset_by_vtable.end()) {
        void* candidate{};
        if (try_read_ptr_nothrow((uintptr_t)this + member_it->second, candidate)) {
            std::optional<uintptr_t> unwrap_offset{};
            if (classify_native_resource(candidate, unwrap_offset)) {
                unwrap_offset_by_vtable[vtable_addr] = unwrap_offset;
                return apply_unwrap(candidate, unwrap_offset);
            }
        }

        resolved_member_offset_by_vtable.erase(member_it);
        unwrap_offset_by_vtable.erase(vtable_addr);
    }

    // TQ2: avoid vtable-slot probing entirely. That probing can call the wrong virtuals on
    // transient objects and trip pure-virtual/material-destruction fatal paths.
    if (tq2_guard) {
        resolved_index_by_vtable.erase(vtable_addr);

        // Throttle failed probes; this can be called very frequently from the render thread.
        constexpr uint64_t kRetryIntervalMs = 2000;
        const auto now_ms = GetTickCount64();
        if (const auto failed_it = failed_probe_timestamp_by_vtable.find(vtable_addr); failed_it != failed_probe_timestamp_by_vtable.end()) {
            if (now_ms - failed_it->second < kRetryIntervalMs) {
                return nullptr;
            }
        }

        if (auto resolved_resource = resolve_member_offset(); resolved_resource != nullptr) {
            failed_probe_timestamp_by_vtable.erase(vtable_addr);
            return resolved_resource;
        }

        failed_probe_timestamp_by_vtable[vtable_addr] = now_ms;
        return nullptr;
    }

    // Then try cached vtable-index path.
    if (auto index_it = resolved_index_by_vtable.find(vtable_addr); index_it != resolved_index_by_vtable.end()) {
        const auto candidate = call_get_native_candidate(index_it->second);
        std::optional<uintptr_t> unwrap_offset{};

        if (classify_native_resource(candidate, unwrap_offset)) {
            unwrap_offset_by_vtable[vtable_addr] = unwrap_offset;
            return apply_unwrap(candidate, unwrap_offset);
        }

        resolved_index_by_vtable.erase(index_it);
        unwrap_offset_by_vtable.erase(vtable_addr);
    }

    // Throttle failed probes; this can be called very frequently from the render thread.
    constexpr uint64_t kRetryIntervalMs = 2000;
    const auto now_ms = GetTickCount64();
    if (const auto failed_it = failed_probe_timestamp_by_vtable.find(vtable_addr); failed_it != failed_probe_timestamp_by_vtable.end()) {
        if (now_ms - failed_it->second < kRetryIntervalMs) {
            return nullptr;
        }
    }

    // Prefer index resolution first; if it fails, fallback to scanning object members.
    if (const auto resolved_index = resolve_vtable_index(); resolved_index.has_value()) {
        failed_probe_timestamp_by_vtable.erase(vtable_addr);
        resolved_index_by_vtable[vtable_addr] = *resolved_index;

        const auto candidate = call_get_native_candidate(*resolved_index);
        std::optional<uintptr_t> unwrap_offset{};
        if (!classify_native_resource(candidate, unwrap_offset)) {
            return nullptr;
        }

        unwrap_offset_by_vtable[vtable_addr] = unwrap_offset;
        return apply_unwrap(candidate, unwrap_offset);
    }

    // Member scanning is read-only and avoids extra virtual calls; keep it enabled for TQ2.
    if (auto resolved_resource = resolve_member_offset(); resolved_resource != nullptr) {
        if (tq2_guard) {
            static bool s_logged_tq2_member_fallback{};
            if (!s_logged_tq2_member_fallback) {
                s_logged_tq2_member_fallback = true;
                SPDLOG_INFO("TQ2: FRHITexture native resource resolved via member-offset fallback");
            }
        }

        failed_probe_timestamp_by_vtable.erase(vtable_addr);
        return resolved_resource;
    }

    failed_probe_timestamp_by_vtable[vtable_addr] = now_ms;
    return nullptr;
}

void FRHITexture2D::set_vtable(void* vtable) {
    FRHITexture2D::s_vtable = vtable;
}

void* FRHITexture2D::get_vtable() {
    return FRHITexture2D::s_vtable;
}
