#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <atomic>

#include <array>
#include <spdlog/spdlog.h>
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>

#include <utility/Module.hpp>
#include <tracy/Tracy.hpp>

#include "StereoStuff.hpp"
#include "DynamicRHI.hpp"
#include "Utility.hpp"

namespace {
using GetNativeResourceFn = void* (*)(const FRHITexture*, void*, const FRHITexture*, uint32_t);

constexpr uintptr_t kMaxWrapperScan = 0x400;

enum class CandidateKind {
    None,
    Wrapper,
    Direct,
    OutParam,
};

struct NativeResourceSelection {
    size_t index{};
    CandidateKind kind{ CandidateKind::None };
    std::optional<uintptr_t> wrapper_offset{};
};

bool try_read_ptr(const void* address, void** out);
bool is_d3d_resource_ptr(void* candidate);

std::mutex g_native_resource_mutex{};
std::unordered_map<uintptr_t, NativeResourceSelection> g_native_resource_cache{};
std::atomic<bool> g_logged_rhi_module_mismatch{false};

std::optional<uintptr_t> get_dynamic_rhi_module_base() {
    static std::optional<uintptr_t> cached{};
    static bool tried = false;

    if (tried) {
        return cached;
    }

    tried = true;

    auto* rhi = sdk::FDynamicRHI::get();
    if (rhi == nullptr) {
        return cached;
    }

    void* vtable = nullptr;
    if (!try_read_ptr(rhi, &vtable) || vtable == nullptr) {
        return cached;
    }

    if (const auto module = utility::get_module_within(vtable); module) {
        cached = reinterpret_cast<uintptr_t>(*module);
    }

    return cached;
}

void* safe_get_native_resource(GetNativeResourceFn func, const FRHITexture* tex, void* out, bool* had_exception = nullptr) {
    if (had_exception != nullptr) {
        *had_exception = false;
    }

    __try {
        // Pass explicit values for r8/r9 to avoid undefined garbage when probing
        // entries that use the 4-argument native-resource ABI.
        return func(tex, out, tex, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (had_exception != nullptr) {
            *had_exception = true;
        }
        return nullptr;
    }
}

bool try_read_ptr(const void* address, void** out) {
    __try {
        *out = *(void* const*)address;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out = nullptr;
        return false;
    }
}

void* normalize_native_resource_result(void* result, void* out, size_t out_size) {
    if (out == nullptr || out_size < sizeof(void*)) {
        return result;
    }

    const auto result_addr = reinterpret_cast<uintptr_t>(result);
    const auto out_addr = reinterpret_cast<uintptr_t>(out);
    const auto out_end = out_addr + out_size;

    void* out_value = nullptr;
    const bool have_out_value = try_read_ptr(out, &out_value) && out_value != nullptr;
    const bool out_is_d3d_resource = have_out_value && is_d3d_resource_ptr(out_value);

    if (result == nullptr) {
        if (out_is_d3d_resource) {
            static bool logged_out_param_null = false;
            if (!logged_out_param_null) {
                SPDLOG_INFO("GetNativeResource returned nullptr; using out param value");
                logged_out_param_null = true;
            }
            return out_value;
        }

        return nullptr;
    }

    if (result_addr >= out_addr && result_addr + sizeof(void*) <= out_end) {
        if (out_is_d3d_resource) {
            static bool logged_out_param = false;
            if (!logged_out_param) {
                SPDLOG_INFO("GetNativeResource returned out param pointer; using out value");
                logged_out_param = true;
            }
            return out_value;
        }

        // Some RHI implementations return the output buffer itself. Keep the
        // original pointer unless the out param is a verified D3D resource.
        return result;
    }

    return result;
}

void* read_out_param_value(void* out, size_t out_size) {
    if (out == nullptr || out_size < sizeof(void*)) {
        return nullptr;
    }

    void* out_value = nullptr;
    if (!try_read_ptr(out, &out_value)) {
        return nullptr;
    }

    return out_value;
}

bool is_d3d_module(std::string_view module_path_lower) {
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

bool supports_resource_iid(void* candidate, REFIID iid) {
    if (candidate == nullptr || IsBadReadPtr(candidate, sizeof(void*))) {
        return false;
    }

    auto* unknown = static_cast<IUnknown*>(candidate);
    void* iface = nullptr;
    HRESULT hr = E_FAIL;

    __try {
        hr = unknown->QueryInterface(iid, &iface);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    if (SUCCEEDED(hr) && iface != nullptr) {
        static_cast<IUnknown*>(iface)->Release();
        return true;
    }

    return false;
}

bool is_d3d_resource_ptr(void* candidate) {
    if (candidate == nullptr || IsBadReadPtr(candidate, sizeof(void*))) {
        return false;
    }

    void* vtable = nullptr;
    if (!try_read_ptr(candidate, &vtable)) {
        return false;
    }

    if (vtable == nullptr || IsBadReadPtr(vtable, sizeof(void*))) {
        return false;
    }

    const auto module_within = utility::get_module_within(vtable);
    if (!module_within) {
        return false;
    }

    const auto module_path = utility::get_module_path(*module_within);
    if (!module_path) {
        return false;
    }

    auto module_path_lower = std::string(*module_path);
    std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);

    if (!is_d3d_module(module_path_lower)) {
        return false;
    }

    const bool is_d3d12_like =
        module_path_lower.ends_with("d3d12.dll") ||
        module_path_lower.ends_with("d3d12core.dll") ||
        module_path_lower.ends_with("d3d12sdklayers.dll");
    const bool is_d3d11_like =
        module_path_lower.ends_with("d3d11.dll") ||
        module_path_lower.ends_with("d3d11_1sdklayers.dll") ||
        module_path_lower.ends_with("d3d11_2sdklayers.dll") ||
        module_path_lower.ends_with("d3d11_3sdklayers.dll") ||
        module_path_lower.ends_with("d3d11on12.dll");

    if (is_d3d12_like && supports_resource_iid(candidate, __uuidof(ID3D12Resource))) {
        return true;
    }

    if (is_d3d11_like && supports_resource_iid(candidate, __uuidof(ID3D11Resource))) {
        return true;
    }

    // When module resolution returns an edge module (e.g. dxgi), still require
    // one of the resource interfaces to avoid accepting arbitrary COM objects.
    return supports_resource_iid(candidate, __uuidof(ID3D12Resource)) ||
        supports_resource_iid(candidate, __uuidof(ID3D11Resource));
}

std::optional<uintptr_t> find_d3d_resource_offset(void* returned_object) {
    if (returned_object == nullptr || IsBadReadPtr(returned_object, sizeof(void*))) {
        return std::nullopt;
    }

    for (uintptr_t offset = sizeof(void*); offset <= kMaxWrapperScan; offset += sizeof(void*)) {
        void* potential_resource = nullptr;
        if (!try_read_ptr(reinterpret_cast<uint8_t*>(returned_object) + offset, &potential_resource)) {
            continue;
        }

        if (potential_resource != nullptr && is_d3d_resource_ptr(potential_resource)) {
            return offset;
        }
    }

    return std::nullopt;
}

void* find_d3d_resource_ptr_in_buffer(void* buffer, size_t size) {
    if (buffer == nullptr || size < sizeof(void*)) {
        return nullptr;
    }

    for (size_t offset = 0; offset + sizeof(void*) <= size; offset += sizeof(void*)) {
        void* candidate = nullptr;
        if (!try_read_ptr(reinterpret_cast<uint8_t*>(buffer) + offset, &candidate)) {
            continue;
        }

        if (candidate != nullptr && is_d3d_resource_ptr(candidate)) {
            return candidate;
        }
    }

    return nullptr;
}
}

// The first pointer returned that we run into
// that has a vtable pointing into d3d11 or d3d12.dll
// is GetNativeResource.
void* FRHITexture::get_native_resource() const {
    ZoneScopedN("FRHITexture::get_native_resource");

    void* vtable_raw = nullptr;
    if (!try_read_ptr(this, &vtable_raw) || vtable_raw == nullptr) {
        SPDLOG_ERROR("FRHITexture vtable is null or unreadable");
        return nullptr;
    }

    auto vtable = reinterpret_cast<GetNativeResourceFn*>(vtable_raw);
    if (IsBadReadPtr(vtable, sizeof(void*))) {
        SPDLOG_ERROR("FRHITexture vtable is unreadable");
        return nullptr;
    }

    const auto rhi_module_base = get_dynamic_rhi_module_base();
    const auto vtable_module = utility::get_module_within(vtable).value_or(nullptr);
    if (rhi_module_base && vtable_module != nullptr && (uintptr_t)vtable_module != *rhi_module_base) {
        if (!g_logged_rhi_module_mismatch.exchange(true)) {
            SPDLOG_WARN("FRHITexture vtable module {:x} does not match RHI module {:x}; skipping GetNativeResource",
                (uintptr_t)vtable_module, *rhi_module_base);
        }
        return nullptr;
    }

    const auto vtable_key = reinterpret_cast<uintptr_t>(vtable);
    NativeResourceSelection selection{};
    bool have_selection = false;

    {
        std::scoped_lock lock(g_native_resource_mutex);
        const auto found = g_native_resource_cache.find(vtable_key);
        if (found != g_native_resource_cache.end()) {
            selection = found->second;
            have_selection = true;
        }
    }

    if (!have_selection) {
        auto select_vtable_index = [&](const FRHITexture* tex) -> NativeResourceSelection {
            ZoneScopedN("FRHITexture::get_native_resource select");
            NativeResourceSelection selection{};
            SPDLOG_INFO("Attempting to get vtable index for FRHITexture::GetNativeResource");

            const auto is_ue_57 = []() -> bool {
            if (const auto version = sdk::search_for_version(utility::get_executable());
                version && version->find(L"5.7") != std::wstring::npos) {
                return true;
            }

            const auto file_version = sdk::get_file_version_info();
            const auto major = HIWORD(file_version.dwFileVersionMS);
            const auto minor = LOWORD(file_version.dwFileVersionMS);

            return major == 5 && minor == 7;
            }();

            struct CandidateInfo {
                size_t index{};
                CandidateKind kind{ CandidateKind::None };
                std::optional<uintptr_t> wrapper_offset{};
                bool is_known{};
            };

            auto best_candidate = CandidateInfo{};
            int best_score = -1;

            const auto score_candidate = [](CandidateKind kind, bool is_known) -> int {
                int score = 0;
                switch (kind) {
                case CandidateKind::OutParam:
                    score = 3;
                    break;
                case CandidateKind::Direct:
                    score = 2;
                    break;
                case CandidateKind::Wrapper:
                    score = 1;
                    break;
                case CandidateKind::None:
                default:
                    score = 0;
                    break;
                }

                if (is_known) {
                    score += 1;
                }

                return score;
            };

            const auto update_best_candidate = [&](size_t index, CandidateKind kind, std::optional<uintptr_t> wrapper_offset, bool is_known) {
                const auto score = score_candidate(kind, is_known);
                if (score > best_score) {
                    best_score = score;
                    best_candidate.index = index;
                    best_candidate.kind = kind;
                    best_candidate.wrapper_offset = wrapper_offset;
                    best_candidate.is_known = is_known;
                }
            };

            const auto evaluate_candidate = [&](size_t index, void* candidate, void* out_value, void* out_direct, bool is_known) {
                if (out_direct != nullptr) {
                    update_best_candidate(index, CandidateKind::OutParam, std::nullopt, is_known);
                    return;
                }

                if (out_value != nullptr && is_d3d_resource_ptr(out_value)) {
                    update_best_candidate(index, CandidateKind::OutParam, std::nullopt, is_known);
                    return;
                }

                if (candidate != nullptr && is_d3d_resource_ptr(candidate)) {
                    update_best_candidate(index, CandidateKind::Direct, std::nullopt, is_known);
                    return;
                }

                auto wrapper_offset = find_d3d_resource_offset(out_value);
                if (!wrapper_offset) {
                    wrapper_offset = find_d3d_resource_offset(candidate);
                }

                if (wrapper_offset) {
                    update_best_candidate(index, CandidateKind::Wrapper, wrapper_offset, is_known);
                }
            };

            if (is_ue_57) {
                constexpr size_t kKnownIndex = 5;
                const auto func = vtable[kKnownIndex];

                if (func != nullptr && !IsBadReadPtr(func, 1)) {
                    uint8_t filler_data[0x100]{};
                    bool had_exception = false;
                    void* potential_resource = safe_get_native_resource(func, tex, &filler_data, &had_exception);
                    if (!had_exception) {
                        void* out_value = read_out_param_value(&filler_data, sizeof(filler_data));
                        void* out_direct = find_d3d_resource_ptr_in_buffer(&filler_data, sizeof(filler_data));
                        potential_resource = normalize_native_resource_result(potential_resource, &filler_data, sizeof(filler_data));

                        evaluate_candidate(kKnownIndex, potential_resource, out_value, out_direct, true);

                        if (best_candidate.index == kKnownIndex && best_candidate.kind != CandidateKind::None) {
                            selection.index = best_candidate.index;
                            selection.kind = best_candidate.kind;
                            selection.wrapper_offset = best_candidate.wrapper_offset;
                            SPDLOG_INFO("UE5.7: validated GetNativeResource vtable index {} ({})",
                                kKnownIndex,
                                best_candidate.kind == CandidateKind::OutParam ? "out param" :
                                best_candidate.kind == CandidateKind::Direct ? "direct" :
                                best_candidate.kind == CandidateKind::Wrapper ? "wrapper" : "none");
                            return selection;
                        }
                    } else {
                        SPDLOG_WARN("UE5.7: exception while probing fixed GetNativeResource vtable index {}, falling back to scan",
                            kKnownIndex);
                    }
                } else {
                    SPDLOG_WARN("UE5.7: GetNativeResource vtable index {} invalid; falling back to scan", kKnownIndex);
                }

                SPDLOG_WARN("UE5.7: fixed GetNativeResource vtable index did not yield a D3D resource; falling back to scan");
            }

            if (vtable_module) {
                SPDLOG_INFO(" Vtable: {:x} (rel {:x})", (uintptr_t)vtable, (uintptr_t)vtable - (uintptr_t)vtable_module);
            } else {
                SPDLOG_INFO(" Vtable: {:x} (could not detect module)", (uintptr_t)vtable);
            }

            std::unordered_set<uintptr_t> seen_functions{};

            // Start at 1 to skip over the destructor.
            // Start at 2 to skip over some weird function that also calls the destructor.
            bool reached_end = false;

            for (auto i = 2; i < 15; ++i) {
                SPDLOG_INFO(" Examining index {}", i);

                const auto func = vtable[i];
                const auto func_addr = reinterpret_cast<uintptr_t>(func);

                if (func == nullptr || seen_functions.contains(func_addr)) {
                    reached_end = true;
                    break;
                }

                if (func == nullptr || IsBadReadPtr(func, 1)) {
                    SPDLOG_ERROR("Encountered bad function pointer at index {} before finding GetNativeResource", i);
                    reached_end = true;
                    break;
                }

                seen_functions.insert(func_addr);

                // Pass in dummy data in-case the function has an out parameter
                // so we don't cause a segfault.
                uint8_t filler_data[0x100]{};

                void* potential_resource = nullptr;

                bool had_exception = false;
                potential_resource = safe_get_native_resource(func, tex, &filler_data, &had_exception);
                if (had_exception) {
                    SPDLOG_WARN("Encountered exception when calling function at index {}", i);
                    continue;
                }
                const auto out_value = read_out_param_value(&filler_data, sizeof(filler_data));
                void* out_direct = find_d3d_resource_ptr_in_buffer(&filler_data, sizeof(filler_data));
                potential_resource = normalize_native_resource_result(potential_resource, &filler_data, sizeof(filler_data));

                void* candidate_for_eval = potential_resource;
                if (candidate_for_eval != nullptr && !IsBadReadPtr(candidate_for_eval, sizeof(void*))) {
                    void* candidate_vtable = nullptr;
                    if (try_read_ptr(candidate_for_eval, &candidate_vtable) && candidate_vtable == vtable) {
                        candidate_for_eval = nullptr;
                    }
                }

                evaluate_candidate(i, candidate_for_eval, out_value, out_direct, false);

                if (potential_resource == nullptr || IsBadReadPtr(potential_resource, sizeof(void*))) {
                    continue;
                }

                const auto potential_vtable = *(void**)potential_resource;

                if (potential_vtable == nullptr || IsBadReadPtr(potential_vtable, sizeof(void*))) {
                    continue;
                }

                const auto module_within = utility::get_module_within(potential_vtable);

                if (!module_within) {
                    continue;
                }

                const auto module_path = utility::get_module_path(*module_within);

                if (!module_path) {
                    continue;
                }

                if (potential_vtable == vtable) {
                    SPDLOG_INFO(" Index {} returned a pointer with the same vtable as the FRHITexture", i);
                    continue;
                }

                // create a lowercase copy of the module path
                auto module_path_lower = std::string(*module_path);
                std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);

                SPDLOG_INFO(" Function at {} returned a pointer with a vtable in {}", i, *module_path);
                SPDLOG_INFO(" vtable: {:x} (rel {:x})", (uintptr_t)potential_vtable, (uintptr_t)potential_vtable - (uintptr_t)*module_within);

                // Standard path for semi-newer UE versions
                if (is_d3d_module(module_path_lower)) {
                    continue;
                }

                const auto returned_object = potential_resource;
                if (auto wrapper_offset = find_d3d_resource_offset(returned_object)) {
                    continue;
                }
            }

            if (best_candidate.index != 0) {
                selection.index = best_candidate.index;
                selection.kind = best_candidate.kind;
                selection.wrapper_offset = best_candidate.wrapper_offset;

                if (best_candidate.kind == CandidateKind::Wrapper && best_candidate.wrapper_offset) {
                    SPDLOG_INFO("Selected vtable index {} for FRHITexture::GetNativeResource (wrapper offset {})",
                        best_candidate.index, *best_candidate.wrapper_offset);
                } else {
                    SPDLOG_INFO("Selected vtable index {} for FRHITexture::GetNativeResource ({})",
                        best_candidate.index,
                        best_candidate.kind == CandidateKind::OutParam ? "out param" :
                        best_candidate.kind == CandidateKind::Direct ? "direct" :
                        best_candidate.kind == CandidateKind::Wrapper ? "wrapper" : "none");
                }

                return selection;
            }

            SPDLOG_ERROR("Failed to find vtable index for FRHITexture::GetNativeResource");
            return selection;
        };

        selection = select_vtable_index(this);
        std::scoped_lock lock(g_native_resource_mutex);
        g_native_resource_cache[vtable_key] = selection;
    }

    if (selection.index == 0) {
        return nullptr;
    }

    const auto func = vtable[selection.index];

    if (func == nullptr || IsBadReadPtr(func, 1)) {
        SPDLOG_ERROR("GetNativeResource vtable index {} is invalid", selection.index);
        return nullptr;
    }

    uint8_t filler_data[0x100]{};
    void* result = nullptr;

    bool had_exception = false;
    result = safe_get_native_resource(func, this, &filler_data, &had_exception);
    if (had_exception) {
        SPDLOG_ERROR("Encountered exception when calling GetNativeResource at index {}", selection.index);
        std::scoped_lock lock(g_native_resource_mutex);
        g_native_resource_cache.erase(vtable_key);
        return nullptr;
    }
    void* out_value = read_out_param_value(&filler_data, sizeof(filler_data));
    void* out_direct = find_d3d_resource_ptr_in_buffer(&filler_data, sizeof(filler_data));
    result = normalize_native_resource_result(result, &filler_data, sizeof(filler_data));

    if (out_direct != nullptr) {
        return out_direct;
    }

    if (result == nullptr) {
        return nullptr;
    }

    if (selection.kind == CandidateKind::OutParam && out_value != nullptr && is_d3d_resource_ptr(out_value)) {
        return out_value;
    }

    if (selection.kind == CandidateKind::Wrapper && selection.wrapper_offset) {
        void* wrapped = nullptr;
        if (try_read_ptr(reinterpret_cast<uint8_t*>(result) + *selection.wrapper_offset, &wrapped)
            && wrapped != nullptr
            && is_d3d_resource_ptr(wrapped)) {
            result = wrapped;
        } else {
            result = nullptr;
        }
    }

    if (result == nullptr) {
        return nullptr;
    }

    if (!is_d3d_resource_ptr(result)) {
        static std::atomic<bool> warned_invalid_resource = false;
        if (!warned_invalid_resource.exchange(true)) {
            void* result_vtable = nullptr;
            if (try_read_ptr(result, &result_vtable) && result_vtable != nullptr) {
                const auto module_within = utility::get_module_within(result_vtable);
                const auto module_path = module_within ? utility::get_module_path(*module_within) : std::optional<std::string>{};
                if (module_path) {
                    SPDLOG_ERROR("GetNativeResource returned non-D3D resource pointer; vtable {:x} ({})",
                        (uintptr_t)result_vtable, *module_path);
                } else {
                    SPDLOG_ERROR("GetNativeResource returned non-D3D resource pointer; vtable {:x}",
                        (uintptr_t)result_vtable);
                }
            } else {
                SPDLOG_ERROR("GetNativeResource returned non-D3D resource pointer");
            }
        }
        return nullptr;
    }

    return result;
}

void FRHITexture2D::set_vtable(void* vtable) {
    FRHITexture2D::s_vtable = vtable;
}

void* FRHITexture2D::get_vtable() {
    return FRHITexture2D::s_vtable;
}
