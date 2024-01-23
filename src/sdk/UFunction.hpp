#pragma once

#include "UClass.hpp"

namespace sdk {
class UFunction : public UStruct {
public:
    static UClass* static_class();
    static void update_offsets();

    using NativeFunction = void(*)(sdk::UObject*, void*, void*);
    NativeFunction get_native_function() const {
        return *(NativeFunction*)((uintptr_t)this + s_native_function_offset);
    }

    uint32_t get_function_flags() const {
        return *(uint32_t*)((uintptr_t)this + s_function_flags_offset);
    }

private:
    // Updated separately
    static inline uint32_t s_native_function_offset{0x0};

    static inline bool s_attempted_update_offsets{false};
    static inline uint32_t s_function_flags_offset{0x0}; // idk

    friend class UStruct;
};
}