#pragma once

#include <cstddef>

#include "vecmath.h"

namespace le {

// ovrPosef is Orientation (16 B) then Position (12 B) -- in that order, in every
// Oculus SDK 1.x build. The override only ever rewrites these 28 bytes.
struct OvrPose {
    Quat orientation;
    Vec3 position;
};
static_assert(sizeof(OvrPose) == 28, "ovrPosef must stay 28 bytes");

// ovrTrackingState always opens with ovrPoseStatef HeadPose, so bytes 0..27 are
// stable no matter which SDK the installed runtime was built against. This is
// the only offset the camera override depends on.
inline constexpr std::size_t kHeadPoseOffset = 0;

// The hand array sits after HeadPose and StatusFlags, and its exact position
// moved when CalibratedOrigin was appended. Rather than pin a constant per SDK,
// the freecam scans this window for two unit quaternions 88 bytes apart whose
// positions sit near the head. Every read below stays inside the smallest
// shipped ovrTrackingState (280 bytes): 152 + 88 + 28 = 268.
inline constexpr std::size_t kHandPoseScanStart = 92;
inline constexpr std::size_t kHandPoseScanEnd = 152;
inline constexpr std::size_t kHandPoseStride = 88;   // sizeof(ovrPoseStatef)

}
