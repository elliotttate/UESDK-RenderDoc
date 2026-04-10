#include <regex>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>

#include <utility/Scan.hpp>
#include <utility/Module.hpp>
#include <utility/Emulation.hpp>

#include <spdlog/spdlog.h>

#include <bdshemu.h>
#include <nlohmann/json.hpp>
#include <shlobj.h>

#include "Utility.hpp"

namespace sdk {
namespace {
using json = nlohmann::json;
namespace fs = std::filesystem;

struct ModuleFingerprint {
    std::string path{};
    uint64_t file_size{};
    uint64_t write_time{};
    uint32_t image_size{};
    uint32_t time_date_stamp{};
    uint32_t version_ms{};
    uint32_t version_ls{};
    std::string engine_version{};
};

struct DiscoveryCacheState {
    std::mutex mutex{};
    bool loaded{false};
    json document{};
};

DiscoveryCacheState g_discovery_cache{};

struct VFuncPatternCacheKey {
    uintptr_t addr{};
    std::string pattern{};

    auto operator<=>(const VFuncPatternCacheKey&) const = default;
};

struct VFuncPatternCacheKeyHash {
    size_t operator()(const VFuncPatternCacheKey& key) const {
        size_t hash = std::hash<uintptr_t>{}(key.addr);
        hash ^= std::hash<std::string>{}(key.pattern) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
        return hash;
    }
};

std::mutex g_vfunc_pattern_cache_mutex{};
std::unordered_map<VFuncPatternCacheKey, bool, VFuncPatternCacheKeyHash> g_vfunc_pattern_cache{};

std::string narrow_wstring(std::wstring_view value) {
    if (value.empty()) {
        return {};
    }

    const auto required = WideCharToMultiByte(CP_UTF8, 0, value.data(), (int)value.size(), nullptr, 0, nullptr, nullptr);

    if (required <= 0) {
        return {};
    }

    std::string result(required, '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), (int)value.size(), result.data(), required, nullptr, nullptr);
    return result;
}

fs::path get_discovery_cache_path() {
    wchar_t app_data_path[MAX_PATH]{};
    SHGetSpecialFolderPathW(0, app_data_path, CSIDL_APPDATA, false);

    const auto exe_path = utility::get_module_pathw(utility::get_executable());
    const auto exe_name = exe_path ? fs::path(*exe_path).stem().string() : "UnknownGame";
    const auto cache_dir = fs::path(app_data_path) / "UnrealVRMod" / exe_name / "cache";

    std::error_code ec{};
    fs::create_directories(cache_dir, ec);

    return cache_dir / "sdk_discovery.json";
}

std::optional<ModuleFingerprint> fingerprint_module(HMODULE module) {
    if (module == nullptr) {
        return std::nullopt;
    }

    const auto module_path = utility::get_module_pathw(module);

    if (!module_path) {
        return std::nullopt;
    }

    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);

    if (IsBadReadPtr(dos, sizeof(IMAGE_DOS_HEADER)) || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return std::nullopt;
    }

    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>((uintptr_t)module + dos->e_lfanew);

    if (IsBadReadPtr(nt, sizeof(IMAGE_NT_HEADERS64)) || nt->Signature != IMAGE_NT_SIGNATURE) {
        return std::nullopt;
    }

    ModuleFingerprint fp{};
    fp.path = narrow_wstring(*module_path);
    fp.image_size = nt->OptionalHeader.SizeOfImage;
    fp.time_date_stamp = nt->FileHeader.TimeDateStamp;

    std::error_code ec{};
    fp.file_size = fs::file_size(*module_path, ec);

    if (ec) {
        fp.file_size = 0;
    }

    ec.clear();
    const auto last_write = fs::last_write_time(*module_path, ec);

    if (!ec) {
        fp.write_time = static_cast<uint64_t>(last_write.time_since_epoch().count());
    }

    const auto file_version_size = GetFileVersionInfoSizeW(module_path->c_str(), nullptr);

    if (file_version_size > 0) {
        std::vector<uint8_t> file_version_data(file_version_size);

        if (GetFileVersionInfoW(module_path->c_str(), 0, file_version_size, file_version_data.data())) {
            UINT size{};
            VS_FIXEDFILEINFO* fixed_file_info{};

            if (VerQueryValueW(file_version_data.data(), L"\\", reinterpret_cast<LPVOID*>(&fixed_file_info), &size) && fixed_file_info != nullptr) {
                fp.version_ms = fixed_file_info->dwFileVersionMS;
                fp.version_ls = fixed_file_info->dwFileVersionLS;
            }
        }
    }

    if (const auto version = sdk::search_for_version(module); version) {
        fp.engine_version = narrow_wstring(*version);
    }

    return fp;
}

json fingerprint_to_json(const ModuleFingerprint& fp) {
    return json{
        {"path", fp.path},
        {"file_size", fp.file_size},
        {"write_time", fp.write_time},
        {"image_size", fp.image_size},
        {"time_date_stamp", fp.time_date_stamp},
        {"version_ms", fp.version_ms},
        {"version_ls", fp.version_ls},
        {"engine_version", fp.engine_version}
    };
}

bool fingerprint_matches(const json& j, const ModuleFingerprint& fp) {
    return j.value("path", std::string{}) == fp.path &&
           j.value("file_size", uint64_t{}) == fp.file_size &&
           j.value("write_time", uint64_t{}) == fp.write_time &&
           j.value("image_size", uint32_t{}) == fp.image_size &&
           j.value("time_date_stamp", uint32_t{}) == fp.time_date_stamp &&
           j.value("version_ms", uint32_t{}) == fp.version_ms &&
           j.value("version_ls", uint32_t{}) == fp.version_ls &&
           j.value("engine_version", std::string{}) == fp.engine_version;
}

void ensure_discovery_cache_loaded(DiscoveryCacheState& state) {
    if (state.loaded) {
        return;
    }

    state.loaded = true;
    state.document = json{{"schema_version", 1}, {"entries", json::object()}};

    const auto path = get_discovery_cache_path();

    if (!fs::exists(path)) {
        return;
    }

    try {
        std::ifstream input{path};

        if (input.good()) {
            state.document = json::parse(input, nullptr, true, true);
        }

        if (!state.document.is_object()) {
            state.document = json{{"schema_version", 1}, {"entries", json::object()}};
        }

        if (!state.document.contains("entries") || !state.document["entries"].is_object()) {
            state.document["entries"] = json::object();
        }
    } catch (const std::exception& e) {
        SPDLOG_WARN("[DiscoveryCache] Failed to load cache file: {}", e.what());
        state.document = json{{"schema_version", 1}, {"entries", json::object()}};
    } catch (...) {
        SPDLOG_WARN("[DiscoveryCache] Failed to load cache file");
        state.document = json{{"schema_version", 1}, {"entries", json::object()}};
    }
}

void save_discovery_cache_locked(const DiscoveryCacheState& state) {
    const auto path = get_discovery_cache_path();
    std::ofstream output{path, std::ios::binary | std::ios::trunc};
    output << state.document.dump(2);
}
}

bool is_vfunc_pattern(uintptr_t addr, std::string_view pattern) {
    const auto pattern_key = std::string{pattern};
    const auto cache_key = VFuncPatternCacheKey{addr, pattern_key};

    {
        std::scoped_lock _{g_vfunc_pattern_cache_mutex};

        if (const auto it = g_vfunc_pattern_cache.find(cache_key); it != g_vfunc_pattern_cache.end()) {
            return it->second;
        }
    }

    if (utility::scan(addr, 100, pattern.data()).value_or(0) == addr) {
        std::scoped_lock _{g_vfunc_pattern_cache_mutex};
        g_vfunc_pattern_cache.emplace(cache_key, true);
        return true;
    }

    // In some very rare cases, there can be obfuscation that makes the above scan fail.
    // One such form of obfuscation is multiple jmps and/or calls to reach the real function.
    // We can use emulation to find the real function.
    const auto module_within = utility::get_module_within(addr);

    if (!module_within) {
        SPDLOG_ERROR("Cannot perform emulation, module not found to create pseudo shellcode");
        std::scoped_lock _{g_vfunc_pattern_cache_mutex};
        g_vfunc_pattern_cache.emplace(cache_key, false);
        return false;
    }

    SPDLOG_INFO("Performing emulation to find real function...");

    utility::ShemuContext ctx{ *module_within };

    ctx.ctx->Registers.RegRip = addr;
    bool prev_was_branch = true;

    do {
        prev_was_branch = ctx.ctx->InstructionsCount == 0 || ctx.ctx->Instruction.BranchInfo.IsBranch;

        if (prev_was_branch) {
            SPDLOG_INFO("Branch!");
        }

        SPDLOG_INFO("Emulating at {:x}", ctx.ctx->Registers.RegRip);

        if (prev_was_branch && !IsBadReadPtr((void*)ctx.ctx->Registers.RegRip, 4)) {
            if (utility::scan(ctx.ctx->Registers.RegRip, 100, pattern.data()).value_or(0) == ctx.ctx->Registers.RegRip) {
                SPDLOG_INFO("Encountered true vfunc at {:x}", ctx.ctx->Registers.RegRip);
                std::scoped_lock _{g_vfunc_pattern_cache_mutex};
                g_vfunc_pattern_cache.emplace(cache_key, true);
                return true;
            }
        }
    } while(ctx.emulate() == SHEMU_SUCCESS && ctx.ctx->InstructionsCount < 50);

    SPDLOG_ERROR("Failed to find true vfunc at {:x}, reason {}", addr, ctx.status);
    std::scoped_lock _{g_vfunc_pattern_cache_mutex};
    g_vfunc_pattern_cache.emplace(cache_key, false);
    return false;
};

VS_FIXEDFILEINFO get_file_version_info() {
    try {
        const auto full_path = utility::get_module_pathw(utility::get_executable());

        if (!full_path) {
            SPDLOG_ERROR("Failed to get executable path");
            return {};
        }

        const auto file_version_size = GetFileVersionInfoSizeW(full_path->c_str(), nullptr);

        if (file_version_size == 0) {
            SPDLOG_ERROR("Failed to get file version info size");
            return {};
        }

        std::vector<uint8_t> file_version_data(file_version_size);
        GetFileVersionInfoW(full_path->c_str(), 0, file_version_size, file_version_data.data());

        UINT size{};
        VS_FIXEDFILEINFO* fixed_file_info{};

        if (VerQueryValueA(file_version_data.data(), "\\", (LPVOID*)&fixed_file_info, &size) && fixed_file_info != nullptr) {
            SPDLOG_INFO("MS: {:x}, LS: {:x}", fixed_file_info->dwFileVersionMS, fixed_file_info->dwFileVersionLS);
            return *fixed_file_info;
        } else {
            SPDLOG_ERROR("Failed to get file version info");
        }
    } catch(...) {
        SPDLOG_ERROR("Failed to get file version info");
    }

    return {};
}

bool check_file_version(uint32_t ms, uint32_t ls) {
    try {
        const auto full_path = utility::get_module_pathw(utility::get_executable());

        if (!full_path) {
            SPDLOG_ERROR("Failed to get executable path");
            return false;
        }

        const auto file_version_size = GetFileVersionInfoSizeW(full_path->c_str(), nullptr);

        if (file_version_size == 0) {
            SPDLOG_ERROR("Failed to get file version info size");
            return false;
        }

        std::vector<uint8_t> file_version_data(file_version_size);
        GetFileVersionInfoW(full_path->c_str(), 0, file_version_size, file_version_data.data());

        UINT size{};
        VS_FIXEDFILEINFO* fixed_file_info{};

        if (VerQueryValueA(file_version_data.data(), "\\", (LPVOID*)&fixed_file_info, &size) && fixed_file_info != nullptr) {
            SPDLOG_INFO("MS: {:x}, LS: {:x}", fixed_file_info->dwFileVersionMS, fixed_file_info->dwFileVersionLS);

            if (fixed_file_info->dwFileVersionMS == ms && fixed_file_info->dwFileVersionLS == ls) {
                SPDLOG_INFO("Found matching executable");
                return true;
            } else {
                SPDLOG_INFO("File does not match requested version");
            }
        } else {
            SPDLOG_ERROR("Failed to get file version info");
        }
    } catch(...) {
        SPDLOG_ERROR("Failed to get file version info");
    }

    return false;
}

std::optional<std::wstring> search_for_version(const std::wstring& input) {
    std::wregex regex_pattern(LR"(\+\+ue[4|5].*([4|5]\.\d+))", std::regex::icase);
    std::wsmatch matches;

    if (std::regex_search(input, matches, regex_pattern)) {
        return matches[1].str();
    }

    return std::nullopt;
}

std::optional<std::wstring> search_for_version(HMODULE h) {
    const auto module_size = utility::get_module_size(h).value_or(0);
    const auto module_start = (const wchar_t*)h;

    for (size_t i = 0; i < module_size / 2; ++i) try {
        const wchar_t* ptr = module_start + i;

        if (ptr[0] == L'+' && ptr[1] == L'+') {
            if (auto version = search_for_version(ptr)) {
                return version;
            }
        }
    } catch(...) {

    }

    return std::nullopt;
}

namespace discovery_cache {
std::optional<nlohmann::json> load_entry(std::string_view key, HMODULE module) {
    const auto fingerprint = fingerprint_module(module);

    if (!fingerprint) {
        return std::nullopt;
    }

    std::scoped_lock _{g_discovery_cache.mutex};
    ensure_discovery_cache_loaded(g_discovery_cache);

    const auto key_str = std::string{key};
    auto& entries = g_discovery_cache.document["entries"];
    const auto it = entries.find(key_str);

    if (it == entries.end() || !it->is_object()) {
        return std::nullopt;
    }

    const auto& entry = *it;

    if (!entry.contains("module") || !entry.contains("payload")) {
        return std::nullopt;
    }

    if (!fingerprint_matches(entry["module"], *fingerprint)) {
        return std::nullopt;
    }

    return entry["payload"];
}

void save_entry(std::string_view key, HMODULE module, const nlohmann::json& payload) {
    const auto fingerprint = fingerprint_module(module);

    if (!fingerprint) {
        return;
    }

    std::scoped_lock _{g_discovery_cache.mutex};
    ensure_discovery_cache_loaded(g_discovery_cache);

    g_discovery_cache.document["entries"][std::string{key}] = json{
        {"module", fingerprint_to_json(*fingerprint)},
        {"payload", payload}
    };

    try {
        save_discovery_cache_locked(g_discovery_cache);
    } catch (const std::exception& e) {
        SPDLOG_WARN("[DiscoveryCache] Failed to save {}: {}", key, e.what());
    } catch (...) {
        SPDLOG_WARN("[DiscoveryCache] Failed to save {}", key);
    }
}

void invalidate_entry(std::string_view key) {
    std::scoped_lock _{g_discovery_cache.mutex};
    ensure_discovery_cache_loaded(g_discovery_cache);

    auto& entries = g_discovery_cache.document["entries"];

    if (!entries.is_object()) {
        return;
    }

    entries.erase(std::string{key});

    try {
        save_discovery_cache_locked(g_discovery_cache);
    } catch (...) {

    }
}
}
}
