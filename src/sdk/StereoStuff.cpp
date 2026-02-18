#include <algorithm>
#include <array>
#include <unordered_map>
#include <unordered_set>

#include <spdlog/spdlog.h>
#include <windows.h>

#include <utility/Module.hpp>
#include <tracy/Tracy.hpp>

#include "StereoStuff.hpp"

// The first pointer returned that we run into
// that has a vtable pointing into d3d11 or d3d12.dll
// is GetNativeResource.
void* FRHITexture::get_native_resource() const {
    static std::optional<uintptr_t> offset_to_resource{};
    static std::unordered_map<uintptr_t, size_t> resolved_index_by_vtable{};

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

    auto classify_native_resource = [&](void* potential_resource) -> bool {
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

        // Some versions can wrap the native resource. Search nearby pointers for a D3D-backed object.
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
                offset_to_resource = offset;
                return true;
            }
        }

        return false;
    };

    const auto vtable = *(void* (***)(const FRHITexture*))this;

    if (vtable == nullptr || IsBadReadPtr(vtable, sizeof(void*) * 8)) {
        return nullptr;
    }

    const auto vtable_addr = (uintptr_t)vtable;

    // Invalid heap-like vtables are often from false-positive object picks during hook scanning.
    // Never cache those globally.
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

    auto resolve_vtable_index = [&](const FRHITexture* tex) -> std::optional<size_t> {
        ZoneScopedN("FRHITexture::get_native_resource resolve_vtable_index");
        SPDLOG_INFO("Attempting to get vtable index for FRHITexture::GetNativeResource");

        try {
            const auto vtable_module = utility::get_module_within(vtable);

            if (vtable_module) {
                SPDLOG_INFO(" Vtable: {:x} (rel {:x})", (uintptr_t)vtable, (uintptr_t)vtable - (uintptr_t)*vtable_module);
            } else {
                SPDLOG_INFO(" Vtable: {:x} (could not detect module)", (uintptr_t)vtable);
            }

            // UE5.7 RHI PDBs show FRHITexture::GetNativeResource at index 7.
            // Keep probing strict to avoid invoking unrelated virtuals that may mutate engine state.
            constexpr std::array<size_t, 1> kPreferredIndices{7};
            for (const auto idx : kPreferredIndices) {
                const auto candidate = call_get_native_candidate(idx);
                if (classify_native_resource(candidate)) {
                    SPDLOG_INFO(" Using FRHITexture::GetNativeResource index {}", idx);
                    return idx;
                }
            }

            std::unordered_set<uintptr_t> seen_vtables{};
            constexpr std::array<size_t, 1> kProbeIndices{7};

            for (const auto i : kProbeIndices) {
                const auto potential_resource = call_get_native_candidate(i);

                if (potential_resource == nullptr || IsBadReadPtr(potential_resource, sizeof(void*))) {
                    continue;
                }

                void* potential_vtable{};
                if (!try_read_ptr_nothrow((uintptr_t)potential_resource, potential_vtable) ||
                    potential_vtable == nullptr ||
                    IsBadReadPtr(potential_vtable, sizeof(void*)))
                {
                    continue;
                }

                if (seen_vtables.contains((uintptr_t)potential_vtable)) {
                    continue;
                }

                seen_vtables.insert((uintptr_t)potential_vtable);

                if (classify_native_resource(potential_resource)) {
                    SPDLOG_INFO(" Found vtable index {} for FRHITexture::GetNativeResource", i);
                    return i;
                }
            }
        } catch (...) {
            // keep this path non-fatal, callers may pass temporary invalid objects while scanning
        }

        SPDLOG_WARN("Failed to find vtable index for FRHITexture::GetNativeResource");
        return std::nullopt;
    };

    auto it = resolved_index_by_vtable.find(vtable_addr);
    if (it == resolved_index_by_vtable.end()) {
        const auto resolved = resolve_vtable_index(this);
        if (!resolved) {
            return nullptr;
        }

        it = resolved_index_by_vtable.emplace(vtable_addr, *resolved).first;
    }

    void* result = call_get_native_candidate(it->second);
    if (result == nullptr) {
        // Per-vtable re-probe once if a previously working slot no longer works.
        resolved_index_by_vtable.erase(it);
        const auto resolved = resolve_vtable_index(this);
        if (!resolved) {
            return nullptr;
        }

        resolved_index_by_vtable[vtable_addr] = *resolved;
        result = call_get_native_candidate(*resolved);
    }

    if (result == nullptr || IsBadReadPtr(result, sizeof(void*))) {
        return nullptr;
    }

    if (offset_to_resource) {
        const auto resource_ptr = (uintptr_t)result + *offset_to_resource;

        if (IsBadReadPtr((void*)resource_ptr, sizeof(void*))) {
            return nullptr;
        }

        return *(void**)resource_ptr;
    }

    return result;
}

void FRHITexture2D::set_vtable(void* vtable) {
    FRHITexture2D::s_vtable = vtable;
}

void* FRHITexture2D::get_vtable() {
    return FRHITexture2D::s_vtable;
}
