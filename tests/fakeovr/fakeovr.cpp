// Stand-in for the Oculus runtime. Exports one function with the same name,
// signature, calling convention and struct layout as the real thing, so the
// freecam's detour can be exercised without a headset or a copy of the game.

#include "ovr_shim.h"

#include <windows.h>

namespace {

constexpr float kHeadHeight = 1.6f;
constexpr float kHandDrop = 0.2f;
constexpr float kHandSpread = 0.2f;

}

extern "C" __declspec(dllexport) shim::TrackingState
ovr_GetTrackingState(void* session, double absTime, int latencyMarker)
{
    (void)session;
    (void)absTime;
    (void)latencyMarker;

    shim::TrackingState state{};
    const shim::Quatf identity{ 0.0f, 0.0f, 0.0f, 1.0f };

    state.HeadPose.ThePose.Orientation = identity;
    state.HeadPose.ThePose.Position = { 0.0f, kHeadHeight, 0.0f };

    state.CalibratedOrigin.Orientation = identity;
    state.CalibratedOrigin.Position = { 0.0f, 0.0f, 0.0f };

    state.HandPoses[0].ThePose.Orientation = identity;
    state.HandPoses[0].ThePose.Position = { -kHandSpread, kHeadHeight - kHandDrop, -0.3f };

    state.HandPoses[1].ThePose.Orientation = identity;
    state.HandPoses[1].ThePose.Position = { kHandSpread, kHeadHeight - kHandDrop, -0.3f };

    return state;
}

// The real runtime ships both exports, and the sensor variant is free to be
// implemented on top of the plain one. Reproducing that here is the point: a
// freecam that offsets at every stack level would move the camera twice.
extern "C" __declspec(dllexport) shim::TrackingState
ovr_GetTrackingStateWithSensorData(void* session, double absTime, int latencyMarker,
                                   void* sensorData)
{
    (void)sensorData;
    return ovr_GetTrackingState(session, absTime, latencyMarker);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}
