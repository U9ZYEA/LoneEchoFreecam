#include "freecam.h"

#include "log.h"
#include "ovrtypes.h"

#include <cmath>
#include <cstring>
#include <windows.h>

namespace le {
namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kDegToRad = kPi / 180.0f;

// Long enough to survive a frame at 90 Hz, short enough that the hand comes back out.
constexpr float kPressSeconds = 0.12f;

// Lone Echo's OVR camera code keeps the FOV tans it renders with in the exe's .data:
// left eye at +0x14B5DF0, right at +0x14B5E00, plus a third copy at +0x14B5E10. The
// projection builder at exe+0x2632C0 and the per-eye matrix builder at exe+0x264830 read
// these live every frame, so scaling them changes the actual rendered projection.
constexpr std::uintptr_t kEngineFovGlobalsRva = 0x14B5DF0;
constexpr int kEngineFovFloats = 12;

// Out-of-bounds reboot script (RAD script DLL, loaded only while a level is active).
// Its event entry point at RVA 0x98c0 compares the incoming event hash against
// evt_out_of_bounds_kill, evt_player_left_play_space and evt_player_reentered_play_space
// and schedules the warning/countdown thread. Returning immediately from it leaves the
// script loaded but deaf to all three, so leaving the mission area never reboots.
constexpr wchar_t kOobScriptModule[] = L"d8687fc7900a0df4.dll";
constexpr std::uintptr_t kOobEventEntryRva = 0x98c0;
constexpr std::uint8_t kOobEventEntryPrologue[10] = {
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20
};

// PlayerNav pose sync in loneecho.exe (function at RVA 0x5197a0). After the physics body
// has been resolved at a wall, this site shifts the rig transform T410 by
// (body head pos - composed head pos), pinning the composed world pose at the wall while
// the local tracked pose keeps growing. Skipping these three stores while phase is active
// leaves T410 alone, so the nav tick writes the composed pose straight through geometry.
// The site is three consecutive movss stores totalling 14 bytes; the next instruction is
// at +14. The gate stub clobbers only RAX and flags, neither of which is live there.
constexpr std::uintptr_t kPhaseSyncSiteRva = 0x519A2D;
constexpr std::uint8_t kPhaseSyncOriginal[14] = {
    0xF3, 0x0F, 0x11, 0x03, 0xF3, 0x0F, 0x11, 0x4B, 0x04, 0xF3, 0x0F, 0x11, 0x53, 0x08
};
volatile LONG g_phaseSkip = 0;

bool fovBasePlausible(const float* values)
{
    // Only the two eye FOVs have to look sane; the third copy may be zero on some builds.
    for (int i = 0; i < 8; ++i) {
        if (!std::isfinite(values[i]) || values[i] < 0.05f || values[i] > 12.0f) {
            return false;
        }
    }
    return true;
}

float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

// The hand pose Lone Echo reads as "pointing down this direction": yaw about the world
// up axis, then pitch. Shared by the pointer hand and the manual hand placement so both
// present the same grip orientation to the engine.
Quat facingAlong(Vec3 aim)
{
    aim = normalize(aim);
    return qmul(qyaw(std::atan2(-aim.x, -aim.z)),
                qpitch(std::asin(clampf(aim.y, -1.0f, 1.0f))));
}

Vec3 clampLength(Vec3 v, float limit)
{
    const float len = length(v);
    if (len > limit && len > 1e-6f) {
        return v * (limit / len);
    }
    return v;
}

std::int64_t qpcNow()
{
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

double qpcSeconds(std::int64_t delta)
{
    static const double frequency = [] {
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        return value.QuadPart > 0 ? static_cast<double>(value.QuadPart) : 1.0;
    }();
    return static_cast<double>(delta) / frequency;
}

// The wheel is the one axis a keyboard cannot give, and Windows has no polling call for
// it, so it arrives through a low-level mouse hook. WH_MOUSE_LL needs the installing
// thread to pump messages, which is why it gets one of its own; the callback never
// swallows an event -- it only counts notches and hands them to the camera.
HHOOK  g_mouseHook = nullptr;
HANDLE g_mouseThread = nullptr;

LRESULT CALLBACK mouseHookProc(int code, WPARAM wparam, LPARAM lparam)
{
    if (code == HC_ACTION && wparam == WM_MOUSEWHEEL) {
        const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lparam);
        const int delta = static_cast<short>(HIWORD(info->mouseData));
        if (delta != 0) {
            Freecam::get().addWheel(delta > 0 ? 1 : -1);
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

DWORD WINAPI mouseThreadProc(void*)
{
    g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, &mouseHookProc,
                                    GetModuleHandleW(nullptr), 0);
    if (g_mouseHook == nullptr) {
        logLine("[freecam] wheel hook failed, error %lu", GetLastError());
    }

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        // The hook runs from this thread's pump; there is nothing to dispatch.
    }

    if (g_mouseHook != nullptr) {
        UnhookWindowsHookEx(g_mouseHook);
        g_mouseHook = nullptr;
    }
    return 0;
}

void startWheelHook()
{
    if (g_mouseThread != nullptr) {
        return;
    }
    g_mouseThread = CreateThread(nullptr, 0, &mouseThreadProc, nullptr, 0, nullptr);
}

void stopWheelHook()
{
    if (g_mouseThread == nullptr) {
        return;
    }
    // WM_QUIT with no destination ends the thread's GetMessage wait.
    PostThreadMessageW(GetThreadId(g_mouseThread), WM_QUIT, 0, 0);
    WaitForSingleObject(g_mouseThread, 2000);
    CloseHandle(g_mouseThread);
    g_mouseThread = nullptr;
}

}

Freecam& Freecam::get()
{
    static Freecam instance;
    return instance;
}

void Freecam::init(const std::wstring& dir)
{
    std::wstring path = dir;
    if (!path.empty() && path.back() != L'\\') {
        path.push_back(L'\\');
    }
    path += L"freecam.ini";

    m_configPath = path;
    m_configFile.setPath(path);
    m_configFile.ensureExists();
    m_configFile.reloadIfChanged();

    m_config = m_configFile.value();
    m_enabled = m_config.enabled;
    m_bodyFollow = m_config.handFollow;
    m_pointer = m_config.pointer;
    m_pointerReach = m_config.pointerReach;
    m_zoom = m_config.zoom;
    m_speed = m_config.speed;
    m_handsBack = false;
    m_leftHandManual = false;
    m_rightHandManual = false;
    m_armPose = false;
    m_armSwipe = false;
    m_armSwipeStart = 0;
    m_phase = m_config.phase;
    g_phaseSkip = m_phase ? 1 : 0;
    m_phasePatched = false;
    m_phaseUnsupported = false;
    m_lastPhaseCheck = 0;
    m_phaseBlock = nullptr;
    m_statusPhase.store(m_phase);
    m_statusPhaseReady.store(false);
    m_lastNoclipCheck = 0;
    m_leftHandInit = false;
    m_rightHandInit = false;
    m_leftHandLocal = Vec3{};
    m_rightHandLocal = Vec3{};
    m_fovLive = 1.0f;
    m_fovBaseCaptured = false;
    m_fovBase.fill(0.0f);
    m_lastCounter = qpcNow();
    m_lastConfigCheck = m_lastCounter;

    m_statusBody.store(m_bodyFollow);
    m_statusOsd.store(m_config.osd);
    m_statusReach.store(m_pointerReach);
    m_statusHandsBack.store(false);
    m_statusLeftManual.store(false);
    m_statusRightManual.store(false);
    m_statusArmPose.store(false);
    m_statusArmSwipe.store(false);
    startWheelHook();
    logLine("[freecam] ready, config %ls", path.c_str());
}

void Freecam::shutdown()
{
    stopWheelHook();
    removePhase();
    m_velocity = Vec3{};
}

void Freecam::addWheel(int notches)
{
    m_wheelNotches.fetch_add(notches, std::memory_order_relaxed);
}

bool Freecam::pressed(int vk)
{
    if (vk <= 0 || vk > 0xFF) {
        return false;
    }
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

bool Freecam::gripHeld() const
{
    // Shared VK with the left-hand manual toggle: Shift+apostrophe is the quote key
    // (both-hand grip), bare apostrophe toggles left-hand movement.
    const bool shift = (GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0 ||
                       (GetAsyncKeyState(VK_RSHIFT) & 0x8000) != 0;
    return shift && (GetAsyncKeyState(m_config.hotkeyGrip) & 0x8000) != 0;
}

bool Freecam::leftGripHeld() const
{
    return (GetAsyncKeyState(m_config.hotkeyGripLeft) & 0x8000) != 0;
}

bool Freecam::rightGripHeld() const
{
    return (GetAsyncKeyState(m_config.hotkeyGripRight) & 0x8000) != 0;
}

bool Freecam::menuHeld() const
{
    return (GetAsyncKeyState(m_config.hotkeyMenu) & 0x8000) != 0;
}

bool Freecam::leftThumbHeld() const
{
    return (GetAsyncKeyState(m_config.hotkeyLThumb) & 0x8000) != 0;
}

bool Freecam::leftTriggerHeld() const
{
    return (GetAsyncKeyState(m_config.hotkeyLTrigger) & 0x8000) != 0;
}

bool Freecam::rightTriggerHeld() const
{
    return (GetAsyncKeyState(m_config.hotkeyRTrigger) & 0x8000) != 0;
}

bool Freecam::rightThumbHeld() const
{
    return (GetAsyncKeyState(m_config.hotkeyRThumb) & 0x8000) != 0;
}

bool Freecam::rightShoulderHeld() const
{
    return (GetAsyncKeyState(m_config.hotkeyRShoulder) & 0x8000) != 0;
}

bool Freecam::leftHandManual() const
{
    return m_statusLeftManual.load();
}

bool Freecam::rightHandManual() const
{
    return m_statusRightManual.load();
}

void Freecam::applyEngineFov()
{
    auto* base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
    if (base == nullptr) {
        return;
    }
    auto* eyeTans = reinterpret_cast<float*>(base + kEngineFovGlobalsRva);

    if (!m_fovBaseCaptured) {
        if (!fovBasePlausible(eyeTans)) {
            return;
        }
        for (int i = 0; i < kEngineFovFloats; ++i) {
            m_fovBase[static_cast<std::size_t>(i)] = eyeTans[i];
        }
        m_fovBaseCaptured = true;
        logLine("[freecam] engine fov base L %.3f/%.3f/%.3f/%.3f R %.3f/%.3f/%.3f/%.3f",
                m_fovBase[0], m_fovBase[1], m_fovBase[2], m_fovBase[3],
                m_fovBase[4], m_fovBase[5], m_fovBase[6], m_fovBase[7]);
    }

    const float scale = m_fovLive;
    // The engine reads these every frame from its render thread while this runs on the
    // tracking thread, so the writes only land when the scale actually moves. Rewriting
    // the same twelve floats sixty times a second bought nothing and kept the line dirty.
    if (scale == m_fovApplied) {
        return;
    }
    for (int i = 0; i < kEngineFovFloats; ++i) {
        eyeTans[i] = m_fovBase[static_cast<std::size_t>(i)] * scale;
    }
    m_fovApplied = scale;
}

void Freecam::stowHands(std::uint8_t* state, const Vec3& headPosition, Quat headOrientation)
{
    if (!m_handsBack || m_handOffset == 0 || state == nullptr) {
        return;
    }
    const Vec3 side = qright(headOrientation);
    const Vec3 anchor = headPosition - qforward(headOrientation) * m_config.handsBackDistance
                        - Vec3{ 0.0f, m_config.handsBackDrop, 0.0f };
    for (int i = 0; i < 2; ++i) {
        auto* hand = reinterpret_cast<OvrPose*>(
            state + m_handOffset + static_cast<std::size_t>(i) * kHandPoseStride);
        if (!quatPlausible(hand->orientation)) {
            continue;
        }
        hand->position = anchor + side * (i == 0 ? -0.18f : 0.18f);
        hand->orientation = headOrientation;
    }
}

void Freecam::placeManualHands(std::uint8_t* state, const Vec3& headPosition,
                               Quat headOrientation, float dt)
{
    if (m_handOffset == 0 || state == nullptr || (!m_leftHandManual && !m_rightHandManual)) {
        return;
    }

    const Vec3 fwd = qforward(headOrientation);
    const Vec3 rgt = qright(headOrientation);
    const Vec3 up = qup(headOrientation);
    const float step = m_config.handMoveSpeed * dt;

    // Left hand: arrow keys move it in the head-local frame (left/right = sideways,
    // up/down = forward/back). The frame follows the view, so aim then push.
    if (m_leftHandManual) {
        auto* left = reinterpret_cast<OvrPose*>(state + m_handOffset);
        if (quatPlausible(left->orientation)) {
            if (!m_leftHandInit) {
                const Vec3 local = left->position - headPosition;
                m_leftHandLocal = { dot(local, rgt), dot(local, up), dot(local, fwd) };
                m_leftHandInit = true;
            }
            if (pressed(VK_LEFT))  { m_leftHandLocal.x -= step; }
            if (pressed(VK_RIGHT)) { m_leftHandLocal.x += step; }
            if (pressed(VK_UP))    { m_leftHandLocal.z += step; }
            if (pressed(VK_DOWN))  { m_leftHandLocal.z -= step; }
            m_leftHandLocal = clampLength(m_leftHandLocal, m_config.handMoveLimit);
            left->position = headPosition + rgt * m_leftHandLocal.x
                             + up * m_leftHandLocal.y + fwd * m_leftHandLocal.z;
            left->orientation = facingAlong(fwd);
        }
    }

    // Right hand: WASD moves it the same way, E/Q lift and lower it. It starts where the
    // pointer hand was standing so toggling manual mode does not snap the hand to the body.
    if (m_rightHandManual) {
        auto* right = reinterpret_cast<OvrPose*>(state + m_handOffset + kHandPoseStride);
        if (quatPlausible(right->orientation)) {
            if (!m_rightHandInit) {
                m_rightHandLocal = { 0.0f, 0.0f, m_pointerReach + m_push };
                m_rightHandInit = true;
            }
            if (pressed('W')) { m_rightHandLocal.z += step; }
            if (pressed('S')) { m_rightHandLocal.z -= step; }
            if (pressed('D')) { m_rightHandLocal.x += step; }
            if (pressed('A')) { m_rightHandLocal.x -= step; }
            if (pressed('E')) { m_rightHandLocal.y += step; }
            if (pressed('Q')) { m_rightHandLocal.y -= step; }
            m_rightHandLocal = clampLength(m_rightHandLocal, m_config.handMoveLimit);
            right->position = headPosition + rgt * m_rightHandLocal.x
                              + up * m_rightHandLocal.y + fwd * m_rightHandLocal.z;
            right->orientation = facingAlong(fwd);
        }
    }
}

void Freecam::resetHands()
{
    m_leftHandManual = false;
    m_rightHandManual = false;
    m_armPose = false;
    m_armSwipe = false;
    m_leftHandInit = false;
    m_rightHandInit = false;
    m_leftHandLocal = Vec3{};
    m_rightHandLocal = Vec3{};
    m_handsBack = false;
    m_pointerReach = m_config.pointerReach;
    m_push = 0.0f;
    m_prevClick = false;
    m_statusHandsBack.store(false);
    m_statusLeftManual.store(false);
    m_statusRightManual.store(false);
    m_statusArmPose.store(false);
    m_statusArmSwipe.store(false);
    m_statusReach.store(m_pointerReach);
    logLine("[freecam] hands reset to body");
}

void Freecam::applyNoclip()
{
    if (m_noclipPatched || !m_config.noclip) {
        return;
    }
    const std::int64_t now = qpcNow();
    if (m_lastNoclipCheck != 0 && qpcSeconds(now - m_lastNoclipCheck) < 1.0) {
        return;
    }
    m_lastNoclipCheck = now;

    const HMODULE module = GetModuleHandleW(kOobScriptModule);
    if (module == nullptr) {
        return;
    }
    auto* target = reinterpret_cast<std::uint8_t*>(module) + kOobEventEntryRva;

    // Only patch the exact build whose prologue we verified. A patched or unknown
    // image is left alone; the patch is one byte, a plain return.
    if (target[0] == 0xC3) {
        m_noclipPatched = true;
        m_statusNoclip.store(true);
        logLine("[noclip] out-of-bounds handler already suppressed at %p", target);
        return;
    }
    bool matches = true;
    for (std::size_t i = 0; i < sizeof(kOobEventEntryPrologue); ++i) {
        if (target[i] != kOobEventEntryPrologue[i]) {
            matches = false;
            break;
        }
    }
    if (!matches) {
        logLine("[noclip] unexpected prologue at %p, not patching", target);
        m_noclipPatched = true;   // do not keep retrying against a foreign build
        return;
    }

    DWORD oldProtect = 0;
    if (!VirtualProtect(target, 1, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        logLine("[noclip] VirtualProtect failed, error %lu", GetLastError());
        return;
    }
    *reinterpret_cast<volatile std::uint8_t*>(target) = 0xC3;
    FlushInstructionCache(GetCurrentProcess(), target, 1);
    DWORD ignored = 0;
    VirtualProtect(target, 1, oldProtect, &ignored);
    m_noclipPatched = true;
    m_statusNoclip.store(true);
    logLine("[noclip] out-of-bounds reboot handler suppressed at %p (base %p + 0x%zx)",
            target, module, kOobEventEntryRva);
}

void Freecam::applyPhase()
{
    if (m_phasePatched || m_phaseUnsupported) {
        return;
    }
    const std::int64_t now = qpcNow();
    if (m_lastPhaseCheck != 0 && qpcSeconds(now - m_lastPhaseCheck) < 1.0) {
        return;
    }
    m_lastPhaseCheck = now;

    const HMODULE exe = GetModuleHandleW(L"loneecho.exe");
    if (exe == nullptr) {
        return;
    }
    auto* target = reinterpret_cast<std::uint8_t*>(exe) + kPhaseSyncSiteRva;

    // Only patch the build whose store sequence we verified; a foreign image is left alone.
    if (std::memcmp(target, kPhaseSyncOriginal, sizeof(kPhaseSyncOriginal)) != 0) {
        m_phaseUnsupported = true;
        g_phaseSkip = 0;
        m_statusPhaseReady.store(false);
        logLine("[phase] unexpected prologue at %p, not patching", target);
        return;
    }

    // Gate stub: skip the three stores when g_phaseSkip != 0, run them verbatim otherwise.
    // Needs a page within +-2 GB of the target so the patched E9 stays relative.
    std::uint8_t* block = nullptr;
    const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(exe);
    for (ULONG_PTR i = 0; i < 8192 && block == nullptr; ++i) {
        const ULONG_PTR candidate =
            (base + 0x1800000 + i * 0x10000) & ~static_cast<ULONG_PTR>(0xFFFF);
        block = static_cast<std::uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(candidate), 0x1000,
                                                        MEM_COMMIT | MEM_RESERVE,
                                                        PAGE_EXECUTE_READWRITE));
    }
    if (block == nullptr) {
        logLine("[phase] no stub page near %p, error %lu", target, GetLastError());
        return;
    }

    const void* flagAddress = const_cast<void*>(static_cast<const volatile void*>(&g_phaseSkip));
    std::uint8_t* back = target + sizeof(kPhaseSyncOriginal);
    std::uint8_t stub[53] = {
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,        // mov rax, flagAddress
        0x83, 0x38, 0x00,                          // cmp dword ptr [rax], 0
        0x75, 0x1A,                                // jne skip (+26 -> offset 41)
        0xF3, 0x0F, 0x11, 0x03,                    // movss [rbx], xmm0
        0xF3, 0x0F, 0x11, 0x4B, 0x04,              // movss [rbx+4], xmm1
        0xF3, 0x0F, 0x11, 0x53, 0x08,              // movss [rbx+8], xmm2
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,        // mov rax, back
        0xFF, 0xE0,                                // jmp rax
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,        // skip: mov rax, back
        0xFF, 0xE0                                 // jmp rax
    };
    std::memcpy(stub + 2, &flagAddress, sizeof(flagAddress));
    std::memcpy(stub + 31, &back, sizeof(back));
    std::memcpy(stub + 43, &back, sizeof(back));
    std::memcpy(block, stub, sizeof(stub));

    DWORD oldProtect = 0;
    if (!VirtualProtect(target, sizeof(kPhaseSyncOriginal), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        VirtualFree(block, 0, MEM_RELEASE);
        logLine("[phase] VirtualProtect failed, error %lu", GetLastError());
        return;
    }
    std::uint8_t patch[sizeof(kPhaseSyncOriginal)];
    std::memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    const std::int32_t rel = static_cast<std::int32_t>(block - (target + 5));
    std::memcpy(patch + 1, &rel, sizeof(rel));
    std::memcpy(target, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), target, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(target, sizeof(kPhaseSyncOriginal), oldProtect, &ignored);

    m_phaseBlock = block;
    m_phasePatched = true;
    g_phaseSkip = m_phase ? 1 : 0;
    m_statusPhaseReady.store(true);
    logLine("[phase] PlayerNav sync gated at %p (stub %p), phase %s",
            target, block, m_phase ? "on" : "off");
}

void Freecam::removePhase()
{
    g_phaseSkip = 0;
    if (m_phasePatched) {
        const HMODULE exe = GetModuleHandleW(L"loneecho.exe");
        if (exe != nullptr) {
            auto* target = reinterpret_cast<std::uint8_t*>(exe) + kPhaseSyncSiteRva;
            DWORD oldProtect = 0;
            if (VirtualProtect(target, sizeof(kPhaseSyncOriginal), PAGE_EXECUTE_READWRITE,
                               &oldProtect)) {
                std::memcpy(target, kPhaseSyncOriginal, sizeof(kPhaseSyncOriginal));
                FlushInstructionCache(GetCurrentProcess(), target, sizeof(kPhaseSyncOriginal));
                DWORD ignored = 0;
                VirtualProtect(target, sizeof(kPhaseSyncOriginal), oldProtect, &ignored);
            }
        }
        m_phasePatched = false;
    }
    if (m_phaseBlock != nullptr) {
        VirtualFree(m_phaseBlock, 0, MEM_RELEASE);
        m_phaseBlock = nullptr;
    }
    m_statusPhaseReady.store(false);
}

void Freecam::placeArmComputer(std::uint8_t* state, const Vec3& headPosition,
                               Quat headOrientation, float dt)
{
    (void)dt;
    if (m_handOffset == 0 || state == nullptr || !m_armPose || m_handsBack) {
        return;
    }
    const Vec3 fwd = qforward(headOrientation);
    const Vec3 rgt = qright(headOrientation);
    const Vec3 up = qup(headOrientation);
    const auto local = [&](float x, float y, float z) {
        return headPosition + rgt * x + up * y + fwd * z;
    };

    auto* left = reinterpret_cast<OvrPose*>(state + m_handOffset);
    if (quatPlausible(left->orientation)) {
        left->position = local(m_config.armX, m_config.armY, m_config.armZ);
        const Quat offset = qmul(qyaw(m_config.armYaw * kDegToRad),
                                 qmul(qpitch(m_config.armPitch * kDegToRad),
                                      qaxis({ 0.0f, 0.0f, -1.0f }, m_config.armRoll * kDegToRad)));
        left->orientation = qnormalize(qmul(headOrientation, offset));
    }

    if (!m_armSwipe) {
        return;
    }
    const double elapsed = qpcSeconds(qpcNow() - m_armSwipeStart);
    float t = static_cast<float>(elapsed / static_cast<double>(m_config.swipeSeconds));
    if (t > 1.0f) {
        t = 1.0f;
    }
    if (t < 0.0f) {
        t = 0.0f;
    }
    auto* right = reinterpret_cast<OvrPose*>(state + m_handOffset + kHandPoseStride);
    if (quatPlausible(right->orientation)) {
        const float x = m_config.swipeX0 + (m_config.swipeX1 - m_config.swipeX0) * t;
        right->position = local(x, m_config.swipeY, m_config.swipeZ);
        right->orientation = facingAlong(fwd);
    }
    if (elapsed > static_cast<double>(m_config.swipeSeconds) + 0.25) {
        m_armSwipe = false;
        m_statusArmSwipe.store(false);
        logLine("[freecam] arm swipe done");
    }
}

void Freecam::applyToTracking(void* trackingState)
{
    if (trackingState == nullptr) {
        return;
    }

    auto* state = static_cast<std::uint8_t*>(trackingState);
    auto* head = reinterpret_cast<OvrPose*>(state + kHeadPoseOffset);

    // Fail closed: if this is not the structure we think it is, leave it alone.
    if (!quatPlausible(head->orientation)) {
        return;
    }

    const std::int64_t now = qpcNow();
    double dt = qpcSeconds(now - m_lastCounter);
    m_lastCounter = now;
    if (dt < 0.0) {
        dt = 0.0;
    } else if (dt > 0.25) {
        dt = 0.25;
    }

    reloadConfigIfNeeded();
    pollHotkeys();
    updateMouseLook();
    applyEngineFov();
    applyNoclip();
    applyPhase();

    if (!m_enabled) {
        m_velocity = Vec3{};
        m_statusEnabled.store(false);
        m_statusTravel.store(length(m_offset));
        m_statusHandsBack.store(m_handsBack);
        m_statusLeftManual.store(m_leftHandManual);
        m_statusRightManual.store(m_rightHandManual);
        m_statusArmPose.store(m_armPose);
        m_statusArmSwipe.store(m_armSwipe);
        if (m_handsBack) {
            probeHandLayout(state);
            stowHands(state, head->position, head->orientation);
        }
        return;
    }

    const Quat look = qmul(qyaw(m_yaw), qpitch(m_pitch));
    const Quat rolled = qmul(head->orientation, qaxis({ 0.0f, 0.0f, -1.0f }, m_roll));
    const Quat composed = qmul(look, rolled);

    // Probe before the head is offset. The runtime hands back untouched poses
    // every frame, so a probe run after the head moves would compare a shifted
    // head against unshifted hands and reject a layout that is perfectly good.
    if (m_bodyFollow || m_handsBack || m_leftHandManual || m_rightHandManual) {
        probeHandLayout(state);
    }

    tick(static_cast<float>(dt), composed);

    head->position = head->position + m_offset;
    head->orientation = composed;

    if (m_bodyFollow && m_handOffset != 0) {
        for (int i = 0; i < 2; ++i) {
            auto* hand = reinterpret_cast<OvrPose*>(
                state + m_handOffset + static_cast<std::size_t>(i) * kHandPoseStride);
            if (!quatPlausible(hand->orientation)) {
                continue;
            }
            hand->position = hand->position + m_offset;
            hand->orientation = qmul(look, hand->orientation);
        }
    }

    if (m_bodyFollow && m_pointer && m_handOffset != 0 && !m_handsBack && !m_rightHandManual) {
        // Lone Echo's panels are touched with the fingertip, not ray-cast at, so the hand is
        // placed on the aim ray rather than merely aimed down it: stand it pointer_reach
        // metres from the eye and the fingertip lands on what the view is centred on.
        // The cursor sits in the middle of the screen, so that ray is the head's own forward
        // axis -- folding the mouse position in again would double count the look and set
        // the fingertip down beside the thing the camera is pointed at.
        const Vec3 local = qforward(head->orientation);

        // A panel button is pressed by moving the fingertip into it, so a press is a push
        // along the aim ray rather than a trigger curl -- a curled finger cannot reach
        // the panel it is standing on. The push ramps in and out instead of jumping: the
        // engine tracks the hand between frames, and an instant teleport of the whole hand
        // reads as a swipe, not a contact. Held down, it stays in; released, it lifts.
        const bool clicking = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        if (clicking != m_prevClick) {
            logLine("[freecam] press %s reach %.2f m depth %.3f m",
                    clicking ? "down" : "up", m_pointerReach, m_config.pressDepth);
        }
        m_prevClick = clicking;

        const float target = clicking ? m_config.pressDepth : 0.0f;
        const float step = m_config.pressDepth * static_cast<float>(dt) / kPressSeconds;
        if (m_push < target) {
            m_push = std::fmin(m_push + step, target);
        } else if (m_push > target) {
            m_push = std::fmax(m_push - step, target);
        }

        const Vec3 aim = normalize(local);
        const Vec3 spot = head->position + aim * (m_pointerReach + m_push);
        const Quat facing = facingAlong(aim);

        auto* right = reinterpret_cast<OvrPose*>(state + m_handOffset + kHandPoseStride);
        right->position = spot;
        right->orientation = facing;
    }

    if (m_armPose) {
        placeArmComputer(state, head->position, head->orientation, static_cast<float>(dt));
    }

    if (m_handOffset != 0 && (m_leftHandManual || m_rightHandManual)) {
        placeManualHands(state, head->position, head->orientation, static_cast<float>(dt));
    }

    if (m_handsBack) {
        stowHands(state, head->position, head->orientation);
    }

    m_statusEnabled.store(true);
    m_statusBody.store(m_bodyFollow);
    m_statusPointer.store(m_pointer);
    m_statusReach.store(m_pointerReach);
    m_statusTravel.store(length(m_offset));
    m_statusHandsBack.store(m_handsBack);
    m_statusLeftManual.store(m_leftHandManual);
    m_statusRightManual.store(m_rightHandManual);
    m_statusArmPose.store(m_armPose);
    m_statusArmSwipe.store(m_armSwipe);
}

void Freecam::tick(float dt, Quat basis)
{
    const Vec3 forward = qforward(basis);
    const Vec3 right = qright(basis);
    const Vec3 up{ 0.0f, 1.0f, 0.0f };

    // Orion Drift's spectator freecam, key for key: WASD on the plane, E and Q on the
    // vertical, Shift and Ctrl ramp the throttle while held, the mouse pans whenever the
    // game has the cursor, the right button turns that pan into roll, and the arrows rotate
    // for people flying without a mouse. The one thing wired differently here is the wheel,
    // which moves the arm instead of the field of view.
    // While a hand is in manual mode its keys belong to the hand, not the camera:
    // right-hand manual takes WASD + E/Q, left-hand manual takes the arrows.
    Vec3 direction{};
    if (!m_rightHandManual) {
        if (pressed('W')) { direction += forward; }
        if (pressed('S')) { direction -= forward; }
        if (pressed('D')) { direction += right; }
        if (pressed('A')) { direction -= right; }
        if (pressed('E')) { direction += up; }
        if (pressed('Q')) { direction -= up; }
        if (pressed(VK_SPACE)) { direction += up; }
        if (pressed('C')) { direction -= up; }
    }

    if (!m_leftHandManual) {
        if (pressed(VK_RIGHT)) { m_yaw -= m_config.rotSpeed * kDegToRad * dt; }
        if (pressed(VK_LEFT))  { m_yaw += m_config.rotSpeed * kDegToRad * dt; }
        if (pressed(VK_UP))    { m_pitch += m_config.rotSpeed * kDegToRad * dt; }
        if (pressed(VK_DOWN))  { m_pitch -= m_config.rotSpeed * kDegToRad * dt; }
        m_pitch = clampf(m_pitch, -89.0f * kDegToRad, 89.0f * kDegToRad);
    }

    // Throttle is a rate, not a multiplier: the number climbs for as long as Shift is down
    // and is still there when the key comes up, which is how a spectator crosses a station.
    const float ramp = m_config.speedRate * dt;
    if (pressed(VK_LSHIFT)) {
        m_speed *= 1.0f + ramp;
    } else if (pressed(VK_LCONTROL)) {
        m_speed *= 1.0f - ramp;
    }
    m_speed = clampf(m_speed, m_config.speedMin, m_config.speedMax);

    const float magnitude = length(direction);
    Vec3 target{};
    if (magnitude > 1e-4f) {
        target = direction * (m_speed / magnitude);
    }

    const float smoothing = m_snapSmoothing ? m_config.snapSmoothing : m_config.smoothing;
    const float blend = 1.0f - std::exp(-smoothing * dt);
    m_velocity = m_velocity + (target - m_velocity) * blend;
    m_offset += m_velocity * dt;

    m_statusSpeed.store(m_speed);
    m_statusSmooth.store(!m_snapSmoothing);
    m_statusReach.store(m_pointerReach);
}

void Freecam::pollHotkeys()
{
    const auto edge = [this](int vk) -> bool {
        if (vk <= 0 || vk > 0xFF) {
            return false;
        }
        const bool now = pressed(vk);
        const bool was = m_prevKey[static_cast<std::size_t>(vk)];
        m_prevKey[static_cast<std::size_t>(vk)] = now;
        return now && !was;
    };

    if (edge(m_config.hotkeyToggle)) {
        m_enabled = !m_enabled;
        if (!m_enabled) {
            m_velocity = Vec3{};
        }
        logLine("[freecam] %s", m_enabled ? "enabled" : "disabled");
    }

    if (edge(m_config.hotkeyPhase)) {
        m_phase = !m_phase;
        g_phaseSkip = m_phase ? 1 : 0;
        m_statusPhase.store(m_phase);
        logLine("[phase] %s%s", m_phase ? "on -- solids ignored" : "off -- collision restored",
                m_phasePatched ? "" : " (patch pending)");
    }

    if (edge(m_config.hotkeyReset)) {
        m_offset = Vec3{};
        m_velocity = Vec3{};
        m_yaw = 0.0f;
        m_pitch = 0.0f;
        m_roll = 0.0f;
        logLine("[freecam] pose reset to body");
    }

    if (edge(m_config.hotkeyBody)) {
        m_bodyFollow = !m_bodyFollow;
        logLine("[freecam] hand follow %s", m_bodyFollow ? "on" : "off");
    }

    if (edge(m_config.hotkeyHandsBack)) {
        m_handsBack = !m_handsBack;
        m_statusHandsBack.store(m_handsBack);
        logLine("[freecam] hands %s", m_handsBack ? "stowed behind head" : "returned to body");
    }

    // Manual hand modes. hotkeyHandLeft shares VK_OEM_7 with the both-hand grip: bare
    // apostrophe toggles the left-hand arrows, Shift+apostrophe is the quote grip.
    const bool shiftDown = pressed(VK_LSHIFT) || pressed(VK_RSHIFT);
    if (edge(m_config.hotkeyHandLeft) && !shiftDown) {
        m_leftHandManual = !m_leftHandManual;
        m_leftHandInit = false;
        if (m_leftHandManual) {
            m_handsBack = false;
            m_statusHandsBack.store(false);
        }
        m_statusLeftManual.store(m_leftHandManual);
        logLine("[freecam] left hand %s",
                m_leftHandManual ? "manual (arrow keys)" : "back on body follow");
    }

    if (edge(m_config.hotkeyHandRight)) {
        m_rightHandManual = !m_rightHandManual;
        m_rightHandInit = false;
        if (m_rightHandManual) {
            m_handsBack = false;
            m_statusHandsBack.store(false);
        }
        m_statusRightManual.store(m_rightHandManual);
        logLine("[freecam] right hand %s",
                m_rightHandManual ? "manual (WASD + E/Q)" : "back on pointer ray");
    }

    if (edge(m_config.hotkeyHandReset)) {
        resetHands();
    }

    if (edge(m_config.hotkeyArm)) {
        m_armPose = !m_armPose;
        m_armSwipe = false;
        if (m_armPose) {
            m_handsBack = false;
            m_statusHandsBack.store(false);
        }
        m_statusArmPose.store(m_armPose);
        m_statusArmSwipe.store(false);
        logLine("[freecam] arm computer pose %s", m_armPose ? "up" : "down");
    }

    if (edge(m_config.hotkeyArmSwipe)) {
        if (!m_armPose) {
            m_armPose = true;
            m_handsBack = false;
            m_statusHandsBack.store(false);
            m_statusArmPose.store(true);
            logLine("[freecam] arm computer pose up (swipe)");
        }
        m_armSwipe = true;
        m_armSwipeStart = qpcNow();
        m_statusArmSwipe.store(true);
        logLine("[freecam] arm swipe start");
    }

    if (edge(m_config.hotkeyTeleport)) {
        const Quat look = qmul(qyaw(m_yaw), qpitch(m_pitch));
        m_offset += qforward(look) * m_config.teleportDistance;
        logLine("[freecam] teleported %.1f m forward", m_config.teleportDistance);
    }

    if (edge(VK_PRIOR)) {
        m_pointerReach = clampf(m_pointerReach * (1.0f + m_config.pointerStep),
                                m_config.pointerMin, m_config.pointerMax);
        logLine("[freecam] pointer reach %.2f m", m_pointerReach);
    }

    if (edge(VK_NEXT)) {
        m_pointerReach = clampf(m_pointerReach / (1.0f + m_config.pointerStep),
                                m_config.pointerMin, m_config.pointerMax);
        logLine("[freecam] pointer reach %.2f m", m_pointerReach);
    }

    // Wheel: the fingertip's distance down the aim ray. Proportional, so a notch near the
    // face moves a centimetre and a notch out at six metres moves half a metre.
    const int notches = m_wheelNotches.exchange(0);
    if (notches != 0) {
        const float factor = std::pow(1.0f + m_config.pointerStep, static_cast<float>(notches));
        const float before = m_pointerReach;
        m_pointerReach = clampf(m_pointerReach * factor, m_config.pointerMin, m_config.pointerMax);
        m_statusReach.store(m_pointerReach);
        if (m_pointerReach != before) {
            logLine("[freecam] wheel reach %.2f m", m_pointerReach);
        }
    }

    if (edge(VK_CAPITAL)) {
        m_snapSmoothing = !m_snapSmoothing;
        m_statusSmooth.store(!m_snapSmoothing);
        logLine("[freecam] smoothing %s", m_snapSmoothing ? "snap" : "eased");
    }

    // What the flat window shows, and the live eye FOV. "=" widens the rendered FOV, "-"
    // narrows it, Num0 resets -- the engine's projection reads the globals we rewrite in
    // applyEngineFov every frame, so the change lands in both eyes and in the mirror.
    if (edge(VK_F10)) {
        m_config.eyeRight = !m_config.eyeRight;
        logLine("[freecam] mirror eye %s", m_config.eyeRight ? "right" : "left");
    }
    if (edge(m_config.hotkeyFovDown)) {
        m_fovLive = clampf(m_fovLive / (1.0f + m_config.fovStep),
                           m_config.fovMin, m_config.fovMax);
        logLine("[freecam] fov %.2f x", m_fovLive);
    }
    if (edge(m_config.hotkeyFovUp)) {
        m_fovLive = clampf(m_fovLive * (1.0f + m_config.fovStep),
                           m_config.fovMin, m_config.fovMax);
        logLine("[freecam] fov %.2f x", m_fovLive);
    }
    if (edge(m_config.hotkeyFovReset)) {
        m_fovLive = 1.0f;
        logLine("[freecam] fov reset");
    }

    if (edge(m_config.hotkeySpeedDown)) {
        m_speed = clampf(m_speed - m_config.speedStep, m_config.speedMin, m_config.speedMax);
        logLine("[freecam] speed %.2f m/s", m_speed);
    }
    if (edge(m_config.hotkeySpeedUp)) {
        m_speed = clampf(m_speed + m_config.speedStep, m_config.speedMin, m_config.speedMax);
        logLine("[freecam] speed %.2f m/s", m_speed);
    }
}

void Freecam::updateMouseLook()
{
    if (!m_config.mouseLook || !m_enabled) {
        m_mouseHeld = false;
        return;
    }

    // Never steal the cursor when the game is not the foreground process.
    DWORD owner = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &owner);
    if (owner != GetCurrentProcessId()) {
        m_mouseHeld = false;
        m_rollHeld = false;
        return;
    }

    POINT cursor{};
    if (!GetCursorPos(&cursor)) {
        return;
    }

    if (!m_mouseHeld) {
        m_mouseHeld = true;
        m_mouseAnchor = cursor;
        return;
    }

    const int dx = cursor.x - m_mouseAnchor.x;
    const int dy = cursor.y - m_mouseAnchor.y;
    const bool rolling = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;

    // Orion Drift splits the two: the right button drags roll, everything else pans. The
    // roll snaps back to level when it is let go close to centre, so a spectator cannot
    // end up stuck a few degrees off upright.
    if (dx != 0 || dy != 0) {
        const float perPixel = m_config.mouseSensitivity * kDegToRad;
        if (rolling) {
            m_roll -= static_cast<float>(dx) * perPixel * 0.5f;
        } else {
            m_yaw -= static_cast<float>(dx) * perPixel;
            m_pitch += (m_config.invertY ? 1.0f : -1.0f) * static_cast<float>(dy) * perPixel;
            m_pitch = clampf(m_pitch, -89.0f * kDegToRad, 89.0f * kDegToRad);
        }
        SetCursorPos(m_mouseAnchor.x, m_mouseAnchor.y);
    }

    if (m_rollHeld && !rolling) {
        float degrees = m_roll / kDegToRad;
        degrees = std::fmod(degrees, 360.0f);
        if (std::fabs(degrees) <= 5.0f) {
            m_roll = 0.0f;
        }
    }
    m_rollHeld = rolling;
}

void Freecam::reloadConfigIfNeeded()
{
    const std::int64_t now = qpcNow();
    if (qpcSeconds(now - m_lastConfigCheck) < 1.0) {
        return;
    }
    m_lastConfigCheck = now;

    if (!m_configFile.reloadIfChanged()) {
        return;
    }
    m_config = m_configFile.value();
    m_speed = m_config.speed;
    m_bodyFollow = m_config.handFollow;
    m_pointer = m_config.pointer;
    m_pointerReach = clampf(m_pointerReach, m_config.pointerMin, m_config.pointerMax);
    m_zoom = m_config.zoom;
    m_fovLive = clampf(m_fovLive, m_config.fovMin, m_config.fovMax);
    m_statusOsd.store(m_config.osd);
    logLine("[freecam] config reloaded, speed %.2f m/s", m_speed);
}

void Freecam::probeHandLayout(const std::uint8_t* state)
{
    const std::int64_t now = qpcNow();
    if (m_handOffset != 0 && qpcSeconds(now - m_lastProbe) < 2.0) {
        return;
    }
    m_lastProbe = now;

    const auto* head = reinterpret_cast<const OvrPose*>(state + kHeadPoseOffset);
    const Vec3 headPosition = head->position;

    // Find the hand array by shape, not by a per-SDK constant. Two unit
    // quaternions exactly one ovrPoseStatef apart, both parked within arm's
    // reach of the head, is a signature nothing else in this struct produces.
    for (std::size_t candidate = kHandPoseScanStart; candidate <= kHandPoseScanEnd; candidate += 4) {
        bool plausible = true;
        for (int i = 0; i < 2 && plausible; ++i) {
            const auto* hand = reinterpret_cast<const OvrPose*>(
                state + candidate + static_cast<std::size_t>(i) * kHandPoseStride);
            if (!quatPlausible(hand->orientation) ||
                length(hand->position - headPosition) > 2.5f) {
                plausible = false;
            }
        }
        if (plausible) {
            if (m_handOffset != candidate) {
                logLine("[freecam] hand poses located at +%zu", candidate);
            }
            m_handOffset = candidate;
            return;
        }
    }

    if (m_handOffset != 0) {
        logLine("[freecam] hand poses lost, camera only");
    }
    m_handOffset = 0;
}

Freecam::Status Freecam::status() const
{
    Status snapshot;
    snapshot.enabled = m_statusEnabled.load();
    snapshot.hooked = m_hooked.load();
    snapshot.bodyFollow = m_statusBody.load();
    snapshot.pointer = m_statusPointer.load();
    snapshot.smooth = m_statusSmooth.load();
    snapshot.speed = m_statusSpeed.load();
    snapshot.speedMax = m_config.speedMax;
    snapshot.travel = m_statusTravel.load();
    snapshot.reach = m_statusReach.load();
    snapshot.reachMin = m_config.pointerMin;
    snapshot.reachMax = m_config.pointerMax;
    snapshot.zoom = m_zoom;
    snapshot.eyeRight = m_config.eyeRight;
    snapshot.fov = m_fovLive;
    snapshot.fovMin = m_config.fovMin;
    snapshot.fovMax = m_config.fovMax;
    snapshot.handsBack = m_statusHandsBack.load();
    snapshot.leftHandManual = m_statusLeftManual.load();
    snapshot.rightHandManual = m_statusRightManual.load();
    snapshot.armPose = m_statusArmPose.load();
    snapshot.armSwipe = m_statusArmSwipe.load();
    snapshot.noclip = m_statusNoclip.load();
    snapshot.phase = m_statusPhase.load();
    snapshot.phaseReady = m_statusPhaseReady.load();
    return snapshot;
}

}
