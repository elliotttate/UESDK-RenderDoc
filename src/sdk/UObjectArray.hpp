#pragma once

#include <string>
#include <cstdint>
#include "UObjectBase.hpp"

namespace sdk {
UObjectBase* find_uobject(const std::wstring& full_name, bool cached = true);

template<typename T>
T* find_uobject(const std::wstring& full_name, bool cached = true) {
    return (T*)find_uobject(full_name, cached);
}

struct FUObjectItem {
    alignas(void*) uint8_t data[0x20]{};

    UObjectBase* get_object() const;
    uint32_t get_flags() const;
    volatile uint32_t* get_flags_ptr() const;
};

struct FUObjectArray {
    static FUObjectArray* get();

    static bool is_chunked() {
        return s_is_chunked;
    }

    static bool is_inlined() {
        return s_is_inlined_array;
    }

    static size_t get_objects_offset() {
        return OBJECTS_OFFSET;
    }

    static size_t get_item_distance() {
        return s_item_distance;
    }

    static size_t get_item_object_offset() {
        return s_item_object_offset;
    }

    static size_t get_item_flags_offset() {
        return s_item_flags_offset;
    }

    int32_t get_object_count() {
        if (s_is_inlined_array) {
            constexpr auto offs = OBJECTS_OFFSET + (MAX_INLINED_CHUNKS * sizeof(void*));
            return *(int32_t*)((uintptr_t)this + offs);
        }

        if (s_is_chunked) {
            constexpr auto offs = OBJECTS_OFFSET + sizeof(void*) + sizeof(void*) + 0x4;
            return *(int32_t*)((uintptr_t)this + offs);
        }

        return *(int32_t*)((uintptr_t)this + OBJECTS_OFFSET + 0x8);
    }

    FUObjectItem* get_object(int32_t index) {
        if (index < 0) {
            return nullptr;
        }

        if (s_is_inlined_array) {
            const auto chunk_index = index / OBJECTS_PER_CHUNK_INLINED;
            const auto chunk_offset = index % OBJECTS_PER_CHUNK_INLINED;
            const auto chunk = *(void**)((uintptr_t)get_objects_ptr() + (chunk_index * sizeof(void*)));

            if (chunk == nullptr) {
                return nullptr;
            }

            return (FUObjectItem*)((uintptr_t)chunk + (chunk_offset * s_item_distance));
        }

        if (s_is_chunked) {
            const auto chunk_index = index / s_custom_objects_per_chunk;
            const auto chunk_offset = index % s_custom_objects_per_chunk;
            const auto chunk = *(void**)((uintptr_t)get_objects_ptr() + (chunk_index * sizeof(void*)));

            if (chunk == nullptr) {
                return nullptr;
            }

            return (FUObjectItem*)((uintptr_t)chunk + (chunk_offset * s_item_distance));
        }

        return (FUObjectItem*)((uintptr_t)get_objects_ptr() + (index * s_item_distance));
    }

    void* get_objects_ptr() {
        if (s_is_inlined_array) {
            return (void*)((uintptr_t)this + OBJECTS_OFFSET);
        }

        void* ptr = *(void**)((uintptr_t)this + OBJECTS_OFFSET);

        if ((uintptr_t)ptr & 1) {
            ptr = (void*)((uintptr_t)ptr & ~uintptr_t(1));
        }

        return ptr;
    }

public:
    // for <= 4.10
    constexpr static inline auto MAX_INLINED_CHUNKS =  ((8 * 1024 * 1024) + 16384 - 1) / 16384;
    constexpr static inline auto OBJECTS_PER_CHUNK_INLINED = 16384;

    // for some newer versions
    constexpr static inline auto OBJECTS_PER_CHUNK = 64 * 1024;

private:
    // has remained true for a long time
    constexpr static inline auto OBJECTS_OFFSET = 0x10;

    static inline bool s_is_chunked{false};
    static inline bool s_is_inlined_array{false};
    static inline bool s_uses_different_chunk_size{false};
    static inline uint32_t s_custom_objects_per_chunk{OBJECTS_PER_CHUNK};
    static inline int32_t s_item_distance{sizeof(FUObjectItem)}; // bruteforced later for older versions
    static inline size_t s_item_object_offset{0};
    static inline size_t s_item_flags_offset{sizeof(void*)};
};

inline UObjectBase* FUObjectItem::get_object() const {
    return *reinterpret_cast<UObjectBase* const*>(reinterpret_cast<const uint8_t*>(this) + FUObjectArray::get_item_object_offset());
}

inline uint32_t FUObjectItem::get_flags() const {
    return *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(this) + FUObjectArray::get_item_flags_offset());
}

inline volatile uint32_t* FUObjectItem::get_flags_ptr() const {
    return reinterpret_cast<volatile uint32_t*>(reinterpret_cast<uint8_t*>(const_cast<FUObjectItem*>(this)) + FUObjectArray::get_item_flags_offset());
}
}
