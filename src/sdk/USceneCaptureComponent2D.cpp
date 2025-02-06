#include "UObjectArray.hpp"

#include "USceneCaptureComponent2D.hpp"

namespace sdk {
UClass* USceneCaptureComponent2D::static_class() {
    static auto c = sdk::find_uobject<sdk::UClass>(L"Class /Script/Engine.SceneCaptureComponent2D");
    return c;
}
}