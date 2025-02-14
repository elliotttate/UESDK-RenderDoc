#pragma once

#include <cstdint>
#include <optional>

namespace sdk {
class FSceneInterface {
public:
    virtual ~FSceneInterface() = default;
};

class FScene : public FSceneInterface {
public:
    static bool update_offsets(FScene* scene);
    static void* get_vtable() {
        return s_vtable.has_value() ? (void*)*s_vtable : nullptr;
    }

public:
    virtual ~FScene() = default;

public:
    void increment_frame_count() {
        if (!s_frame_count_offset.has_value()) {
            return;
        }

        ++*(uint32_t*)((uintptr_t)this + *s_frame_count_offset);
    }

    void decrement_frame_count() {
        if (!s_frame_count_offset.has_value()) {
            return;
        }

        --*(uint32_t*)((uintptr_t)this + *s_frame_count_offset);
    }

    uint32_t get_frame_count() const {
        if (!s_frame_count_offset.has_value()) {
            return 0;
        }

        return *(uint32_t*)((uintptr_t)this + *s_frame_count_offset);
    }

    // used for velocity calcs.
    void start_frame() {
        if (!s_start_frame_vtable_index.has_value()) {
            return;
        }

        const auto fn = (void(*)(FScene*))(*(uintptr_t**)this)[*s_start_frame_vtable_index];
        fn(this);
    }


private:
    static inline bool s_attempted_update{false};
    static inline std::optional<uintptr_t> s_vtable{};
    static inline std::optional<uint32_t> s_start_frame_vtable_index{};
    static inline std::optional<uint32_t> s_increment_frame_count_vtable_index{};
    static inline std::optional<uint32_t> s_get_frame_count_vtable_index{};
    static inline std::optional<uint32_t> s_frame_count_offset{};
};
}