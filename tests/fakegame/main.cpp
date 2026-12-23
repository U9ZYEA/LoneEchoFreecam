// Integration harness.
//
// Loads the fake runtime, loads LEFreecam.dll into this same process (identical
// to injection from the freecam's point of view), drives the render loop, and
// walks a session: fly forward, disable, re-enable, reset. Each step checks what
// the engine would actually have read.
//
// Exits 0 on success.

#include "ovr_shim.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <iterator>
#include <string>

namespace {

constexpr int kSettleFrames = 30;
constexpr int kHoldFrames = 60;
constexpr int kDecayFrames = 40;
constexpr int kFrameMs = 16;

HMODULE g_fakeOvr = nullptr;
HMODULE g_freecam = nullptr;
shim::GetTrackingStateFn g_getTracking = nullptr;

using GetTrackingSensorFn = shim::TrackingState (*)(void* session, double absTime,
                                                    int latencyMarker, void* sensorData);
GetTrackingSensorFn g_getTrackingSensor = nullptr;

void pumpMessages()
{
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

void sendKey(WORD vk, bool down)
{
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    input.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
    SendInput(1, &input, sizeof(input));
}

// One call per frame, exactly like the engine would make.
void pump(int frames)
{
    for (int i = 0; i < frames; ++i) {
        (void)g_getTracking(nullptr, 0.0, 0);
        pumpMessages();
        Sleep(kFrameMs);
    }
}

// A real press and release with frames in between, so the freecam's rising-edge
// detector sees both halves.
void tap(WORD vk)
{
    sendKey(vk, true);
    pump(3);
    sendKey(vk, false);
    pump(3);
}

shim::Vector3f headOf()
{
    const shim::TrackingState state = g_getTracking(nullptr, 0.0, 0);
    return state.HeadPose.ThePose.Position;
}

shim::Vector3f handOf()
{
    const shim::TrackingState state = g_getTracking(nullptr, 0.0, 0);
    return state.HandPoses[0].ThePose.Position;
}

std::wstring selfDirectory()
{
    wchar_t buffer[MAX_PATH * 4] = {};
    const DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0) {
        return {};
    }
    std::wstring full(buffer, length);
    const std::size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : full.substr(0, slash);
}

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

bool check(const char* label, bool condition)
{
    std::printf("%-52s %s\n", label, condition ? "ok" : "FAIL");
    return condition;
}

bool approx(float a, float b, float tolerance)
{
    return std::fabs(a - b) < tolerance;
}

}

