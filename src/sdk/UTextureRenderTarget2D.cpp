#include "UObjectArray.hpp"

#include "UTextureRenderTarget2D.hpp"

namespace sdk {
UClass* UTextureRenderTarget2D::static_class() {
    return sdk::find_uobject<sdk::UClass>(L"Class /Script/Engine.TextureRenderTarget2D");
}

FTextureRenderTargetResource* UTextureRenderTarget2D::GetRenderTargetResource() const {
    auto mutable_this = const_cast<UTextureRenderTarget2D*>(this);

    if (!mutable_this) {
        return nullptr;
    }

    if (!UTexture::update_render_resource_offset_texture2d(mutable_this)) {
        return nullptr;
    }

    auto resource = get_resource();

    if (resource == nullptr) {
        return nullptr;
    }

    auto render_target_resource = static_cast<FTextureRenderTargetResource*>(resource);

    FTextureRenderTargetResource::update_render_target_vtable_offset(render_target_resource);

    return render_target_resource;
}
}
