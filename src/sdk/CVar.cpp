#include <array>
#include <cstddef>
#include <initializer_list>
#include <string_view>
#include <mutex>
#include <unordered_map>

#include <spdlog/spdlog.h>
#include <utility/Scan.hpp>
#include <utility/Module.hpp>
#include <utility/String.hpp>
#include <utility/Emulation.hpp>

#include <bdshemu.h>

#include "threading/GameThreadWorker.hpp"
#include "EngineModule.hpp"
#include "Utility.hpp"

#include "CVar.hpp"


namespace sdk {
namespace {
struct AlternateCVarRefCacheKey {
    std::wstring name{};
    uint32_t known_default{};
    uintptr_t module_base{};

    auto operator<=>(const AlternateCVarRefCacheKey&) const = default;
};

struct AlternateCVarRefCacheKeyHash {
    size_t operator()(const AlternateCVarRefCacheKey& key) const {
        size_t hash = std::hash<std::wstring>{}(key.name);
        hash ^= std::hash<uint32_t>{}(key.known_default) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
        hash ^= std::hash<uintptr_t>{}(key.module_base) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
        return hash;
    }
};

struct ResolveCVarCacheKey {
    uintptr_t start{};
    std::wstring name{};
    bool stop_at_first_mov{};

    auto operator<=>(const ResolveCVarCacheKey&) const = default;
};

struct ResolveCVarCacheKeyHash {
    size_t operator()(const ResolveCVarCacheKey& key) const {
        size_t hash = std::hash<uintptr_t>{}(key.start);
        hash ^= std::hash<std::wstring>{}(key.name) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
        hash ^= std::hash<bool>{}(key.stop_at_first_mov) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
        return hash;
    }
};

std::mutex g_cvar_resolution_cache_mutex{};
std::unordered_map<AlternateCVarRefCacheKey, uintptr_t, AlternateCVarRefCacheKeyHash> g_alternate_cvar_ref_cache{};
std::unordered_map<ResolveCVarCacheKey, uintptr_t, ResolveCVarCacheKeyHash> g_resolve_cvar_cache{};
std::recursive_mutex g_console_vfunc_state_mutex{};
std::unordered_map<void*, bool> g_bad_console_setter_vtables{};
std::unordered_map<void*, bool> g_failed_console_vtable_resolutions{};

constexpr uint32_t MAX_REASONABLE_CONSOLE_VTABLE_INDEX = 128;
constexpr uint32_t UE55_CONSOLE_AS_COMMAND_INDEX = 16;
constexpr uint32_t UE55_CONSOLE_RELEASE_INDEX = 18;
constexpr uint32_t UE55_CONSOLE_SET_INDEX = 19;
constexpr uint32_t UE55_CONSOLE_GET_INT_INDEX = 22;
constexpr uint32_t UE55_CONSOLE_GET_FLOAT_INDEX = 23;
constexpr uint32_t UE56_CONSOLE_AS_COMMAND_INDEX = 16;
constexpr uint32_t UE56_CONSOLE_RELEASE_INDEX = 20;
constexpr uint32_t UE56_CONSOLE_SET_INDEX = 21;
constexpr uint32_t UE56_CONSOLE_GET_INT_INDEX = 24;
constexpr uint32_t UE56_CONSOLE_GET_FLOAT_INDEX = 25;
constexpr uint32_t UE57_CONSOLE_RESOLVE_CONTEXT_INDEX = 21;
constexpr uint32_t UE57_CONSOLE_SET_INDEX = 22;
constexpr uint32_t UE57_CONSOLE_GET_INT_INDEX = 25;
constexpr uint32_t UE57_CONSOLE_GET_FLOAT_INDEX = 26;
constexpr size_t UE57_CONSOLE_REQUIRED_VTABLE_ENTRIES = UE57_CONSOLE_GET_FLOAT_INDEX + 1;

enum class ConsoleInterfaceVersion {
    LEGACY,
    UE55,
    UE56,
    UE57_PLUS,
};

struct UE57ConsoleResolvedContext {
    uint32_t flags{};
    int32_t tag_comparison_index{};
    int32_t tag_number{};
};

static_assert(offsetof(UE57ConsoleResolvedContext, tag_comparison_index) == 4);
static_assert(sizeof(UE57ConsoleResolvedContext) == 12);

bool is_reasonable_console_vtable_index(uint32_t index) {
    return index < MAX_REASONABLE_CONSOLE_VTABLE_INDEX;
}

ConsoleInterfaceVersion get_console_interface_version() {
    static const auto result = []() {
        try {
            const auto disk_version = sdk::get_file_version_info();
            const auto str_version = utility::narrow(sdk::search_for_version(utility::get_executable()).value_or(L"0.00"));

            if (str_version != "0.00") {
                if (str_version.starts_with("5.8") || str_version.starts_with("5.7")) {
                    return ConsoleInterfaceVersion::UE57_PLUS;
                }

                if (str_version.starts_with("5.6")) {
                    return ConsoleInterfaceVersion::UE56;
                }

                if (str_version.starts_with("5.5")) {
                    return ConsoleInterfaceVersion::UE55;
                }

                return ConsoleInterfaceVersion::LEGACY;
            }

            const auto major = HIWORD(disk_version.dwFileVersionMS);
            const auto minor = LOWORD(disk_version.dwFileVersionMS);

            if (major != 5) {
                return ConsoleInterfaceVersion::LEGACY;
            }

            if (minor >= 7) {
                return ConsoleInterfaceVersion::UE57_PLUS;
            }

            if (minor == 6) {
                return ConsoleInterfaceVersion::UE56;
            }

            if (minor == 5) {
                return ConsoleInterfaceVersion::UE55;
            }

            return ConsoleInterfaceVersion::LEGACY;
        } catch (...) {
            return ConsoleInterfaceVersion::LEGACY;
        }
    }();

    return result;
}

bool is_valid_console_vtable_entry(void** vtable, uint32_t index) {
    if (vtable == nullptr || !is_reasonable_console_vtable_index(index) ||
        IsBadReadPtr(vtable, sizeof(void*) * (index + 1)) == TRUE) {
        return false;
    }

    const auto entry = (uintptr_t)vtable[index];

    if (entry == 0 || IsBadReadPtr((void*)entry, 1) == TRUE) {
        return false;
    }

    return true;
}

bool console_vtable_entries_share_module(void** vtable, std::initializer_list<uint32_t> indices) {
    std::optional<HMODULE> first_module{};

    for (const auto index : indices) {
        if (!is_valid_console_vtable_entry(vtable, index)) {
            return false;
        }

        const auto entry_module = utility::get_module_within((uintptr_t)vtable[index]);

        if (!entry_module) {
            return false;
        }

        if (!first_module) {
            first_module = *entry_module;
        } else if (*first_module != *entry_module) {
            return false;
        }
    }

    return true;
}

std::optional<IConsoleObject::VtableInfo> try_locate_ue55_56_console_object_vtable(void** vtable) {
    const auto version = get_console_interface_version();

    if (version != ConsoleInterfaceVersion::UE55 && version != ConsoleInterfaceVersion::UE56) {
        return std::nullopt;
    }

    const auto as_command_index = UE55_CONSOLE_AS_COMMAND_INDEX;
    const auto release_index = version == ConsoleInterfaceVersion::UE56
        ? UE56_CONSOLE_RELEASE_INDEX
        : UE55_CONSOLE_RELEASE_INDEX;

    // Console commands end immediately after Execute, so only validate the
    // common IConsoleObject portion here. Variable-only slots are validated
    // immediately before Get/Set calls.
    if (!console_vtable_entries_share_module(vtable, {0, as_command_index, release_index})) {
        return std::nullopt;
    }

    IConsoleObject::VtableInfo info{};
    info.as_console_command_index = as_command_index;
    info.release_index = release_index;
    info.execute_index = release_index + 1;
    info.set_vtable_index = version == ConsoleInterfaceVersion::UE56
        ? UE56_CONSOLE_SET_INDEX
        : UE55_CONSOLE_SET_INDEX;
    info.get_int_vtable_index = version == ConsoleInterfaceVersion::UE56
        ? UE56_CONSOLE_GET_INT_INDEX
        : UE55_CONSOLE_GET_INT_INDEX;
    info.get_float_vtable_index = version == ConsoleInterfaceVersion::UE56
        ? UE56_CONSOLE_GET_FLOAT_INDEX
        : UE55_CONSOLE_GET_FLOAT_INDEX;
    info.uses_tagged_set_context = true;

    SPDLOG_INFO(
        "Detected UE 5.{} IConsoleObject layout: vtable={:x}, AsCommand={}, Release={}, Set={}, GetInt={}, GetFloat={}",
        version == ConsoleInterfaceVersion::UE56 ? 6 : 5,
        (uintptr_t)vtable,
        info.as_console_command_index,
        info.release_index,
        info.set_vtable_index,
        info.get_int_vtable_index,
        info.get_float_vtable_index
    );

    return info;
}

std::optional<IConsoleObject::VtableInfo> try_locate_ue57_console_variable_vtable(void** vtable) {
    if (get_console_interface_version() != ConsoleInterfaceVersion::UE57_PLUS || vtable == nullptr ||
        IsBadReadPtr(vtable, sizeof(void*) * UE57_CONSOLE_REQUIRED_VTABLE_ENTRIES) == TRUE) {
        return std::nullopt;
    }

    if (!console_vtable_entries_share_module(vtable, {
            UE57_CONSOLE_RESOLVE_CONTEXT_INDEX,
            UE57_CONSOLE_SET_INDEX,
            UE57_CONSOLE_GET_INT_INDEX,
            UE57_CONSOLE_GET_FLOAT_INDEX
        })) {
        return std::nullopt;
    }

    const auto resolve_context_fn = (uintptr_t)vtable[UE57_CONSOLE_RESOLVE_CONTEXT_INDEX];
    const auto set_fn = (uintptr_t)vtable[UE57_CONSOLE_SET_INDEX];

    // UE 5.7 changed Set() to take an FResolvedContext pointer. The concrete
    // FConsoleVariable and FConsoleVariableRef setters both read Flags/Tag from r8.
    const auto looks_like_ue57_resolve_context =
        utility::scan(resolve_context_fn, 64, "48 89 6A 04").has_value() &&
        utility::scan(resolve_context_fn, 64, "41 8B 00").has_value();
    const auto looks_like_ue57_set =
        utility::scan(set_fn, 64, "4D 8B 48 04").has_value() &&
        utility::scan(set_fn, 64, "45 8B 00").has_value();

    if (!looks_like_ue57_resolve_context || !looks_like_ue57_set) {
        return std::nullopt;
    }

    IConsoleObject::VtableInfo info{};
    info.set_vtable_index = UE57_CONSOLE_SET_INDEX;
    info.get_int_vtable_index = UE57_CONSOLE_GET_INT_INDEX;
    info.get_float_vtable_index = UE57_CONSOLE_GET_FLOAT_INDEX;
    info.uses_ue57_resolved_set_context = true;

    SPDLOG_INFO(
        "Detected UE 5.7+ IConsoleVariable vtable: vtable={:x}, Set={}, GetInt={}, GetFloat={}",
        (uintptr_t)vtable,
        info.set_vtable_index,
        info.get_int_vtable_index,
        info.get_float_vtable_index
    );

    return info;
}

template <typename Fn>
Fn get_valid_console_vfunc(IConsoleObject* object, uint32_t index, const char* function_name) {
    if (object == nullptr || IsBadReadPtr(object, sizeof(void*)) == TRUE || !is_reasonable_console_vtable_index(index)) {
        SPDLOG_ERROR("Refusing to call {} with invalid console vtable index {}", function_name, index);
        return nullptr;
    }

    const auto vtable = *(void***)object;

    if (vtable == nullptr || IsBadReadPtr(vtable, sizeof(void*) * (index + 1)) == TRUE) {
        SPDLOG_ERROR("Refusing to call {} because the console vtable is unreadable", function_name);
        return nullptr;
    }

    const auto entry = (uintptr_t)vtable[index];

    if (entry == 0 || IsBadReadPtr((void*)entry, 1) == TRUE) {
        SPDLOG_ERROR("Refusing to call {} because vtable[{}] is invalid ({:x})", function_name, index, entry);
        return nullptr;
    }

    const auto vtable_module = utility::get_module_within((uintptr_t)vtable[0]);
    const auto entry_module = utility::get_module_within(entry);

    if (vtable_module.has_value() && entry_module.has_value() && vtable_module != entry_module) {
        SPDLOG_ERROR("Refusing to call {} because vtable[{}] resolves to a different module", function_name, index);
        return nullptr;
    }

    return reinterpret_cast<Fn>(entry);
}

void* get_console_vtable(IConsoleObject* object) {
    if (object == nullptr || IsBadReadPtr(object, sizeof(void*)) == TRUE) {
        return nullptr;
    }

    return *(void***)object;
}

bool is_bad_console_setter_vtable(void* vtable) {
    if (vtable == nullptr) {
        return false;
    }

    std::scoped_lock _{g_console_vfunc_state_mutex};

    if (const auto it = g_bad_console_setter_vtables.find(vtable); it != g_bad_console_setter_vtables.end()) {
        return it->second;
    }

    return false;
}

void mark_bad_console_setter_vtable(void* vtable) {
    if (vtable == nullptr) {
        return;
    }

    std::scoped_lock _{g_console_vfunc_state_mutex};
    g_bad_console_setter_vtables[vtable] = true;
}

bool has_failed_console_vtable_resolution(void* vtable) {
    if (vtable == nullptr) {
        return false;
    }

    std::scoped_lock _{g_console_vfunc_state_mutex};

    if (const auto it = g_failed_console_vtable_resolutions.find(vtable); it != g_failed_console_vtable_resolutions.end()) {
        return it->second;
    }

    return false;
}

void clear_failed_console_vtable_resolution(void* vtable) {
    if (vtable == nullptr) {
        return;
    }

    std::scoped_lock _{g_console_vfunc_state_mutex};
    g_failed_console_vtable_resolutions.erase(vtable);
}

void mark_failed_console_vtable_resolution(void* vtable) {
    if (vtable == nullptr) {
        return;
    }

    std::scoped_lock _{g_console_vfunc_state_mutex};
    g_failed_console_vtable_resolutions[vtable] = true;
}

bool try_get_cached_address(
    const auto& cache,
    const auto& key,
    std::optional<uintptr_t>& out
) {
    std::scoped_lock _{g_cvar_resolution_cache_mutex};

    if (const auto it = cache.find(key); it != cache.end()) {
        out = (it->second == 0) ? std::nullopt : std::optional<uintptr_t>{it->second};
        return true;
    }

    return false;
}

void cache_address(
    auto& cache,
    const auto& key,
    std::optional<uintptr_t> value
) {
    std::scoped_lock _{g_cvar_resolution_cache_mutex};
    cache[key] = value.value_or(0);
}
}

std::optional<uintptr_t> find_alternate_cvar_ref(std::wstring_view str, uint32_t known_default, HMODULE module) {
    const auto cache_key = AlternateCVarRefCacheKey{std::wstring{str}, known_default, (uintptr_t)module};
    std::optional<uintptr_t> cached_result{};

    if (try_get_cached_address(g_alternate_cvar_ref_cache, cache_key, cached_result)) {
        return cached_result;
    }

    SPDLOG_INFO("Performing alternate scan for cvar \"{}\"", utility::narrow(str));

    const auto str_data = utility::scan_string(module, str.data());

    if (!str_data) {
        SPDLOG_ERROR("Failed to find string for cvar \"{}\"", utility::narrow(str.data()));
        cache_address(g_alternate_cvar_ref_cache, cache_key, std::nullopt);
        return std::nullopt;
    }

    const auto module_base = (uintptr_t)module;
    const auto module_size = utility::get_module_size(module);
    auto str_ref = utility::scan_displacement_reference(module, *str_data);
    std::optional<uintptr_t> result{};

    while (str_ref) {
        // This is a last resort so maybe come up with something more robust later...
        std::array<uint8_t, 6+8> mov_r8d_mov_rsp { 
            0x41, 0xB8, 0x00, 0x00, 0x00, 0x00,
            0xC7, 0x44, 0x24, 0x20, 0x00, 0x00, 0x00, 0x00 
        };

        *(uint32_t*)&mov_r8d_mov_rsp[2] = known_default;
        *(uint32_t*)&mov_r8d_mov_rsp[10] = known_default;

        // Scan for this behind the string reference
        /*
        mov     r8d, 4
        mov     [rsp+20h], 4
        */
        result = utility::scan_data_reverse(*str_ref, 50, mov_r8d_mov_rsp.data(), mov_r8d_mov_rsp.size());

        if (result) {
            SPDLOG_INFO("Found alternate cvar reference at {:x}", *result);
            break;
        }

        const auto delta = *module_size - ((*str_ref + 1) - module_base);
        str_ref = utility::scan_displacement_reference(*str_ref + 1, delta, *str_data);
    }

    if (!result) {
        SPDLOG_ERROR("Failed to find alternate cvar reference for \"{}\"", utility::narrow(str.data()));
        cache_address(g_alternate_cvar_ref_cache, cache_key, std::nullopt);
        return std::nullopt;
    }

    cache_address(g_alternate_cvar_ref_cache, cache_key, result);
    return result;
}

std::optional<uintptr_t> resolve_cvar_from_address(uintptr_t start, std::wstring_view str, bool stop_at_first_mov) {
    const auto cache_key = ResolveCVarCacheKey{start, std::wstring{str}, stop_at_first_mov};
    std::optional<uintptr_t> cached_result{};

    if (try_get_cached_address(g_resolve_cvar_cache, cache_key, cached_result)) {
        return cached_result;
    }

    const auto cvar_creation_ref = utility::scan_mnemonic(start, 100, "CALL");

    if (!cvar_creation_ref) {
        SPDLOG_ERROR("Failed to find cvar creation reference for {}", utility::narrow(str.data()));
        cache_address(g_resolve_cvar_cache, cache_key, std::nullopt);
        return std::nullopt;
    }

    // means it's not inlined like we hoped
    const auto is_e8_call = *(uint8_t*)*cvar_creation_ref == 0xE8;
    const auto is_ff_call = *(uint8_t*)*cvar_creation_ref == 0xFF;

    if (!is_e8_call) {
        SPDLOG_INFO("Not E8 call");

        if (is_ff_call) {
            SPDLOG_INFO("FF call");

            // This is the call to the cvar interface so it should be easier
            // we can emulate forward from the call and track the rax register
            // and which global it finally gets assigned to
            const auto post_call = *cvar_creation_ref + utility::get_insn_size(*cvar_creation_ref);
            
            utility::ShemuContext emu{*utility::get_module_within(post_call)};

            constexpr uint64_t RAX_MAGIC_NUMBER = 0x1337BEEF;

            emu.ctx->MemThreshold = 5;
            emu.ctx->Registers.RegRax = RAX_MAGIC_NUMBER;
            emu.ctx->Registers.RegRip = post_call;

            bool has_two_calls = false;

            while(true) {
                if (emu.ctx->InstructionsCount > 100) {
                    break;
                }

                const auto ip = emu.ctx->Registers.RegRip;
                const auto decoded = utility::decode_one((uint8_t*)ip);

                // make sure we are not emulating any instructions that write to memory
                // so we can just set the IP to the next instruction
                if (decoded) {
                    const auto is_call = std::string_view{decoded->Mnemonic}.starts_with("CALL");

                    if (decoded->MemoryAccess & ND_ACCESS_ANY_WRITE || is_call) {
                        SPDLOG_INFO("Skipping write to memory instruction at {:x}", ip);
                        emu.ctx->Registers.RegRip += decoded->Length;
                        emu.ctx->Instruction = *decoded; // pseudo-emulate the instruction
                        ++emu.ctx->InstructionsCount;

                        if (is_call) {
                            // reset the rax register to the magic number
                            emu.ctx->Registers.RegRax = RAX_MAGIC_NUMBER;
                            has_two_calls = true;
                        }
                    } else if (emu.emulate() != SHEMU_SUCCESS) { // only emulate the non-memory write instructions
                        emu.ctx->Registers.RegRip += decoded->Length;
                        continue;
                    }
                } else {
                    break;
                }

                const auto& ix = emu.ctx->Instruction;

                if (ix.Instruction == ND_INS_MOV && ix.Operands[0].Type == ND_OP_MEM && ix.Operands[1].Type == ND_OP_REG) {
                    // We can treat the registers struct in the context as an array
                    // and then use the enum value as an index
                    const auto reg_value = ((uint64_t*)&emu.ctx->Registers.RegRax)[ix.Operands[1].Info.Register.Reg];

                    if (reg_value == RAX_MAGIC_NUMBER) {
                        // We found the assignment to the global
                        // so we can just return the address of the global
                        // which is the displacement of the mov instruction
                        // plus the address of the instruction
                        auto result = (uintptr_t)(ip + ix.Length + ix.Operands[0].Info.Memory.Disp);

                        if (!has_two_calls) {
                            result += sizeof(void*);
                        }

                        SPDLOG_INFO("Found cvar for \"{}\" at {:x} (referenced at {:x})", utility::narrow(str.data()), result, emu.ctx->Registers.RegRip);
                        cache_address(g_resolve_cvar_cache, cache_key, result);
                        return result;
                    }
                }
            }

            SPDLOG_ERROR("Failed to find cvar reference for {}", utility::narrow(str.data()));
        } else {
            auto raw_cvar_ref = !stop_at_first_mov ? 
                                utility::scan_mnemonic(*cvar_creation_ref + utility::get_insn_size(*cvar_creation_ref), 100, "CALL") : cvar_creation_ref;

            if (!raw_cvar_ref) {
                SPDLOG_ERROR("Failed to find raw cvar reference for {}", utility::narrow(str.data()));
                cache_address(g_resolve_cvar_cache, cache_key, std::nullopt);
                return std::nullopt;
            }

            SPDLOG_INFO("Found raw cvar reference for \"{}\" at {:x}", utility::narrow(str.data()), *raw_cvar_ref);
            const auto decoded_ref = utility::decode_one((uint8_t*)*raw_cvar_ref);

            // we need to check that the reference uses a register in its operand
            // otherwise it's the wrong call. find the next call if it is.
            if (decoded_ref && !stop_at_first_mov) {
                for (auto i = 0; i < decoded_ref->OperandsCount; ++i) {
                    SPDLOG_INFO(" Operand type {}: {}", i, (uint32_t)decoded_ref->Operands[i].Type);
                }

                if (decoded_ref->OperandsCount == 0 || 
                    decoded_ref->Operands[0].Type != ND_OP_MEM || 
                    !decoded_ref->Operands[0].Info.Memory.HasBase)
                {
                    SPDLOG_INFO("Scanning again, instruction at {:x} doesn't use a register", *raw_cvar_ref);
                    raw_cvar_ref = utility::scan_mnemonic(*raw_cvar_ref + utility::get_insn_size(*raw_cvar_ref), 100, "CALL");

                    if (raw_cvar_ref) {
                        const auto decoded_ref = utility::decode_one((uint8_t*)*raw_cvar_ref);

                        for (auto i = 0; i < decoded_ref->OperandsCount; ++i) {
                            SPDLOG_INFO(" Operand type {}: {}", i, (uint32_t)decoded_ref->Operands[i].Type);
                        }

                        SPDLOG_INFO("Found raw cvar reference for \"{}\" at {:x}", utility::narrow(str.data()), *raw_cvar_ref);
                    }
                }
            }

            // Look for a mov {ptr}, rax
            auto ip = (uint8_t*)*raw_cvar_ref;

            const auto ip_after_call = ip + utility::get_insn_size(*raw_cvar_ref);

            for (auto i = 0; i < 100; ++i) {
                INSTRUX ix{};
                const auto status = NdDecodeEx(&ix, (ND_UINT8*)ip, 1000, ND_CODE_64, ND_DATA_64);

                if (!ND_SUCCESS(status)) {
                    SPDLOG_ERROR("Failed to decode instruction for {}", utility::narrow(str.data()));
                    cache_address(g_resolve_cvar_cache, cache_key, std::nullopt);
                    return std::nullopt;
                }

                if (ix.Instruction == ND_INS_MOV && ix.Operands[0].Type == ND_OP_MEM && ix.Operands[1].Type == ND_OP_REG &&
                    ix.Operands[1].Info.Register.Reg == NDR_RAX) 
                {
                    const auto result = (uintptr_t)(ip + ix.Length + ix.Operands[0].Info.Memory.Disp);
                    cache_address(g_resolve_cvar_cache, cache_key, result);
                    return result;
                }

                ip += ix.Length;
            }

            SPDLOG_ERROR("Failed to find cvar for {}", utility::narrow(str.data()));
        }
    } else {
        SPDLOG_INFO("Cvar creation is not inlined, performing alternative search...");

        auto lea_rcx_ref = utility::scan_mnemonic(start, 100, "LEA");

        if (!lea_rcx_ref || *lea_rcx_ref >= *cvar_creation_ref) {
            cache_address(g_resolve_cvar_cache, cache_key, std::nullopt);
            return std::nullopt;
        }

        auto decoded = utility::decode_one((uint8_t*)*lea_rcx_ref);

        if (!decoded) {
            SPDLOG_ERROR("Failed to decode instruction for {}", utility::narrow(str.data()));
            cache_address(g_resolve_cvar_cache, cache_key, std::nullopt);
            return std::nullopt;
        }

        if (decoded->Operands[0].Type != ND_OP_REG || decoded->Operands[0].Info.Register.Reg != NDR_RCX) {
            bool found_alternate_lea = false;

            // look for it via exhaustive decode first
            utility::exhaustive_decode((uint8_t*)start, 100, [&](INSTRUX& ix, uintptr_t ip) -> utility::ExhaustionResult {
                // Stop at calls or jmps
                if (ix.BranchInfo.IsBranch || std::string_view{ix.Mnemonic}.starts_with("CALL")) {
                    return utility::ExhaustionResult::BREAK;
                }

                if (ix.Instruction == ND_INS_LEA && ix.Operands[0].Type == ND_OP_REG && ix.Operands[0].Info.Register.Reg == NDR_RCX) {
                    SPDLOG_INFO("Found lea rcx alternative at {:x}", ip);
                    lea_rcx_ref = ip;
                    found_alternate_lea = true;
                    return utility::ExhaustionResult::BREAK;
                }

                return utility::ExhaustionResult::CONTINUE;
            });

            if (!found_alternate_lea) {
                SPDLOG_ERROR("Failed to find lea rcx for {}", utility::narrow(str.data()));
                cache_address(g_resolve_cvar_cache, cache_key, std::nullopt);
                return std::nullopt;
            }
        }

        const auto cvar = utility::resolve_displacement(*lea_rcx_ref);

        if (!cvar) {
            SPDLOG_ERROR("Failed to resolve displacement for {}", utility::narrow(str.data()));
            cache_address(g_resolve_cvar_cache, cache_key, std::nullopt);
            return std::nullopt;
        }

        if (stop_at_first_mov) {
            const auto result = *cvar + 8;
            cache_address(g_resolve_cvar_cache, cache_key, result);
            return result;
        } else {
            const auto result = *cvar + 0x10;
            cache_address(g_resolve_cvar_cache, cache_key, result);
            return result;
        }
    }

    cache_address(g_resolve_cvar_cache, cache_key, std::nullopt);
    return std::nullopt;
}

std::optional<uintptr_t> find_cvar_by_description(std::wstring_view str, std::wstring_view cvar_name, uint32_t known_default, HMODULE module, bool stop_at_first_mov) {
    auto str_data = utility::scan_string(module, str.data());

    std::optional<uintptr_t> str_ref{};

    // Fallback to alternate scan if the description is missing
    if (!str_data) {
        str_ref = find_alternate_cvar_ref(cvar_name, known_default, module);
    }

    if (!str_data && !str_ref) {
        SPDLOG_ERROR("Failed to find string for {}", utility::narrow(str.data()));
        return std::nullopt;
    }

    // This scans for the cvar description string ref.
    if (!str_ref) {
        str_ref = utility::scan_displacement_reference(module, *str_data);

        if (!str_ref) {
            SPDLOG_ERROR("Failed to find reference to string for {}", utility::narrow(str.data()));
            return std::nullopt;
        }

        SPDLOG_INFO("Found string ref for \"{}\" at {:x}", utility::narrow(str.data()), *str_ref);
    }

    return resolve_cvar_from_address(*str_ref + 4, cvar_name, stop_at_first_mov);
}

std::optional<ConsoleVariableDataWrapper> find_cvar_data(std::wstring_view module_name, std::wstring_view name, bool stop_at_first_mov) {
    SPDLOG_INFO("Attempting to locate {} {} cvar", utility::narrow(module_name.data()), utility::narrow(name.data()));

    const auto module = sdk::get_ue_module(module_name.data());
    const auto str = utility::scan_string(module, name.data());

    if (!str) {
        SPDLOG_ERROR("Failed to find {} string!", utility::narrow(name.data()));
        return std::nullopt;
    }

    const auto str_ref = utility::scan_displacement_reference(module, *str);

    if (!str_ref) {
        SPDLOG_ERROR("Failed to find {} string reference!");
        return std::nullopt;
    }

    const auto result = sdk::resolve_cvar_from_address(*str_ref + 4, name.data(), stop_at_first_mov);

    if (!result) {
        SPDLOG_ERROR("Failed to resolve {} address!", utility::narrow(name.data()));
        return std::nullopt;
    }

    SPDLOG_INFO("Found {} at {:x}", utility::narrow(name.data()), (uintptr_t)*result);

    return ConsoleVariableDataWrapper{*result, name.data()};
}

IConsoleVariable** find_cvar(std::wstring_view module_name, std::wstring_view name, bool stop_at_first_mov) {
    SPDLOG_INFO("Attempting to locate {} {} cvar", utility::narrow(module_name.data()), utility::narrow(name.data()));

    
    const auto module = sdk::get_ue_module(module_name.data());

    // Attempt to locate it by way of the console manager first.
    try {
        const auto console_manager = sdk::FConsoleManager::get();

        if (console_manager != nullptr) {
            const auto cvar = console_manager->find(name.data());

            if (cvar != nullptr) {
                const auto module_data = utility::scan_ptr(module, (uintptr_t)cvar);

                if (module_data) {
                    SPDLOG_INFO("Found {} at {:x} (via console manager)", utility::narrow(name.data()), (uintptr_t)*module_data);
                    return (IConsoleVariable**)*module_data;
                } else {
                    SPDLOG_ERROR("Failed to find {} in module data!", utility::narrow(name.data()));
                }
            } else {
                SPDLOG_ERROR("Failed to find {} in console manager!", utility::narrow(name.data()));
            }
        }
    } catch(...) {

    }

    const auto str = utility::scan_string(module, name.data());

    if (!str) {
        SPDLOG_ERROR("Failed to find {} string!", utility::narrow(name.data()));
        return nullptr;
    }

    const auto str_ref = utility::scan_displacement_reference(module, *str);

    if (!str_ref) {
        SPDLOG_ERROR("Failed to find {} string reference!", utility::narrow(name.data()));
        return nullptr;
    }

    auto result = sdk::resolve_cvar_from_address(*str_ref + 4, name.data(), stop_at_first_mov);

    if (!result) {
        SPDLOG_ERROR("Failed to resolve {} address!", utility::narrow(name.data()));
        return nullptr;
    }

    *result -= sizeof(void*);
    SPDLOG_INFO("Found {} at {:x}", utility::narrow(name.data()), (uintptr_t)*result);

    return (IConsoleVariable**)*result;
}

std::optional<ConsoleVariableDataWrapper> find_cvar_data_cached(std::wstring_view module_name, std::wstring_view name, bool stop_at_first_mov) {
    static std::unordered_map<std::wstring, uintptr_t> cache{};

    // The module name is irrelevant here, what are the chances that two modules have the same cvar name?
    if (auto it = cache.find(name.data()); it != cache.end()) {
        if (it->second == 0) {
            return std::nullopt;
        }

        return cache[name.data()];
    }

    const auto result = find_cvar_data(module_name, name, stop_at_first_mov);

    if (result) {
        cache[name.data()] = (uintptr_t)result->address();
    } else {
        cache[name.data()] = 0;
    }

    return result;
}

IConsoleVariable** find_cvar_cached(std::wstring_view module_name, std::wstring_view name, bool stop_at_first_mov) {
    static std::unordered_map<std::wstring, IConsoleVariable**> cache{};

    // The module name is irrelevant here, what are the chances that two modules have the same cvar name?
    if (auto it = cache.find(name.data()); it != cache.end()) {
        return it->second;
    }

    const auto result = find_cvar(module_name, name, stop_at_first_mov);

    cache[name.data()] = result;

    return result;
}

bool set_cvar_data_int(std::wstring_view module, std::wstring_view name, int value, bool stop_at_first_mov) try {
    auto cvar_data = find_cvar_data_cached(module, name, stop_at_first_mov);

    if (!cvar_data) {
        return false;
    }

    cvar_data->set(value);
    return true;
} catch (...) {
    static std::unordered_map<std::wstring, bool> bad_cvars{};

    if (auto it = bad_cvars.find(name.data()); it == bad_cvars.end()) {
        bad_cvars[name.data()] = true;
        SPDLOG_ERROR("Failed to set {} cvar (data) to {}!", utility::narrow(name.data()), value);
    }

    // whatever.
    return false;
}

bool set_cvar_data_float(std::wstring_view module, std::wstring_view name, float value, bool stop_at_first_mov) try {
    auto cvar_data = find_cvar_data_cached(module, name, stop_at_first_mov);

    if (!cvar_data) {
        return false;
    }

    cvar_data->set(value);
    return true;
} catch (...) {
    static std::unordered_map<std::wstring, bool> bad_cvars{};

    if (auto it = bad_cvars.find(name.data()); it == bad_cvars.end()) {
        bad_cvars[name.data()] = true;
        SPDLOG_ERROR("Failed to set {} cvar (data) to {}!", utility::narrow(name.data()), value);
    }

    // whatever.
    return false;
}

bool set_cvar_int(std::wstring_view module, std::wstring_view name, int value, bool stop_at_first_mov) try {
    auto cvarpp = find_cvar_cached(module, name, stop_at_first_mov);

    if (cvarpp == nullptr || *cvarpp == nullptr) {
        return false;
    }

    // yoink we're using the UE4 cvar setter yep thats right we're not using the console manager because we're so freaking cool
    GameThreadWorker::get().enqueue([=]() {
        try {
            (*cvarpp)->Set(std::to_wstring(value).data());
        } catch (...) {
            static std::unordered_map<std::wstring, bool> bad_cvars{};

            if (auto it = bad_cvars.find(name.data()); it == bad_cvars.end()) {
                bad_cvars[name.data()] = true;
                SPDLOG_ERROR("Failed to set {} cvar to {}!", utility::narrow(name.data()), value);
            }
        }
    });

    // we're so cool we don't even need to check if it worked
    return true;
} catch (...) {
    static std::unordered_map<std::wstring, bool> bad_cvars{};

    if (auto it = bad_cvars.find(name.data()); it == bad_cvars.end()) {
        bad_cvars[name.data()] = true;
        SPDLOG_ERROR("Failed to set {} cvar to {}!", utility::narrow(name.data()), value);
    }

    // whatever.
    return false;
}

bool set_cvar_float(std::wstring_view module, std::wstring_view name, float value, bool stop_at_first_mov) try {
    auto cvarpp = find_cvar_cached(module, name, stop_at_first_mov);

    if (cvarpp == nullptr || *cvarpp == nullptr) {
        return false;
    }

    // yoink we're using the UE4 cvar setter yep thats right we're not using the console manager because we're so freaking cool
    GameThreadWorker::get().enqueue([=]() {
        try {
            (*cvarpp)->Set(std::to_wstring(value).data());
        } catch (...) {
            static std::unordered_map<std::wstring, bool> bad_cvars{};

            if (auto it = bad_cvars.find(name.data()); it == bad_cvars.end()) {
                bad_cvars[name.data()] = true;
                SPDLOG_ERROR("Failed to set {} cvar to {}!", utility::narrow(name.data()), value);
            }
        }
    });

    // we're so cool we don't even need to check if it worked
    return true;
} catch (...) {
    // whatever.
    return false;
}


std::optional<int> get_cvar_int(std::wstring_view module, std::wstring_view name, bool stop_at_first_mov) try {
    auto cvarpp = find_cvar_cached(module, name, stop_at_first_mov);

    if (cvarpp == nullptr || *cvarpp == nullptr) {
        return std::nullopt;
    }

    return (*cvarpp)->GetInt();
} catch(...) {
    static std::unordered_map<std::wstring, bool> bad_cvars{};

    if (auto it = bad_cvars.find(name.data()); it == bad_cvars.end()) {
        bad_cvars[name.data()] = true;
        SPDLOG_ERROR("Failed to read {} cvar!", utility::narrow(name.data()));
    }

    // whatever.
    return std::nullopt;
}

std::optional<float> get_cvar_float(std::wstring_view module, std::wstring_view name, bool stop_at_first_mov) try {
    auto cvarpp = find_cvar_cached(module, name, stop_at_first_mov);

    if (cvarpp == nullptr || *cvarpp == nullptr) {
        return std::nullopt;
    }

    return (*cvarpp)->GetFloat();
} catch (...) {
    static std::unordered_map<std::wstring, bool> bad_cvars{};

    if (auto it = bad_cvars.find(name.data()); it == bad_cvars.end()) {
        bad_cvars[name.data()] = true;
        SPDLOG_ERROR("Failed to read {} cvar!", utility::narrow(name.data()));
    }

    // whatever.
    return std::nullopt;
}

std::optional<ConsoleVariableDataWrapper> vr::get_enable_stereo_emulation_cvar() {
    static auto enable_stereo_emulation_cvar = []() -> std::optional<ConsoleVariableDataWrapper> {
        return find_cvar_data(L"Engine", L"r.EnableStereoEmulation");
    }();

    return enable_stereo_emulation_cvar;
}

std::optional<ConsoleVariableDataWrapper> vr::get_slate_draw_to_vr_render_target_real_cvar() {
    static auto cvar = []() -> std::optional<ConsoleVariableDataWrapper> {
        return find_cvar_data(L"SlateRHIRenderer", L"Slate.DrawToVRRenderTarget", true);
    }();

    return cvar;
}

std::optional<uintptr_t> vr::get_slate_draw_to_vr_render_target_usage_location() {
    static auto result = []() -> std::optional<uintptr_t> {
        SPDLOG_INFO("Scanning for Slate.DrawToVRRenderTarget usage...");

        const auto cvar = get_slate_draw_to_vr_render_target_real_cvar();

        if (!cvar) {
            return std::nullopt;
        }

        const auto module = sdk::get_ue_module(L"SlateRHIRenderer");
        const auto module_size = utility::get_module_size(module).value_or(0);
        const auto module_end = (uintptr_t)module + module_size;

        for (int32_t i=-1; i < 2; ++i) {
            const auto cvar_addr = (uintptr_t)cvar->address() + (i * sizeof(void*));

            for (auto ref = utility::scan_displacement_reference(module, cvar_addr); 
                ref; 
                ref = utility::scan_displacement_reference(*ref + 4, (module_end - (*ref + 4)), cvar_addr)) 
            {
                SPDLOG_INFO("Checking if Slate.DrawToVRRenderTarget is used at {:x}", *ref);

                const auto resolved = utility::resolve_instruction(*ref);
                if (!resolved) {
                    SPDLOG_ERROR("Failed to resolve instruction at {:x}", *ref);
                    continue;
                }

                if (resolved->instrux.Operands[0].Type == ND_OP_MEM && resolved->instrux.Operands[1].Type == ND_OP_REG) {
                    SPDLOG_INFO("Instruction at {:x} is not a usage of Slate.DrawToVRRenderTarget", *ref);
                    continue; // this is NOT what we want
                }

                // check if the distance to the nearest ret is far away, which means
                // it's the slate function we're looking for
                uint32_t count = 0;

                auto ix = utility::decode_one((uint8_t*)resolved->addr);

                for (auto ip = (uint8_t*)resolved->addr; ix = utility::decode_one(ip); ip += ix->Length) {
                    if (std::string_view{ix->Mnemonic}.starts_with("RET") || std::string_view{ix->Mnemonic}.starts_with("INT3")) {
                        SPDLOG_INFO("Found RET at {:x}", (uintptr_t)ip);
                        break;
                    }

                    if (ix->Instruction == ND_INS_JMPFI || ix->Instruction == ND_INS_JMPFD) {
                        SPDLOG_INFO("Found JMPFI/JMPFD at {:x}", (uintptr_t)ip);
                        break;
                    }

                    ++count;

                    if (count >= 50) {
                        SPDLOG_INFO("Located Slate.DrawToVRRenderTarget usage at {:x}", (uintptr_t)resolved->addr);
                        return resolved->addr;
                    }
                }
            }
        }

        SPDLOG_ERROR("Failed to locate Slate.DrawToVRRenderTarget usage!");

        return std::nullopt;
    }();

    return result;
}

namespace rendering {
std::optional<ConsoleVariableDataWrapper> get_one_frame_thread_lag_cvar() {
    static auto cvar = []() -> std::optional<ConsoleVariableDataWrapper> {
        return find_cvar_data(L"Engine", L"r.OneFrameThreadLag");
    }();

    return cvar;
}
}
}

