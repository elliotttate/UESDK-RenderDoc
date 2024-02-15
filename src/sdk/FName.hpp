#pragma once

#include <optional>
#include <cstdint>
#include <string_view>

#include "TArray.hpp"

namespace sdk {
enum EFindName {
    Find,
    Add
};

struct FName {
    using ConstructorFn = void* (*)(FName*, const wchar_t*, uint32_t);
    static std::optional<ConstructorFn> get_constructor();

    using ToStringFn = TArray<wchar_t>* (*)(const FName*, TArray<wchar_t>*);
    static std::optional<ToStringFn> get_to_string();

    FName() 
    {
        
    }
    FName(std::wstring_view name, EFindName find_type = EFindName::Add);
    std::wstring to_string() const;

    // Version meant to be used when bruteforcing through memory
    // usually through UObjectArray initialization
    // Has some extra checks to make sure we don't crash when calling to_string
    // In some games ToString crashes even with a try-catch so this is the best we can do
    std::wstring to_string_no_numbers() const {
        if (this->a1 == 0) {
            return L"None";
        }

        if (this->a1 != this->a2) {
            if (this->a2 != 0) {
                return L"None";
            }
        }

        const auto block_index = (uint32_t)(this->a1 >> 16);
        
        // uhh if this happens we will cause a crash that is unrecoverable
        // even with a try-catch
        if (block_index > (1 << 13)) {
            return L"None";
        }

        return to_string();
    }

    int32_t a1{0};
    int32_t a2{0};
};
}