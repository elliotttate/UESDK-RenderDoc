#pragma once

#include "UClass.hpp"
#include "FTextureResource.hpp"

namespace sdk {
class UTexture : public UObject {
public:
    static UClass* static_class();

    // Must be called on render thread
    // UTexture must also hold a 2D texture underneath
    // as that is the vtable we know
    static bool update_render_resource_offset_texture2d(UTexture* tex);

public:
    FTextureResource* get_resource() const {
        if (!s_render_resource_offset) {
            return nullptr;
        }

        return *(FTextureResource**)((uintptr_t)this + s_render_resource_offset.value());
    }

    FRHITexture2D* get_texture_rhi() const {
        const auto resource = get_resource();

        if (resource == nullptr) {
            return nullptr;
        }

        return resource->get_texture_rhi();
    }

protected:
    static inline std::optional<uint32_t> s_render_resource_offset{};
};
}