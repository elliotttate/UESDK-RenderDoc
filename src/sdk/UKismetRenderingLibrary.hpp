#pragma once

#include "UClass.hpp"

namespace sdk {
class UKismetRenderingLibrary : public UObject {
public:
    static UClass* static_class();
    static UKismetRenderingLibrary* get();
};
}