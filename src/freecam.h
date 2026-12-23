#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>

#include "config.h"
#include "vecmath.h"

namespace le {

// The camera. Runs inside the Oculus runtime hook, once per tracking query, so
// it is already on the frame the engine is about to render.
class Freecam {
public:
    struct Status {
        bool  enabled = false;
        bool  hooked = false;
        bool  bodyFollow = true;
        bool  pointer = false;
        bool  smooth = true;
        bool  eyeRight = true;
        float speed = 0.0f;
        float speedMax = 100.0f;
        float travel = 0.0f;
        float reach = 0.0f;
        float zoom = 1.0f;
        float reachMin = 0.15f;
        float reachMax = 6.0f;
        float fov = 1.0f;
        float fovMin = 0.35f;
        float fovMax = 2.5f;
        bool  handsBack = false;
        bool  leftHandManual = false;
        bool  rightHandManual = false;
        bool  armPose = false;
        bool  armSwipe = false;
        bool  noclip = false;
        bool  phase = false;
        bool  phaseReady = false;
    };

    static Freecam& get();

    void init(const std::wstring& dir);
    void shutdown();

    // Rewrites the head pose (and, when body follow is on, both hand poses) of a
    // live ovrTrackingState. No-ops when the buffer does not look like one.
    void applyToTracking(void* trackingState);

    void setHookInstalled(bool installed) { m_hooked.store(installed); }

    Status status() const;
    bool osdEnabled() const { return m_statusOsd.load(); }
    std::wstring configPath() const { return m_configPath; }

    // Controller buttons, read straight off the configured keys so the runtime can report
    // them on the same frame the engine polls input on. gripHeld() is the both-hands grip
    // on Shift+'; the per-hand grips are separate keys.
    bool gripHeld() const;
    bool leftGripHeld() const;
    bool rightGripHeld() const;
    bool menuHeld() const;
    bool leftThumbHeld() const;
    bool leftTriggerHeld() const;
    bool rightTriggerHeld() const;
    bool rightThumbHeld() const;
    bool rightShoulderHeld() const;
    bool leftHandManual() const;
    bool rightHandManual() const;

    // Mouse wheel, one call per notch: +1 pushes the fingertip out, -1 brings it in.
    // Called from the hook thread, consumed once per frame by the camera.
    void addWheel(int notches);

    // What the flat window should show. Read by the null runtime on every present.
    bool  mirrorEnabled() const { return m_config.mirror; }
    bool  mirrorSrgb() const { return m_config.mirrorSrgb; }
    bool  mirrorRightEye() const { return m_config.eyeRight; }
    float mirrorZoom() const { return m_zoom; }
    float fovScale() const { return m_config.fovScale; }

private:
    Freecam() = default;

    void tick(float dt, Quat basis);
    void pollHotkeys();
    void updateMouseLook();
    void reloadConfigIfNeeded();
    void probeHandLayout(const std::uint8_t* state);
    void applyEngineFov();
    void stowHands(std::uint8_t* state, const Vec3& headPosition, Quat headOrientation);
    void placeManualHands(std::uint8_t* state, const Vec3& headPosition, Quat headOrientation, float dt);
    void placeArmComputer(std::uint8_t* state, const Vec3& headPosition, Quat headOrientation, float dt);
    void applyNoclip();
    void applyPhase();
    void removePhase();
    void resetHands();

    static bool pressed(int vk);

    ConfigFile   m_configFile;
    std::wstring m_configPath;
    Config       m_config;

    std::int64_t m_lastCounter = 0;
    std::int64_t m_lastConfigCheck = 0;
    std::int64_t m_lastProbe = 0;

    Vec3  m_offset{};
    Vec3  m_velocity{};
    float m_yaw = 0.0f;
    float m_pitch = 0.0f;
    float m_roll = 0.0f;
    float m_speed = 3.0f;

    bool        m_enabled = true;
    bool        m_bodyFollow = true;
    bool        m_pointer = true;   // right hand rides the cursor as the menu fingertip
    float       m_pointerReach = 1.0f;
    float       m_push = 0.0f;      // metres the fingertip is currently driven into a panel
    bool        m_prevClick = false;
    bool        m_snapSmoothing = false;
    float       m_zoom = 1.0f;      // crop into the rendered eye, 1.0 = the whole thing
    bool        m_handsBack = false; // both hands parked behind the head
    bool        m_leftHandManual = false;   // left hand driven by arrow keys
    bool        m_rightHandManual = false;  // right hand driven by WASD + E/Q
    bool        m_armPose = false;          // left wrist raised as the arm computer
    bool        m_armSwipe = false;         // right fingertip swipe running
    std::int64_t m_armSwipeStart = 0;
    std::int64_t m_lastNoclipCheck = 0;
    bool        m_noclipPatched = false;
    bool        m_phase = false;            // collision bypass active
    bool        m_phasePatched = false;     // PlayerNav sync site patched
    bool        m_phaseUnsupported = false;
    std::int64_t m_lastPhaseCheck = 0;
    std::uint8_t* m_phaseBlock = nullptr;
    bool        m_leftHandInit = false;
    bool        m_rightHandInit = false;
    Vec3        m_leftHandLocal{};   // head-local offset: x right, y up, z forward
    Vec3        m_rightHandLocal{};
    float       m_fovLive = 1.0f;   // multiplier on the engine's boot-time eye FOV tans
    float       m_fovApplied = -1.0f; // scale currently written into the engine's tans
    bool        m_fovBaseCaptured = false;
    std::array<float, 12> m_fovBase{}; // left eye, right eye, engine's third copy
    std::atomic<int> m_wheelNotches{ 0 };
    std::size_t m_handOffset = 0;   // 0 = hands not written
    std::array<bool, 256> m_prevKey{};

    POINT m_mouseAnchor{};
    bool  m_mouseHeld = false;
    bool  m_rollHeld = false;

    std::atomic<bool>  m_hooked{ false };
    std::atomic<bool>  m_statusOsd{ true };
    std::atomic<bool>  m_statusEnabled{ false };
    std::atomic<bool>  m_statusBody{ true };
    std::atomic<bool>  m_statusPointer{ false };
    std::atomic<bool>  m_statusSmooth{ true };
    std::atomic<bool>  m_statusHandsBack{ false };
    std::atomic<bool>  m_statusLeftManual{ false };
    std::atomic<bool>  m_statusRightManual{ false };
    std::atomic<bool>  m_statusArmPose{ false };
    std::atomic<bool>  m_statusArmSwipe{ false };
    std::atomic<bool>  m_statusNoclip{ false };
    std::atomic<bool>  m_statusPhase{ false };
    std::atomic<bool>  m_statusPhaseReady{ false };
    std::atomic<float> m_statusSpeed{ 0.0f };
    std::atomic<float> m_statusTravel{ 0.0f };
    std::atomic<float> m_statusReach{ 0.0f };
};

}
