#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <limits>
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
bool try_get_d3d12_resource_desc(void* candidate, D3D12_RESOURCE_DESC& out_desc);
bool is_d3d11_texture_resource_ptr(void* candidate);
bool is_d3d12_viable_texture_resource_ptr(void* candidate);
bool is_shf_viable_texture_resource_ptr(void* candidate);
void* sanitize_shf_texture_resource_candidate(void* candidate, const char* source);
bool has_plausible_rhi_header(void* candidate);
bool has_plausible_texture_vtable(void* candidate);
bool is_executable_or_rhi_code_ptr(void* fn_ptr);
void* resolve_d3d_resource_candidate(void* candidate);
void* scan_object_for_d3d_resource(void* object, uintptr_t max_scan);
void* try_shf_native_resource_fallback(const FRHITexture* texture);
void* try_tq2_native_resource_fallback(const FRHITexture* texture);
void* try_shf_native_resource_vtable_slot(const FRHITexture* texture, size_t index, const char* source);

std::mutex g_native_resource_mutex{};
std::unordered_map<uintptr_t, NativeResourceSelection> g_native_resource_cache{};
std::atomic<bool> g_logged_rhi_module_mismatch{false};
std::atomic<uint32_t> g_shf_native_resource_index{0};
std::atomic<bool> g_shf_native_probe_failed_logged{false};
std::atomic<bool> g_shf_logged_indirect_native_resource{false};
std::atomic<uint32_t> g_shf_texture_reference_offset{0};
std::mutex g_shf_native_fallback_cache_mutex{};
std::unordered_map<uintptr_t, void*> g_shf_native_fallback_cache{};
std::mutex g_tq2_native_fallback_cache_mutex{};
std::unordered_map<uintptr_t, void*> g_tq2_native_fallback_cache{};
thread_local uint32_t g_native_resource_recursion_depth{};
// SHf crashes or stalls when probing arbitrary FRHITexture vtable slots.
// Keep probing conservative and stay near the slots observed in SHf traces.
constexpr size_t kShfPreferredNativeResourceIndex = 14;
constexpr std::array<size_t, 18> kShfNativeResourceProbeOrder{
    14, 13, 15, 12, 16, 11, 17, 10, 18, 9, 19, 8, 20, 7, 21, 6, 22, 5
};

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

        auto lowered = *path;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), ::tolower);
        return lowered.find("tq2-win64-shipping.exe") != std::string::npos;
    }();

    return cached;
}

bool should_skip_wrapper_vfunc_probe() {
    return is_shf_executable() || is_tq2_executable();
}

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

