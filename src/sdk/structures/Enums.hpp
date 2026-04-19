// Generated with sdkgenny
#pragma once

#include <cstdint>

namespace ue {
enum class EControllerHand : uint8_t {
    Left = 0,
    Right = 1,
    AnyHand = 2,
    Pad = 3,
    ExternalCamera = 4,
    Gun = 5,
    HMD = 6,
    Chest = 7,
    LeftShoulder = 8,
    RightShoulder = 9,
    LeftElbow = 10,
    RightElbow = 11,
    Waist = 12,
    LeftKnee = 13,
    RightKnee = 14,
    LeftFoot = 15,
    RightFoot = 16,
    Special = 17,
    ControllerHand_Count = 18,
};

enum class ETrackingStatus : uint8_t {
    NotTracked = 0,
    InertialOnly = 1,
    Tracked = 2,
    ETrackingStatus_MAX = 3,
}; 

enum class EXRSpaceType : uint8_t {
    UnrealWorldSpace = 0,
    XRTrackingSpace = 1,
};

enum class EXRControllerPoseType : uint8_t {
    Aim = 0,
    Grip = 1,
    Palm = 2,
};
}