int main()
{
    bool passed = true;
    const std::wstring directory = selfDirectory();

    // The freecam polls GetModuleHandleW until this shows up, so load it first.
    g_fakeOvr = LoadLibraryW((directory + L"\\LibOVRRT64_1.dll").c_str());
    passed &= check("fake LibOVRRT64_1.dll loaded", g_fakeOvr != nullptr);
    if (g_fakeOvr == nullptr) {
        std::printf("SELFTEST FAILED\n");
        return 1;
    }

    g_getTracking = reinterpret_cast<shim::GetTrackingStateFn>(
        GetProcAddress(g_fakeOvr, "ovr_GetTrackingState"));
    passed &= check("ovr_GetTrackingState resolved", g_getTracking != nullptr);
    if (g_getTracking == nullptr) {
        std::printf("SELFTEST FAILED\n");
        return 1;
    }

    g_getTrackingSensor = reinterpret_cast<GetTrackingSensorFn>(
        GetProcAddress(g_fakeOvr, "ovr_GetTrackingStateWithSensorData"));
    passed &= check("ovr_GetTrackingStateWithSensorData resolved",
                    g_getTrackingSensor != nullptr);
    if (g_getTrackingSensor == nullptr) {
        std::printf("SELFTEST FAILED\n");
        return 1;
    }

    // A real window of our own so the synthetic keypress has somewhere to land.
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = &windowProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = L"LEFreecamHarness";
    RegisterClassExW(&windowClass);

    HWND hwnd = CreateWindowExW(0, L"LEFreecamHarness", L"LEFreecam harness",
                                WS_OVERLAPPEDWINDOW, 40, 40, 420, 160,
                                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (hwnd != nullptr) {
        ShowWindow(hwnd, SW_SHOW);
        BringWindowToTop(hwnd);

        // A background process cannot take the foreground on its own. Borrow the
        // foreground thread's input queue for the length of the call, then let go.
        const HWND foreground = GetForegroundWindow();
        const DWORD foregroundThread = foreground != nullptr
                                           ? GetWindowThreadProcessId(foreground, nullptr)
                                           : 0;
        const DWORD selfThread = GetCurrentThreadId();
        const bool attached = foregroundThread != 0 && foregroundThread != selfThread &&
                              AttachThreadInput(foregroundThread, selfThread, TRUE) != FALSE;

        SetForegroundWindow(hwnd);
        SetFocus(hwnd);

        if (attached) {
            AttachThreadInput(foregroundThread, selfThread, FALSE);
        }
        pumpMessages();
    }
    const bool haveForeground = hwnd != nullptr && GetForegroundWindow() == hwnd;
    std::printf("%-52s %s\n", "harness owns the foreground window",
                haveForeground ? "ok" : "skipped");

    g_freecam = LoadLibraryW((directory + L"\\LEFreecam.dll").c_str());
    passed &= check("LEFreecam.dll loaded", g_freecam != nullptr);
    if (g_freecam == nullptr) {
        std::printf("SELFTEST FAILED\n");
        return 1;
    }

    // Let the freecam worker spot the runtime and install the detour.
    Sleep(400);
    pump(2);

    const shim::Vector3f body = headOf();
    const shim::Vector3f handRest = handOf();
    passed &= check("pose passes through before any input",
                    approx(body.x, 0.0f, 0.001f) && approx(body.y, 1.6f, 0.001f) &&
                        approx(body.z, 0.0f, 0.001f));

    pump(kSettleFrames);

    if (haveForeground) {
        sendKey('W', true);
        pump(kHoldFrames);
        sendKey('W', false);
        pump(kDecayFrames);
    }

    const shim::Vector3f moved = headOf();
    const shim::Vector3f handMoved = handOf();

    if (haveForeground) {
        passed &= check("head pose flew forward on W", moved.z < -1.0f);
        passed &= check("head held its height", approx(moved.y, body.y, 0.01f));
        passed &= check("hand pose followed the same delta",
                        approx(handMoved.z - handRest.z, moved.z - body.z, 0.01f));

        // The sensor variant is implemented on top of the plain export in this
        // stand-in, exactly as the runtime may do. One offset, not two.
        const shim::TrackingState viaSensor = g_getTrackingSensor(nullptr, 0.0, 0, nullptr);
        passed &= check("nested sensor-export call applies one offset only",
                        approx(viaSensor.HeadPose.ThePose.Position.z, moved.z, 0.001f));

        tap(VK_INSERT);
        const shim::Vector3f disabled = headOf();
        passed &= check("Insert returns the real head pose",
                        approx(disabled.z, body.z, 0.001f));

        tap(VK_INSERT);
        const shim::Vector3f reenabled = headOf();
        passed &= check("Insert again restores the freecam position",
                        approx(reenabled.z, moved.z, 0.02f));

        tap(VK_DELETE);
        const shim::Vector3f reset = headOf();
        passed &= check("Delete snaps back to the body",
                        approx(reset.z, body.z, 0.001f));
    }

    std::printf("body_z=%.3f moved_z=%.3f hand_delta=%.3f\n",
                body.z, moved.z, handMoved.z - handRest.z);

    if (hwnd != nullptr) {
        DestroyWindow(hwnd);
    }

    std::printf("\n%s\n", passed ? "SELFTEST OK" : "SELFTEST FAILED");
    return passed ? 0 : 1;
}