bool try_get_d3d12_resource_desc(void* candidate, D3D12_RESOURCE_DESC& out_desc) {
    if (candidate == nullptr || IsBadReadPtr(candidate, sizeof(void*))) {
        return false;
    }

    auto* unknown = static_cast<IUnknown*>(candidate);
    ID3D12Resource* resource = nullptr;
    HRESULT hr = E_FAIL;

    __try {
        hr = unknown->QueryInterface(__uuidof(ID3D12Resource), (void**)&resource);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    if (FAILED(hr) || resource == nullptr) {
        return false;
    }

    bool got_desc = false;
    __try {
        out_desc = resource->GetDesc();
        got_desc = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        got_desc = false;
    }

    resource->Release();
    return got_desc;
}

bool is_d3d11_texture_resource_ptr(void* candidate) {
    if (candidate == nullptr || IsBadReadPtr(candidate, sizeof(void*))) {
        return false;
    }

    auto* unknown = static_cast<IUnknown*>(candidate);
    ID3D11Texture2D* texture = nullptr;
    HRESULT hr = E_FAIL;

    __try {
        hr = unknown->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&texture);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    if (FAILED(hr) || texture == nullptr) {
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    bool got_desc = false;
    __try {
        texture->GetDesc(&desc);
        got_desc = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        got_desc = false;
    }

    texture->Release();

    return got_desc &&
        desc.Width > 0 &&
        desc.Height > 0 &&
        desc.ArraySize >= 1;
}

bool is_d3d12_viable_texture_resource_ptr(void* candidate) {
    D3D12_RESOURCE_DESC desc{};
    if (!try_get_d3d12_resource_desc(candidate, desc)) {
        return false;
    }

    // SHf frequently returns D3D12 buffers from fallback probing. Those are not
    // valid game/color sources for UEVR sampling and must be rejected.
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        desc.Width > 0 &&
        desc.Height > 0 &&
        desc.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        desc.Height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        desc.DepthOrArraySize >= 1 &&
        desc.DepthOrArraySize <= 16 &&
        desc.MipLevels > 0 &&
        desc.MipLevels <= 16 &&
        desc.SampleDesc.Count == 1 &&
        desc.Format != DXGI_FORMAT_UNKNOWN &&
        (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0;
}

bool is_shf_viable_texture_resource_ptr(void* candidate) {
    if (!is_d3d_resource_ptr(candidate)) {
        return false;
    }

    if (is_d3d12_viable_texture_resource_ptr(candidate)) {
        return true;
    }

    return is_d3d11_texture_resource_ptr(candidate);
}

void* sanitize_shf_texture_resource_candidate(void* candidate, const char* source) {
    if (candidate == nullptr) {
        return nullptr;
    }

    if (is_shf_viable_texture_resource_ptr(candidate)) {
        return candidate;
    }

    static std::atomic<bool> logged_once{false};
    if (!logged_once.exchange(true)) {
        D3D12_RESOURCE_DESC desc{};
        if (try_get_d3d12_resource_desc(candidate, desc)) {
            SPDLOG_INFO(
                "SHf: ignoring non-viable D3D12 native resource candidate from {} (dim={}, w={}, h={}, array={}, mips={}, sample={}, fmt={}, flags=0x{:x})",
                source != nullptr ? source : "unknown",
                (uint32_t)desc.Dimension,
                desc.Width,
                desc.Height,
                desc.DepthOrArraySize,
                desc.MipLevels,
                desc.SampleDesc.Count,
                (uint32_t)desc.Format,
                (uint32_t)desc.Flags
            );
        } else {
            SPDLOG_INFO(
                "SHf: ignoring non-viable native resource candidate from {}",
                source != nullptr ? source : "unknown"
            );
        }
    }

    return nullptr;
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

bool has_plausible_rhi_header(void* candidate) {
    if (candidate == nullptr || IsBadReadPtr(candidate, 0x10)) {
        return false;
    }

    __try {
        const auto ref_count = *(int32_t*)((uintptr_t)candidate + 0x8);
        const auto rhi_type = *(uint8_t*)((uintptr_t)candidate + 0xC);

        if (ref_count < 0 || ref_count > 0x3FFFFFFF) {
            return false;
        }

        return rhi_type >= 0x14 && rhi_type <= 0x1B;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool has_plausible_texture_vtable(void* candidate) {
    if (candidate == nullptr || IsBadReadPtr(candidate, sizeof(void*))) {
        return false;
    }

    void* candidate_vtable = nullptr;
    if (!try_read_ptr(candidate, &candidate_vtable) || candidate_vtable == nullptr || IsBadReadPtr(candidate_vtable, sizeof(void*))) {
        return false;
    }

    void* first_func = nullptr;
    if (!try_read_ptr(candidate_vtable, &first_func) || first_func == nullptr || IsBadReadPtr(first_func, sizeof(void*))) {
        return false;
    }

    const auto module_within = utility::get_module_within(first_func);
    if (!module_within) {
        return false;
    }

    if ((uintptr_t)*module_within == reinterpret_cast<uintptr_t>(utility::get_executable())) {
        return true;
    }

    if (const auto rhi_module = get_dynamic_rhi_module_base(); rhi_module &&
        (uintptr_t)*module_within == *rhi_module) {
        return true;
    }

    const auto module_path = utility::get_module_path(*module_within);
    if (!module_path) {
        return false;
    }

    auto module_path_lower = *module_path;
    std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);
    return is_d3d_module(module_path_lower);
}

bool is_executable_or_rhi_code_ptr(void* fn_ptr) {
    if (fn_ptr == nullptr || IsBadReadPtr(fn_ptr, 1)) {
        return false;
    }

    const auto module_within = utility::get_module_within(fn_ptr);
    if (!module_within) {
        return false;
    }

    const auto module_base = reinterpret_cast<uintptr_t>(*module_within);
    if (module_base == reinterpret_cast<uintptr_t>(utility::get_executable())) {
        return true;
    }

    if (const auto rhi_module = get_dynamic_rhi_module_base(); rhi_module && module_base == *rhi_module) {
        return true;
    }

    return false;
}

void* scan_object_for_d3d_resource(void* object, uintptr_t max_scan) {
    if (object == nullptr || max_scan < sizeof(void*) || IsBadReadPtr(object, sizeof(void*))) {
        return nullptr;
    }

    const auto object_ptr = reinterpret_cast<uintptr_t>(object);
    const auto scan_limit = (max_scan / sizeof(void*)) * sizeof(void*);

    for (uintptr_t offset = 0; offset < scan_limit; offset += sizeof(void*)) {
        if (object_ptr > (std::numeric_limits<uintptr_t>::max)() - offset) {
            break;
        }

        void* candidate = nullptr;
        if (!try_read_ptr((void*)(object_ptr + offset), &candidate) || candidate == nullptr) {
            continue;
        }

        if (void* resolved = resolve_d3d_resource_candidate(candidate); resolved != nullptr) {
            return resolved;
        }

        void* nested = nullptr;
        if (try_read_ptr(candidate, &nested) && nested != nullptr) {
            if (void* resolved = resolve_d3d_resource_candidate(nested); resolved != nullptr) {
                return resolved;
            }
        }
    }

    return nullptr;
}

std::optional<uintptr_t> find_d3d_resource_offset(void* returned_object) {
    if (returned_object == nullptr || IsBadReadPtr(returned_object, sizeof(void*))) {
        return std::nullopt;
    }

    for (uintptr_t offset = sizeof(void*); offset <= kMaxWrapperScan; offset += sizeof(void*)) {
        if (is_shf_executable() && offset < 0x40) {
            // SHf frequently exposes non-resource wrappers with tiny member offsets
            // (0x10/0x20/0x30). Treat those as unsafe false positives.
            continue;
        }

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

void* safe_call_resource_accessor(void* object, size_t vtable_index) {
    if (object == nullptr || IsBadReadPtr(object, sizeof(void*))) {
        return nullptr;
    }

    void* vtable_raw = nullptr;
    if (!try_read_ptr(object, &vtable_raw) || vtable_raw == nullptr) {
        return nullptr;
    }

    auto** vtable = reinterpret_cast<void**>(vtable_raw);
    if (IsBadReadPtr(vtable, (vtable_index + 1) * sizeof(void*))) {
        return nullptr;
    }

    const auto fn = reinterpret_cast<void* (__fastcall *)(void*)>(vtable[vtable_index]);
    if (fn == nullptr || IsBadReadPtr(fn, 1)) {
        return nullptr;
    }

    if (!is_executable_or_rhi_code_ptr((void*)fn)) {
        return nullptr;
    }

    if (should_skip_wrapper_vfunc_probe()) {
        // SHf/TQ2 can expose non-texture wrappers with pure-virtual entries in
        // these slots. Calling through them aborts the process (not catchable via SEH).
        static std::atomic<bool> s_logged_skip{false};
        if (!s_logged_skip.exchange(true)) {
            if (is_shf_executable()) {
                SPDLOG_INFO("SHf: skipping unsafe wrapper vfunc probing for native-resource fallback.");
            } else {
                SPDLOG_INFO("TQ2: skipping unsafe wrapper vfunc probing for native-resource fallback.");
            }
        }
        return nullptr;
    }

    __try {
        return fn(object);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void* resolve_d3d_resource_candidate(void* candidate) {
    if (candidate == nullptr) {
        return nullptr;
    }

    if (is_d3d_resource_ptr(candidate)) {
        return candidate;
    }

    std::array<void*, 3> objects{};
    size_t object_count = 0;

    const auto add_object = [&](void* object) {
        if (object == nullptr) {
            return;
        }

        for (size_t i = 0; i < object_count; ++i) {
            if (objects[i] == object) {
                return;
            }
        }

        if (object_count < objects.size()) {
            objects[object_count++] = object;
        }
    };

    const auto candidate_addr = reinterpret_cast<uintptr_t>(candidate);
    add_object(candidate);
    add_object(reinterpret_cast<void*>(candidate_addr & ~uintptr_t(1)));
    add_object(reinterpret_cast<void*>(candidate_addr & ~uintptr_t(3)));

    for (size_t i = 0; i < object_count; ++i) {
        auto* object = objects[i];
        if (object == nullptr || IsBadReadPtr(object, sizeof(void*))) {
            continue;
        }

        if (auto* resolved = safe_call_resource_accessor(object, 4); resolved != nullptr && is_d3d_resource_ptr(resolved)) {
            if (is_shf_executable() && !g_shf_logged_indirect_native_resource.exchange(true)) {
                SPDLOG_INFO("SHf: resolved native resource indirectly via object vfunc +0x20");
            }
            return resolved;
        }

        if (auto* resolved = safe_call_resource_accessor(object, 1); resolved != nullptr) {
            if (is_d3d_resource_ptr(resolved)) {
                if (is_shf_executable() && !g_shf_logged_indirect_native_resource.exchange(true)) {
                    SPDLOG_INFO("SHf: resolved native resource indirectly via object vfunc +0x08");
                }
                return resolved;
            }

            const auto wrapper_offset = find_d3d_resource_offset(resolved);
            if (wrapper_offset) {
                void* wrapped = nullptr;
                if (try_read_ptr(reinterpret_cast<uint8_t*>(resolved) + *wrapper_offset, &wrapped)
                    && wrapped != nullptr
                    && is_d3d_resource_ptr(wrapped)) {
                    if (is_shf_executable() && !g_shf_logged_indirect_native_resource.exchange(true)) {
                        SPDLOG_INFO("SHf: resolved native resource indirectly via wrapper offset {}", *wrapper_offset);
                    }
                    return wrapped;
                }
            }
        }

        const auto wrapper_offset = find_d3d_resource_offset(object);
        if (wrapper_offset) {
            void* wrapped = nullptr;
            if (try_read_ptr(reinterpret_cast<uint8_t*>(object) + *wrapper_offset, &wrapped)
                && wrapped != nullptr
                && is_d3d_resource_ptr(wrapped)) {
                if (is_shf_executable() && !g_shf_logged_indirect_native_resource.exchange(true)) {
                    SPDLOG_INFO("SHf: resolved native resource via direct wrapper offset {}", *wrapper_offset);
                }
                return wrapped;
            }
        }
    }

    return nullptr;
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

        if (candidate == nullptr) {
            continue;
        }

        if (auto* resolved = resolve_d3d_resource_candidate(candidate); resolved != nullptr) {
            return resolved;
        }
    }

    return nullptr;
}

void* try_shf_native_resource_vtable_slot(const FRHITexture* texture, size_t index, const char* source) {
    if (texture == nullptr || IsBadReadPtr(texture, sizeof(void*))) {
        return nullptr;
    }

    void* vtable_raw = nullptr;
    if (!try_read_ptr(texture, &vtable_raw) || vtable_raw == nullptr) {
        return nullptr;
    }

    auto* vtable = reinterpret_cast<GetNativeResourceFn*>(vtable_raw);
    if (IsBadReadPtr(vtable, (index + 1) * sizeof(void*))) {
        return nullptr;
    }

    const auto fn = vtable[index];
    if (fn == nullptr || !is_executable_or_rhi_code_ptr((void*)fn)) {
        return nullptr;
    }

    alignas(void*) uint8_t out_storage[0x60]{};
    bool had_exception = false;

    void* result = safe_get_native_resource(fn, texture, out_storage, &had_exception);
    if (had_exception) {
        return nullptr;
    }

    result = normalize_native_resource_result(result, out_storage, sizeof(out_storage));

    if (result == nullptr) {
        result = read_out_param_value(out_storage, sizeof(out_storage));
    }

    if (result == nullptr) {
        result = find_d3d_resource_ptr_in_buffer(out_storage, sizeof(out_storage));
    }

    return sanitize_shf_texture_resource_candidate(result, source);
}

void* try_shf_native_resource_fallback(const FRHITexture* texture) {
    if (!is_shf_executable() || texture == nullptr) {
        return nullptr;
    }

    static std::atomic<bool> s_logged_direct_fallback{false};
    static std::atomic<bool> s_logged_vfunc_path{false};
    static std::atomic<uint32_t> s_last_logged_ref_offset{0};
    static std::atomic<bool> s_logged_texture_object_scan{false};
    static std::atomic<bool> s_logged_conservative_scan_mode{false};

    const auto texture_ptr = reinterpret_cast<uintptr_t>(texture);
    if (texture_ptr < 0x10000 || IsBadReadPtr((void*)texture_ptr, sizeof(void*))) {
        return nullptr;
    }

    {
        std::scoped_lock lock(g_shf_native_fallback_cache_mutex);
        const auto it = g_shf_native_fallback_cache.find(texture_ptr);
        if (it != g_shf_native_fallback_cache.end()) {
            if (it->second != nullptr && is_shf_viable_texture_resource_ptr(it->second)) {
                return it->second;
            }

            g_shf_native_fallback_cache.erase(it);
        }
    }

    const auto cached_index = g_shf_native_resource_index.load();

    if (cached_index > 0) {
        if (void* resolved = try_shf_native_resource_vtable_slot(
                texture,
                cached_index,
                "cached GetNativeResource vtable index");
            resolved != nullptr) {
            if (!s_logged_vfunc_path.exchange(true)) {
                SPDLOG_INFO("SHf: resolved native resource via GetNativeResource vtable index {}", cached_index);
            }

            std::scoped_lock lock(g_shf_native_fallback_cache_mutex);
            g_shf_native_fallback_cache[texture_ptr] = resolved;
            return resolved;
        }
    }

    for (const auto probe_index : kShfNativeResourceProbeOrder) {
        if (cached_index == probe_index) {
            continue;
        }

        if (void* resolved = try_shf_native_resource_vtable_slot(
                texture,
                probe_index,
                "preferred GetNativeResource vtable index");
            resolved != nullptr) {
            g_shf_native_resource_index.store((uint32_t)probe_index);
            if (!s_logged_vfunc_path.exchange(true)) {
                SPDLOG_INFO("SHf: resolved native resource via preferred GetNativeResource vtable index {}", probe_index);
            }

            std::scoped_lock lock(g_shf_native_fallback_cache_mutex);
            g_shf_native_fallback_cache[texture_ptr] = resolved;
            return resolved;
        }
    }

    if (void* resolved = sanitize_shf_texture_resource_candidate(
            resolve_d3d_resource_candidate((void*)texture),
            "direct FRHITexture fallback");
        resolved != nullptr) {
        if (!s_logged_direct_fallback.exchange(true)) {
            SPDLOG_INFO("SHf: resolved native resource via direct FRHITexture fallback");
        }

        std::scoped_lock lock(g_shf_native_fallback_cache_mutex);
        g_shf_native_fallback_cache[texture_ptr] = resolved;
        return resolved;
    }

    if (void* resolved = sanitize_shf_texture_resource_candidate(
            scan_object_for_d3d_resource((void*)texture, 0x200),
            "FRHITexture field scan");
        resolved != nullptr) {
        if (!s_logged_texture_object_scan.exchange(true)) {
            SPDLOG_INFO("SHf: resolved native resource by scanning FRHITexture object fields");
        }

        std::scoped_lock lock(g_shf_native_fallback_cache_mutex);
        g_shf_native_fallback_cache[texture_ptr] = resolved;
        return resolved;
    }

    std::array<uint32_t, 12> probe_offsets{
        0x60, 0x58, 0x68, 0x70, 0x50, 0x48, 0x40, 0x78, 0x80, 0x88, 0x38, 0x30
    };

    const auto cached_offset = g_shf_texture_reference_offset.load();
    if (cached_offset != 0) {
        probe_offsets[0] = cached_offset;
    }

    for (const auto offset : probe_offsets) {
        if (offset == 0 || texture_ptr > (std::numeric_limits<uintptr_t>::max)() - offset) {
            continue;
        }

        void* candidate = nullptr;
        if (!try_read_ptr((void*)(texture_ptr + offset), &candidate) || candidate == nullptr || candidate == texture) {
            continue;
        }

        if (!has_plausible_rhi_header(candidate) || !has_plausible_texture_vtable(candidate)) {
            continue;
        }

        if (void* resolved = sanitize_shf_texture_resource_candidate(
                resolve_d3d_resource_candidate(candidate),
                "reference offset");
            resolved != nullptr) {
            g_shf_texture_reference_offset.store(offset);
            if (s_last_logged_ref_offset.load() != offset) {
                s_last_logged_ref_offset.store(offset);
                SPDLOG_INFO("SHf: resolved native resource via reference offset 0x{:x}", offset);
            }

            std::scoped_lock lock(g_shf_native_fallback_cache_mutex);
            g_shf_native_fallback_cache[texture_ptr] = resolved;
            return resolved;
        }
    }

    if (!s_logged_conservative_scan_mode.exchange(true)) {
        SPDLOG_INFO("SHf: native-resource fallback running in conservative mode (extended wrapper/recursive scans disabled)");
    }

    static std::atomic<uint64_t> s_last_fail_log_ms{0};
    const auto now_ms = GetTickCount64();
    const auto last_fail_log_ms = s_last_fail_log_ms.load();
    if (last_fail_log_ms == 0 || (now_ms - last_fail_log_ms) >= 2000) {
        SPDLOG_WARN("SHf: native-resource fallback failed for texture {:x}", texture_ptr);
        s_last_fail_log_ms.store(now_ms);
    }

    return nullptr;
}

void* try_tq2_native_resource_fallback(const FRHITexture* texture) {
    if (!is_tq2_executable() || texture == nullptr) {
        return nullptr;
    }

    static std::atomic<bool> s_logged_direct_fallback{false};
    static std::atomic<bool> s_logged_field_scan{false};
    static std::atomic<uint32_t> s_last_logged_ref_offset{0};
    static std::atomic<uint64_t> s_last_fail_log_ms{0};

    const auto texture_ptr = reinterpret_cast<uintptr_t>(texture);
    if (texture_ptr < 0x10000 || IsBadReadPtr((void*)texture_ptr, sizeof(void*))) {
        return nullptr;
    }

    auto cache_and_return = [&](void* resolved) -> void* {
        if (resolved == nullptr || !is_d3d_resource_ptr(resolved)) {
            return nullptr;
        }

        if (!is_d3d12_viable_texture_resource_ptr(resolved) && !is_d3d11_texture_resource_ptr(resolved)) {
            return nullptr;
        }

        std::scoped_lock lock(g_tq2_native_fallback_cache_mutex);
        g_tq2_native_fallback_cache[texture_ptr] = resolved;
        return resolved;
    };

    {
        std::scoped_lock lock(g_tq2_native_fallback_cache_mutex);
        const auto it = g_tq2_native_fallback_cache.find(texture_ptr);
        if (it != g_tq2_native_fallback_cache.end()) {
            if (it->second != nullptr && is_d3d_resource_ptr(it->second)) {
                if (is_d3d12_viable_texture_resource_ptr(it->second) || is_d3d11_texture_resource_ptr(it->second)) {
                    return it->second;
                }
            }

            g_tq2_native_fallback_cache.erase(it);
        }
    }

    if (void* resolved = cache_and_return(resolve_d3d_resource_candidate((void*)texture)); resolved != nullptr) {
        if (!s_logged_direct_fallback.exchange(true)) {
            SPDLOG_INFO("TQ2: resolved native resource via direct FRHITexture fallback");
        }
        return resolved;
    }

    if (void* resolved = cache_and_return(scan_object_for_d3d_resource((void*)texture, 0x280)); resolved != nullptr) {
        if (!s_logged_field_scan.exchange(true)) {
            SPDLOG_INFO("TQ2: resolved native resource by scanning FRHITexture object fields");
        }
        return resolved;
    }

    constexpr std::array<uint32_t, 18> probe_offsets{
        0x60, 0x58, 0x68, 0x70, 0x50, 0x48, 0x40, 0x78, 0x80,
        0x88, 0x30, 0x38, 0x90, 0x98, 0xA0, 0xA8, 0x20, 0x28
    };

    for (const auto offset : probe_offsets) {
        if (texture_ptr > (std::numeric_limits<uintptr_t>::max)() - offset) {
            continue;
        }

        void* candidate = nullptr;
        if (!try_read_ptr((void*)(texture_ptr + offset), &candidate) || candidate == nullptr || candidate == texture) {
            continue;
        }

        if (void* resolved = cache_and_return(resolve_d3d_resource_candidate(candidate)); resolved != nullptr) {
            if (s_last_logged_ref_offset.load() != offset) {
                s_last_logged_ref_offset.store(offset);
                SPDLOG_INFO("TQ2: resolved native resource via reference offset 0x{:x}", offset);
            }
            return resolved;
        }

        if (void* resolved = cache_and_return(scan_object_for_d3d_resource(candidate, 0x180)); resolved != nullptr) {
            if (s_last_logged_ref_offset.load() != offset) {
                s_last_logged_ref_offset.store(offset);
                SPDLOG_INFO("TQ2: resolved native resource via nested reference scan at offset 0x{:x}", offset);
            }
            return resolved;
        }
    }

    const auto now_ms = GetTickCount64();
    const auto last_fail_log_ms = s_last_fail_log_ms.load();
    if (last_fail_log_ms == 0 || (now_ms - last_fail_log_ms) >= 2000) {
        SPDLOG_WARN("TQ2: native-resource fallback could not resolve D3D resource for FRHITexture {:x}", texture_ptr);
        s_last_fail_log_ms.store(now_ms);
    }

    return nullptr;
}
}

// Resolve FRHITexture::GetNativeResource across UE5.7 variants.
// Some games return a wrapper object and some keep the native resource at different vtable slots.
void* FRHITexture::get_native_resource() const {
    ZoneScopedN("FRHITexture::get_native_resource");

    struct RecursionScope {
        RecursionScope() {
            ++g_native_resource_recursion_depth;
        }

        ~RecursionScope() {
            if (g_native_resource_recursion_depth > 0) {
                --g_native_resource_recursion_depth;
            }
        }
    } recursion_scope{};

    if (g_native_resource_recursion_depth > 5) {
        return nullptr;
    }

    // SHf is extremely sensitive to calling arbitrary FRHITexture virtuals while
    // probing for GetNativeResource. Stay on the non-invasive fallback path only.
    if (is_shf_executable()) {
        static std::once_flag s_shf_fallback_only_log_once{};
        std::call_once(s_shf_fallback_only_log_once, []() {
            SPDLOG_INFO("SHf: using fallback-only FRHITexture::GetNativeResource path.");
        });

        if (void* fallback = try_shf_native_resource_fallback(this); fallback != nullptr) {
            return fallback;
        }

        return nullptr;
    }

    if (is_tq2_executable()) {
        static std::once_flag s_tq2_fallback_only_log_once{};
        std::call_once(s_tq2_fallback_only_log_once, []() {
            SPDLOG_INFO("TQ2: using fallback-only FRHITexture::GetNativeResource path.");
        });

        if (void* fallback = try_tq2_native_resource_fallback(this); fallback != nullptr) {
            return fallback;
        }

        return nullptr;
    }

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
        bool allow_mismatch = false;

        if ((uintptr_t)vtable_module == reinterpret_cast<uintptr_t>(utility::get_executable())) {
            allow_mismatch = true;
        } else if (const auto module_path = utility::get_module_path(vtable_module); module_path) {
            auto module_path_lower = *module_path;
            std::transform(module_path_lower.begin(), module_path_lower.end(), module_path_lower.begin(), ::tolower);
            allow_mismatch = is_d3d_module(module_path_lower);
        }

        if (!allow_mismatch) {
            if (!g_logged_rhi_module_mismatch.exchange(true)) {
                SPDLOG_WARN("FRHITexture vtable module {:x} does not match RHI module {:x}; skipping GetNativeResource",
                    (uintptr_t)vtable_module, *rhi_module_base);
            }
            return nullptr;
        }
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
            const bool is_shf = is_shf_executable();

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

                if (out_value != nullptr && resolve_d3d_resource_candidate(out_value) != nullptr) {
                    update_best_candidate(index, CandidateKind::OutParam, std::nullopt, is_known);
                    return;
                }

                if (candidate != nullptr && resolve_d3d_resource_candidate(candidate) != nullptr) {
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

            const auto probe_index = [&](size_t i, bool is_known, uint32_t* exception_count = nullptr) -> bool {
                const auto func = vtable[i];
                const auto func_addr = reinterpret_cast<uintptr_t>(func);

                if (func == nullptr || func_addr == 0 || IsBadReadPtr(func, 1)) {
                    return false;
                }

                uint8_t filler_data[0x100]{};
                bool had_exception = false;
                void* potential_resource = safe_get_native_resource(func, tex, &filler_data, &had_exception);

                if (had_exception) {
                    if (exception_count != nullptr) {
                        ++(*exception_count);
                    }
                    return false;
                }

                const auto out_value = read_out_param_value(&filler_data, sizeof(filler_data));
                const auto out_direct = find_d3d_resource_ptr_in_buffer(&filler_data, sizeof(filler_data));
                potential_resource = normalize_native_resource_result(potential_resource, &filler_data, sizeof(filler_data));

                void* candidate_for_eval = potential_resource;
                if (candidate_for_eval != nullptr && !IsBadReadPtr(candidate_for_eval, sizeof(void*))) {
                    void* candidate_vtable = nullptr;
                    if (try_read_ptr(candidate_for_eval, &candidate_vtable) && candidate_vtable == vtable) {
                        candidate_for_eval = nullptr;
                    }
                }

                const auto score_before = best_score;
                evaluate_candidate(i, candidate_for_eval, out_value, out_direct, is_known);
                return best_score > score_before;
            };

            const auto finalize_selection = [&]() -> NativeResourceSelection {
                if (best_candidate.index == 0) {
                    if (is_shf && !g_shf_native_probe_failed_logged.exchange(true)) {
                        SPDLOG_WARN("SHf: failed to resolve FRHITexture::GetNativeResource index.");
                    }
                    return selection;
                }

                selection.index = best_candidate.index;
                selection.kind = best_candidate.kind;
                selection.wrapper_offset = best_candidate.wrapper_offset;

                if (is_shf) {
                    g_shf_native_resource_index.store((uint32_t)best_candidate.index);
                    g_shf_native_probe_failed_logged.store(false);
                }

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
            };

            if (is_ue_57) {
                constexpr size_t kKnownIndex = 5;
                if (probe_index(kKnownIndex, true) && best_candidate.index == kKnownIndex && best_candidate.kind != CandidateKind::None) {
                    return finalize_selection();
                }
            }

            if (is_shf) {
                const auto fixed_index = g_shf_native_resource_index.load();
                if (fixed_index >= 2 && fixed_index < 64) {
                    if (probe_index(fixed_index, true) && best_candidate.kind != CandidateKind::None) {
                        return finalize_selection();
                    }
                }

                if (fixed_index != kShfPreferredNativeResourceIndex) {
                    if (probe_index(kShfPreferredNativeResourceIndex, true) && best_candidate.kind != CandidateKind::None) {
                        return finalize_selection();
                    }
                }

                for (const auto idx : kShfNativeResourceProbeOrder) {
                    if (idx == fixed_index || idx == kShfPreferredNativeResourceIndex) {
                        continue;
                    }

                    probe_index(idx, true);
                }

                if (best_candidate.kind != CandidateKind::None) {
                    return finalize_selection();
                }

                if (!g_shf_native_probe_failed_logged.exchange(true)) {
                    SPDLOG_WARN("SHf: conservative GetNativeResource probing found no valid candidate; using fallback path.");
                }

                return selection;
            }

            std::unordered_set<uintptr_t> seen_functions{};
            uint32_t exception_count = 0;

            const size_t scan_begin = 2;
            const size_t scan_end = is_shf ? 64 : 15;

            for (auto i = scan_begin; i < scan_end; ++i) {
                const auto func = vtable[i];
                const auto func_addr = reinterpret_cast<uintptr_t>(func);

                if (func == nullptr || seen_functions.contains(func_addr)) {
                    continue;
                }

                if (func == nullptr || IsBadReadPtr(func, 1)) {
                    continue;
                }

                seen_functions.insert(func_addr);
                probe_index(i, false, &exception_count);
            }

            if (best_candidate.index != 0) {
                return finalize_selection();
            }

            if (!is_shf) {
                SPDLOG_ERROR("Failed to find vtable index for FRHITexture::GetNativeResource");
            } else if (!g_shf_native_probe_failed_logged.exchange(true)) {
                if (exception_count > 0) {
                    SPDLOG_WARN("SHf: GetNativeResource probing saw {} exceptions and no valid D3D candidate.", exception_count);
                } else {
                    SPDLOG_WARN("SHf: GetNativeResource probing found no valid D3D candidate.");
                }
            }

            return selection;
        };

        selection = select_vtable_index(this);
        if (selection.index != 0) {
            std::scoped_lock lock(g_native_resource_mutex);
            g_native_resource_cache[vtable_key] = selection;
        }
    }

    if (selection.index == 0) {
        if (is_shf_executable()) {
            if (void* fallback = try_shf_native_resource_fallback(this); fallback != nullptr) {
                return fallback;
            }
            g_shf_native_resource_index.store(0);
        }
        return nullptr;
    }

    const auto func = vtable[selection.index];

    if (func == nullptr || IsBadReadPtr(func, 1)) {
        SPDLOG_ERROR("GetNativeResource vtable index {} is invalid", selection.index);
        std::scoped_lock lock(g_native_resource_mutex);
        g_native_resource_cache.erase(vtable_key);
        return nullptr;
    }

    const bool is_shf = is_shf_executable();

    uint8_t filler_data[0x100]{};
    void* result = nullptr;

    bool had_exception = false;
    result = safe_get_native_resource(func, this, &filler_data, &had_exception);
    if (had_exception) {
        SPDLOG_ERROR("Encountered exception when calling GetNativeResource at index {}", selection.index);

        std::scoped_lock lock(g_native_resource_mutex);
        g_native_resource_cache.erase(vtable_key);
        if (is_shf && g_shf_native_resource_index.load() == selection.index) {
            g_shf_native_resource_index.store(0);
        }

        return nullptr;
    }
    const auto resolve_from_outputs = [&](const NativeResourceSelection& active_selection, void* call_result, void* call_out_value, void* call_out_direct) -> void* {
        if (call_out_direct != nullptr) {
            if (auto* resolved = resolve_d3d_resource_candidate(call_out_direct); resolved != nullptr) {
                return resolved;
            }
        }

        if (active_selection.kind == CandidateKind::OutParam
            && call_out_value != nullptr
            && resolve_d3d_resource_candidate(call_out_value) != nullptr) {
            return resolve_d3d_resource_candidate(call_out_value);
        }

        if (call_result == nullptr && call_out_value != nullptr) {
            if (auto* resolved = resolve_d3d_resource_candidate(call_out_value); resolved != nullptr) {
                return resolved;
            }
        }

        if (call_result == nullptr) {
            return nullptr;
        }

        void* resolved = resolve_d3d_resource_candidate(call_result);
        if (resolved != nullptr) {
            return resolved;
        }

        resolved = call_result;

        if (active_selection.kind == CandidateKind::Wrapper) {
            auto wrapper_offset = active_selection.wrapper_offset;
            if (!wrapper_offset) {
                wrapper_offset = find_d3d_resource_offset(resolved);
            }

            if (wrapper_offset) {
                void* wrapped = nullptr;
                if (try_read_ptr(reinterpret_cast<uint8_t*>(resolved) + *wrapper_offset, &wrapped)
                    && wrapped != nullptr
                    && is_d3d_resource_ptr(wrapped)) {
                    resolved = wrapped;
                } else {
                    resolved = nullptr;
                }
            } else {
                resolved = nullptr;
            }
        }

        if (resolved == nullptr || resolve_d3d_resource_candidate(resolved) == nullptr) {
            return nullptr;
        }

        return resolve_d3d_resource_candidate(resolved);
    };

    const auto classify_from_outputs = [&](size_t index, void* call_result, void* call_out_value, void* call_out_direct) -> std::optional<NativeResourceSelection> {
        NativeResourceSelection candidate{};
        candidate.index = index;

        if (call_out_direct != nullptr && resolve_d3d_resource_candidate(call_out_direct) != nullptr) {
            candidate.kind = CandidateKind::OutParam;
            return candidate;
        }

        if (call_out_value != nullptr && resolve_d3d_resource_candidate(call_out_value) != nullptr) {
            candidate.kind = CandidateKind::OutParam;
            return candidate;
        }

        if (call_result != nullptr && resolve_d3d_resource_candidate(call_result) != nullptr) {
            candidate.kind = CandidateKind::Direct;
            return candidate;
        }

        auto wrapper_offset = find_d3d_resource_offset(call_out_value);
        if (!wrapper_offset) {
            wrapper_offset = find_d3d_resource_offset(call_result);
        }

        if (!wrapper_offset) {
            return std::nullopt;
        }

        candidate.kind = CandidateKind::Wrapper;
        candidate.wrapper_offset = wrapper_offset;
        return candidate;
    };

    void* out_value = read_out_param_value(&filler_data, sizeof(filler_data));
    void* out_direct = find_d3d_resource_ptr_in_buffer(&filler_data, sizeof(filler_data));
    result = normalize_native_resource_result(result, &filler_data, sizeof(filler_data));

    void* resolved_result = resolve_from_outputs(selection, result, out_value, out_direct);
    if (resolved_result != nullptr) {
        return resolved_result;
    }

    if (is_shf) {
        const auto try_fallback_index = [&](size_t idx) -> void* {
            if (idx == selection.index) {
                return nullptr;
            }

            const auto fallback_func = vtable[idx];
            if (fallback_func == nullptr || IsBadReadPtr(fallback_func, 1)) {
                return nullptr;
            }

            uint8_t fallback_data[0x100]{};
            bool fallback_had_exception = false;
            void* fallback_result = safe_get_native_resource(fallback_func, this, &fallback_data, &fallback_had_exception);
            if (fallback_had_exception) {
                return nullptr;
            }

            void* fallback_out_value = read_out_param_value(&fallback_data, sizeof(fallback_data));
            void* fallback_out_direct = find_d3d_resource_ptr_in_buffer(&fallback_data, sizeof(fallback_data));
            fallback_result = normalize_native_resource_result(fallback_result, &fallback_data, sizeof(fallback_data));

            const auto fallback_selection = classify_from_outputs(idx, fallback_result, fallback_out_value, fallback_out_direct);
            if (!fallback_selection) {
                return nullptr;
            }

            void* fallback_resolved = resolve_from_outputs(*fallback_selection, fallback_result, fallback_out_value, fallback_out_direct);
            if (fallback_resolved == nullptr) {
                return nullptr;
            }

            {
                std::scoped_lock lock(g_native_resource_mutex);
                g_native_resource_cache[vtable_key] = *fallback_selection;
            }

            g_shf_native_resource_index.store(static_cast<uint32_t>(idx));
            g_shf_native_probe_failed_logged.store(false);

            if (fallback_selection->kind == CandidateKind::Wrapper && fallback_selection->wrapper_offset) {
                SPDLOG_INFO("SHf: switched GetNativeResource vtable index to {} (wrapper offset {})", idx, *fallback_selection->wrapper_offset);
            } else {
                SPDLOG_INFO("SHf: switched GetNativeResource vtable index to {}", idx);
            }

            return fallback_resolved;
        };

        for (const auto idx : kShfNativeResourceProbeOrder) {
            if (void* resolved = try_fallback_index(idx); resolved != nullptr) {
                return resolved;
            }
        }
    }

    if (is_shf) {
        if (void* fallback = try_shf_native_resource_fallback(this); fallback != nullptr) {
            return fallback;
        }
    }

    if (result != nullptr && !is_d3d_resource_ptr(result)) {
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
    }

    return nullptr;
}

void FRHITexture2D::set_vtable(void* vtable) {
    FRHITexture2D::s_vtable = vtable;
}

void* FRHITexture2D::get_vtable() {
    return FRHITexture2D::s_vtable;
}