namespace sdk {
bool IConsoleVariable::Set(const wchar_t* value, uint32_t set_by_flags) {
    const auto vtable = get_console_vtable(this);

    if (is_bad_console_setter_vtable(vtable)) {
        return false;
    }

    const auto info = locate_vtable_indices();

    if (!info) {
        static bool once = true;

        if (once) {
            SPDLOG_ERROR("s_set_vtable_index is not initialized! Cannot call IConsoleVariable::Set()!");
            once = false;
        }

        mark_bad_console_setter_vtable(vtable);
        return false;
    }

    if (info->uses_ue57_resolved_set_context) {
        using UE57SetFn = void(__fastcall*)(IConsoleVariable*, const wchar_t*, const UE57ConsoleResolvedContext*);
        const auto func = get_valid_console_vfunc<UE57SetFn>(this, info->set_vtable_index, "UE 5.7+ IConsoleVariable::Set");

        if (func == nullptr) {
            mark_bad_console_setter_vtable(vtable);
            return false;
        }

        const UE57ConsoleResolvedContext context{set_by_flags, 0, 0};

        __try {
            func(this, value, &context);
            return true;
        } __except(EXCEPTION_EXECUTE_HANDLER) {
            SPDLOG_ERROR("Structured exception while calling UE 5.7+ IConsoleVariable::Set()");
            mark_bad_console_setter_vtable(vtable);
            return false;
        }
    }

    if (info->uses_tagged_set_context) {
        // UE 5.5/5.6 append an FName tag to Set(). FName is an 8-byte value in
        // these versions, and NAME_None is represented by all-zero bits.
        using TaggedSetFn = void(__fastcall*)(IConsoleVariable*, const wchar_t*, uint32_t, uint64_t);
        const auto func = get_valid_console_vfunc<TaggedSetFn>(this, info->set_vtable_index, "UE 5.5/5.6 IConsoleVariable::Set");

        if (func == nullptr) {
            mark_bad_console_setter_vtable(vtable);
            return false;
        }

        __try {
            func(this, value, set_by_flags, 0);
            return true;
        } __except(EXCEPTION_EXECUTE_HANDLER) {
            SPDLOG_ERROR("Structured exception while calling UE 5.5/5.6 IConsoleVariable::Set()");
            mark_bad_console_setter_vtable(vtable);
            return false;
        }
    }

    using SetFn = void(__thiscall*)(IConsoleVariable*, const wchar_t*, uint32_t);
    const auto func = get_valid_console_vfunc<SetFn>(this, info->set_vtable_index, "IConsoleVariable::Set");

    if (func == nullptr) {
        mark_bad_console_setter_vtable(vtable);
        return false;
    }

    __try {
        func(this, value, set_by_flags);
        return true;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        SPDLOG_ERROR("Structured exception while calling IConsoleVariable::Set()");
        mark_bad_console_setter_vtable(vtable);
        return false;
    }
}

int32_t IConsoleVariable::GetInt() {
    const auto info = locate_vtable_indices();

    if (!info) {
        static bool once = true;

        if (once) {
            SPDLOG_ERROR("s_get_int_vtable_index is not initialized! Cannot call IConsoleVariable::GetInt()!");
            once = false;
        }

        return 0;
    }

    using GetIntFn = int32_t(__thiscall*)(IConsoleVariable*);
    const auto func = get_valid_console_vfunc<GetIntFn>(this, info->get_int_vtable_index, "IConsoleVariable::GetInt");

    if (func == nullptr) {
        return 0;
    }

    __try {
        return func(this);
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        SPDLOG_ERROR("Structured exception while calling IConsoleVariable::GetInt()");
        return 0;
    }
}

float IConsoleVariable::GetFloat() {
    const auto info = locate_vtable_indices();

    if (!info) {
        static bool once = true;

        if (once) {
            SPDLOG_ERROR("s_get_float_vtable_index is not initialized! Cannot call IConsoleVariable::GetFloat()!");
            once = false;
        }

        return 0.0f;
    }

    using GetFloatFn = float(__thiscall*)(IConsoleVariable*);
    const auto func = get_valid_console_vfunc<GetFloatFn>(this, info->get_float_vtable_index, "IConsoleVariable::GetFloat");

    if (func == nullptr) {
        return 0.0f;
    }

    __try {
        return func(this);
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        SPDLOG_ERROR("Structured exception while calling IConsoleVariable::GetFloat()");
        return 0.0f;
    }
}

struct FakeOutputDevice {
    virtual ~FakeOutputDevice() {};
    virtual void Serialize(const wchar_t* text, size_t verbosity, void* category, void* r9) {
        spdlog::info("{}", utility::narrow(text));
    };
    virtual size_t a2(void* rcx, void* rdx, void* r8, void* r9) {return 0;}
    virtual size_t a3(void* rcx, void* rdx, void* r8, void* r9) {return 0;}
    virtual size_t a4(void* rcx, void* rdx, void* r8, void* r9) {return 0;}
    virtual size_t a5(void* rcx, void* rdx, void* r8, void* r9) {return 0;}
    virtual size_t a6(void* rcx, void* rdx, void* r8, void* r9) {return 0;}
    virtual size_t a7(void* rcx, void* rdx, void* r8, void* r9) {return 0;}
    virtual size_t a8(void* rcx, void* rdx, void* r8, void* r9) {return 0;}
    virtual size_t a9(void* rcx, void* rdx, void* r8, void* r9) {return 0;}
    virtual size_t a10(void* rcx, void* rdx, void* r8, void* r9) {return 0;}

private:
    char unk_padding[0x100]{}; // just in case
};

bool IConsoleCommand::Execute(const std::wstring& args) {
    return Execute(args.c_str());
}

bool IConsoleCommand::Execute(const wchar_t* args) {
    std::vector<std::wstring> args_vec{};

    if (args != nullptr) {
        std::wstringstream ss{args};

        // Split by spaces
        while(ss.good()) {
            std::wstring substr{};
            std::getline(ss, substr, L' ');
            args_vec.push_back(substr);
        }
    }

    return Execute(args_vec);
}

bool IConsoleCommand::Execute(const std::vector<std::wstring>& args) {
    std::vector<sdk::TArrayLite<wchar_t>> args_vec{};

    for (const auto& arg : args) {
        auto& arr = args_vec.emplace_back();

        arr.data = (wchar_t*)arg.c_str();
        arr.count = arg.size();
        arr.capacity = arg.size();
    }

    FakeOutputDevice fake_output_device{};
    sdk::TArrayLite<sdk::TArrayLite<wchar_t>> fake_args_vec{};

    fake_args_vec.data = args_vec.data();
    fake_args_vec.count = args_vec.size();
    fake_args_vec.capacity = args_vec.size();

    // TODO: Pass in world...
    return execute_internal(fake_args_vec, nullptr, &fake_output_device);
}

bool IConsoleCommand::execute_internal(const sdk::TArrayLite<sdk::TArrayLite<wchar_t>>& args, void* world, void* output_device) {
    const auto info = locate_vtable_indices();

    if (!info) {
        static bool once = true;

        if (once) {
            SPDLOG_ERROR("s_execute_vtable_index is not initialized! Cannot call IConsoleCommand::execute_internal()!");
            once = false;
        }

        return false;
    }

    using ExecuteFn = bool(*)(IConsoleCommand*, sdk::TArrayLite<sdk::TArrayLite<wchar_t>> const*, void*, void*);
    const auto func = (*(ExecuteFn**)this)[info->execute_index];

    return func(this, &args, world, output_device);
}

std::optional<IConsoleObject::VtableInfo> IConsoleObject::locate_vtable_indices() {
    std::scoped_lock _{ s_vtable_mutex };

    const auto vtable = *(uintptr_t**)this;

    if (s_vtable_infos.contains(vtable)) {
        const auto info = s_vtable_infos[vtable];
        const auto info_is_sane =
            is_reasonable_console_vtable_index(info.as_console_command_index) &&
            is_reasonable_console_vtable_index(info.release_index) &&
            is_reasonable_console_vtable_index(info.execute_index) &&
            is_reasonable_console_vtable_index(info.set_vtable_index) &&
            is_reasonable_console_vtable_index(info.get_int_vtable_index) &&
            is_reasonable_console_vtable_index(info.get_float_vtable_index);

        if (info_is_sane) {
            clear_failed_console_vtable_resolution((void*)vtable);
            return info;
        }

        SPDLOG_WARN("Discarding invalid cached IConsoleObject vtable info for {:x}", (uintptr_t)vtable);
        s_vtable_infos.erase(vtable);
    }

    if (const auto ue57_info = try_locate_ue57_console_variable_vtable((void**)vtable)) {
        s_vtable_infos[vtable] = *ue57_info;
        clear_failed_console_vtable_resolution((void*)vtable);
        return *ue57_info;
    }

    if (const auto ue55_56_info = try_locate_ue55_56_console_object_vtable((void**)vtable)) {
        s_vtable_infos[vtable] = *ue55_56_info;
        clear_failed_console_vtable_resolution((void*)vtable);
        return *ue55_56_info;
    }

    if (has_failed_console_vtable_resolution((void*)vtable)) {
        return std::nullopt;
    }

    // Search the vtable for the last function that returns nullptr (AsConsoleCommand)
    // in most cases the +2 function will be the Set function (the +1 function is Release)
    // from there, GetInt, GetFloat, etc will be the next subsequent functions
    // THIS MUST BE CALLED FROM AN ACTUAL IConsoleVariable INSTANCE, NOT A CONSOLE COMMAND!!!
    SPDLOG_INFO("Locating IConsoleObject vtable indices...");
    std::optional<uint32_t> previous_nullptr_index{};

    SPDLOG_INFO("Vtable: {:x} (console obj {:x})", (uintptr_t)vtable, (uintptr_t)this);

    for (auto i = 0; i < 20; ++i) {
        const auto func = vtable[i];

        if (func == 0 || IsBadReadPtr((void*)func, 1)) {
            SPDLOG_ERROR("Reached end of IConsoleObject vtable at index {}", i);
            break;
        }

        if (is_vfunc_pattern(func, "33 C0") || is_vfunc_pattern(func, "31 C0") ||
            is_vfunc_pattern(func, "48 89 4C 24 08 33 C0")) // Weird variant that moves rcx into rsp+8 for... reasons?
        {
            previous_nullptr_index = i;
        } else if (previous_nullptr_index) {
            auto destructor_index = *previous_nullptr_index + 1;
            const auto lookahead = 15;
            const auto module_within = utility::get_module_within(func);

            // Verify and go forward a bit to look for something that looks like the destructor
            // Usually all the calls we want will be right after the destructor
            // Most games won't need this automatic analysis, but there
            // are some games which have modified the cvar vtables
            SPDLOG_INFO("Starting from {}, looking for destructor...", destructor_index);
            SPDLOG_INFO("Looking for {:x}...", vtable[0]);
            for (auto j = destructor_index; j < destructor_index + lookahead; ++j) {
                // Emulate each function and check if instruction pointer lands inside vtable[0]
                // If it does, then we've found the destructor
                SPDLOG_INFO("Emulating vtable[{}]...", j);
                const auto fn = vtable[j];

                if (fn == 0 || fn == vtable[0]) { // if fn == vtable[0], we're in some other vtable
                    SPDLOG_ERROR("Reached end of IConsoleVariable vtable at index {}", j);
                    break;
                }

                utility::ShemuContext emu{ *module_within };

                emu.ctx->Registers.RegRcx = (ND_UINT64)this;
                emu.ctx->Registers.RegRip = (ND_UINT64)fn;
                emu.ctx->MemThreshold = 100;
                
                bool prev_was_branch = false;
                bool found_destructor = false;

                do {
                    SPDLOG_INFO("Emulating instruction at {:x}...", emu.ctx->Registers.RegRip);

                    const auto ip = emu.ctx->Registers.RegRip;

                    if (ip == 0 || IsBadReadPtr((void*)emu.ctx->Registers.RegRip, 4)) {
                        break;
                    }

                    if (ip == vtable[0]) {
                        SPDLOG_INFO("Found destructor at index {}", j);
                        destructor_index = j;
                        found_destructor = true;
                        break;
                    }

                    const auto bytes = (uint8_t*)ip;
                    const auto decoded = utility::decode_one((uint8_t*)ip);

                    if (!decoded) {
                        SPDLOG_ERROR("Failed to decode instruction at {:x}", ip);
                        break;
                    }

                    // We want to not skip stack writes, but skip writes to external memory
                    auto any_write_to_non_rsp_reg = [](const INSTRUX& ix) {
                        if (ix.OperandsCount == 0 || !ix.Operands[0].Info.Memory.HasBase) {
                            return false;
                        }

                        return ix.Operands[0].Info.Memory.Base != NDR_RSP;
                    };

                    const auto writes_to_external_memory = decoded->MemoryAccess & ND_ACCESS_ANY_WRITE && any_write_to_non_rsp_reg(*decoded);

                    // Dont skip any calls as it could be the destructor
                    if (writes_to_external_memory && !std::string_view{decoded->Mnemonic}.starts_with("CALL")) {
                        SPDLOG_INFO("Skipping write to memory instruction at {:x} ({:x} bytes, landing at {:x})", ip, decoded->Length, ip + decoded->Length);
                        emu.ctx->Registers.RegRip += decoded->Length;
                        emu.ctx->Instruction = *decoded; // pseudo-emulate the instruction
                        ++emu.ctx->InstructionsCount;
                        prev_was_branch = false;
                        continue;
                    }

                    prev_was_branch = emu.ctx->InstructionsCount == 0 || emu.ctx->Instruction.BranchInfo.IsBranch;

                    if (prev_was_branch) {
                        SPDLOG_INFO("Branch!");
                    }
                } while(emu.emulate() == SHEMU_SUCCESS && emu.ctx->InstructionsCount < 50);

                if (found_destructor) {
                    break;
                }
            }

            auto& vtable_info = s_vtable_infos[vtable];

            vtable_info.as_console_command_index = destructor_index - 1;
            vtable_info.release_index = destructor_index;
            vtable_info.execute_index = destructor_index + 1;
            vtable_info.set_vtable_index = destructor_index + 1;
            auto potential_get_int_index = vtable_info.set_vtable_index + 1;

            bool already_skipped = false;

            // means this function is GetBool or something like that.
            if (is_vfunc_pattern(vtable[potential_get_int_index], "83 79")) {
                SPDLOG_INFO("GetBool detected, skipping ahead...");
                potential_get_int_index += 1;
            } else {
                utility::exhaustive_decode((uint8_t*)vtable[potential_get_int_index], 100, [&potential_get_int_index, &already_skipped](INSTRUX& ix, uintptr_t ip) -> utility::ExhaustionResult {
                    if (already_skipped) {
                        return utility::ExhaustionResult::BREAK;
                    }

                    // Only care about the main body of the function
                    if (std::string_view{ix.Mnemonic}.starts_with("CALL")) {
                        return utility::ExhaustionResult::STEP_OVER;
                    }
                    
                    const uint8_t* bytes = (uint8_t*)ip;

                    // setnz al
                    if (bytes[0] == 0x0F && bytes[1] == 0x95 && bytes[2] == 0xC0) {
                        SPDLOG_INFO("GetBool detected, skipping ahead...");
                        potential_get_int_index += 1;
                        already_skipped = true;
                        return utility::ExhaustionResult::BREAK;
                    }

                    // xor al, al
                    if (bytes[0] == 0x32 && bytes[1] == 0xC0) {
                        SPDLOG_INFO("GetBool detected, skipping ahead...");
                        potential_get_int_index += 1;
                        already_skipped = true;
                        return utility::ExhaustionResult::BREAK;
                    }

                    // mov al, 01
                    if (bytes[0] == 0xB0 && bytes[1] == 0x01) {
                        SPDLOG_INFO("GetBool detected, skipping ahead...");
                        potential_get_int_index += 1;
                        already_skipped = true;
                        return utility::ExhaustionResult::BREAK;
                    }

                    return utility::ExhaustionResult::CONTINUE;
                });
            }

            vtable_info.get_int_vtable_index = potential_get_int_index;
            vtable_info.get_float_vtable_index = vtable_info.get_int_vtable_index + 1;
            SPDLOG_INFO("Encountered final nullptr at index {}", *previous_nullptr_index);
            SPDLOG_INFO("IConsoleObject::AsConsoleCommand vtable index: {}", vtable_info.as_console_command_index);
            SPDLOG_INFO("IConsoleObject::Release vtable index: {}", vtable_info.release_index);
            SPDLOG_INFO("IConsoleVariable::Set vtable index: {}", vtable_info.set_vtable_index);
            SPDLOG_INFO("IConsoleVariable::GetInt vtable index: {}", vtable_info.get_int_vtable_index);
            SPDLOG_INFO("IConsoleVariable::GetFloat vtable index: {}", vtable_info.get_float_vtable_index);

            clear_failed_console_vtable_resolution((void*)vtable);
            return vtable_info;
        }
    }

    SPDLOG_ERROR("Failed to locate IConsoleVariable::Set vtable index!");
    mark_failed_console_vtable_resolution((void*)vtable);

    // TODO: verify that the destructor
    // hasnt been randomly inserted at the end
    // which will fuck everything up
    return std::nullopt;
}
}
