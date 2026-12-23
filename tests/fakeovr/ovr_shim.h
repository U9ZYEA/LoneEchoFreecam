#pragma once

#include <cstddef>
#include <cstdint>

// The real ovrTrackingState from Oculus SDK 1.x, field for field, including the
// position of CalibratedOrigin at the end. Kept byte-exact so the stand-in
// runtime exercises the same layout the freecam's scan has to cope with.

namespace shim {

struct Vector3f {
    float x, y, z;
};

struct Quatf {
    float x, y, z, w;
};

struct Posef {
    Quatf    Orientation;
    Vector3f Position;
};

struct PoseStatef {
    Posef    ThePose;
    Vector3f AngularVelocity;
    Vector3f LinearVelocity;
    Vector3f AngularAcceleration;
    Vector3f LinearAcceleration;
    double   TimeSamples;
};

struct TrackingState {
    PoseStatef    HeadPose;
    unsigned int  StatusFlags;
    PoseStatef    HandPoses[2];
    unsigned int  HandStatusFlags[2];
    Posef         CalibratedOrigin;
};

static_assert(sizeof(Posef) == 28, "ovrPosef must be 28 bytes");
static_assert(sizeof(PoseStatef) == 88, "ovrPoseStatef must be 88 bytes");
static_assert(offsetof(TrackingState, HandPoses) == 96, "HandPoses follows StatusFlags on an 8-byte boundary");
static_assert(sizeof(TrackingState) == 312, "ovrTrackingState with CalibratedOrigin is 312 bytes");

using GetTrackingStateFn = TrackingState (*)(void* session, double absTime, int latencyMarker);

}
