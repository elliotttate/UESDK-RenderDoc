#pragma once

#include "UClass.hpp"
#include "UTexture.hpp"
#include "UWorld.hpp"

namespace sdk {
class UKismetRenderingLibrary : public UObject {
public:
    static UClass* static_class();
    static UKismetRenderingLibrary* get();

public:
    UTexture* create_render_target_2d(sdk::UWorld* world, uint32_t width, uint32_t height, uint8_t format, const float color[4], bool create_mips = false);
};
}