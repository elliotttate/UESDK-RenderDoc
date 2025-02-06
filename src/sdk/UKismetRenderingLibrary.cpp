#include "UObjectArray.hpp"

#include "UKismetRenderingLibrary.hpp"

namespace sdk {
UKismetRenderingLibrary* UKismetRenderingLibrary::get() {
    return static_class()->get_class_default_object<UKismetRenderingLibrary>();
}

sdk::UClass* UKismetRenderingLibrary::static_class() {
    return sdk::find_uobject<sdk::UClass>(L"Class /Script/Engine.KismetRenderingLibrary");
}
}