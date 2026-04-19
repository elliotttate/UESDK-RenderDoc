#pragma once

#include <cstddef>
#include <cstdint>

#include <sdk/Math.hpp>
#include <sdk/FName.hpp>
#include <sdk/StereoStuff.hpp>

#include "Enums.hpp"
#include "FGuid.hpp"

namespace ue4_27 {
struct FXRDeviceId {
    sdk::FName SystemName{};
    int32_t DeviceID{};
};

#pragma pack(push, 1)
struct FXRMotionControllerData {
    bool bValid; // 0x0
    char pad_1[0x3];
    sdk::FName DeviceName; // 0x4
    char pad_c[0x10];
    uint8_t DeviceVisualType; // 0x1c
    ue::EControllerHand HandIndex; // 0x1d
    ue::ETrackingStatus TrackingStatus; // 0x1e
    char pad_1f[0x1];
    glm::vec3 GripPosition; // 0x20
    char pad_2c[0x4];
    Quat<float> GripRotation; // 0x30
    glm::vec3 AimPosition; // 0x40
    char pad_4c[0x4];
    Quat<float> AimRotation; // 0x50
    char pad_60[0x30];
    char pad_91[0xf];
}; // Size: 0xa0
#pragma pack(pop)
}

namespace ue5_7 {
#pragma pack(push, 1)
struct FXRMotionControllerState {
    bool bValid; // 0x00
    char pad_1[0x3];
    sdk::FName DeviceName; // 0x04
    char pad_c[0x4];
    ue::FGuid ApplicationInstanceID; // 0x10
    ue::EXRSpaceType XRSpaceType; // 0x20
    ue::EControllerHand Hand; // 0x21
    ue::ETrackingStatus TrackingStatus; // 0x22
    ue::EXRControllerPoseType XRControllerPoseType; // 0x23
    char pad_24[0x4];
    glm::vec<3, double> ControllerLocation; // 0x28
    Quat<double> ControllerRotation; // 0x40
    glm::vec<3, double> GripUnrealSpaceLocation; // 0x60
    char pad_78[0x8];
    Quat<double> GripUnrealSpaceRotation; // 0x80
}; // Size: 0xa0
#pragma pack(pop)
static_assert(sizeof(FXRMotionControllerState) == 0xa0);
static_assert(offsetof(FXRMotionControllerState, ControllerLocation) == 0x28);
static_assert(offsetof(FXRMotionControllerState, ControllerRotation) == 0x40);
static_assert(offsetof(FXRMotionControllerState, GripUnrealSpaceLocation) == 0x60);
static_assert(offsetof(FXRMotionControllerState, GripUnrealSpaceRotation) == 0x80);
}
