#pragma once

#include <cstdint>

namespace sdk {
class FCommandLine {
public:
    static wchar_t* get();
    static bool set(const wchar_t* cmd);

private:
    static void update_set();

    using SetFn = bool(*)(const wchar_t*);
    static inline SetFn s_set_fn{ nullptr };
    static inline bool* s_is_initialized{ nullptr };
};
}