#pragma once

#include <string>

#include <windows.h>

namespace le {

struct Config {
    // General
    bool  enabled = true;
    bool  handFollow = true;
    bool  pointer = true;               // a hand sits on the cursor ray and aims with the camera
    bool  mouseLook = true;
    bool  invertY = false;
    bool  osd = true;
    int   hotkeyToggle = VK_INSERT;
    int   hotkeyReset = VK_DELETE;
    int   hotkeyBody = VK_HOME;
    int   hotkeyTeleport = VK_END;
    int   hotkeySpeedDown = VK_OEM_4;   // [
    int   hotkeySpeedUp = VK_OEM_6;     // ]
    int   hotkeyGrip = VK_OEM_7;        // " (Shift+') -- both hand grips, held
    int   hotkeyGripLeft = 'Z';         // left controller grip, held
    int   hotkeyGripRight = 'X';        // right controller grip, held
    int   hotkeyHandLeft = VK_OEM_7;    // ' (unshifted) -- toggle left-hand manual move (arrows)
    int   hotkeyHandRight = VK_OEM_2;   // / -- toggle right-hand manual move (WASD + E/Q)
    int   hotkeyHandReset = 'R';        // clear manual offsets and return hands to auto
    int   hotkeyHandsBack = 'H';        // stow both hands behind the head
    int   hotkeyArm = 'J';              // raise the left wrist as the arm computer
    int   hotkeyArmSwipe = 'K';         // run the right fingertip swipe across the wrist slider
    int   hotkeyMenu = 'M';             // left Touch menu / hamburger button
    int   hotkeyLThumb = 'T';           // left Touch thumbstick click
    int   hotkeyLTrigger = 'F';         // left Touch index trigger
    int   hotkeyRTrigger = 'G';         // right Touch index trigger
    int   hotkeyRThumb = VK_RCONTROL;   // right Touch thumbstick click
    int   hotkeyRShoulder = VK_RSHIFT;  // right shoulder button bit
    int   hotkeyFovDown = VK_OEM_MINUS; // -
    int   hotkeyFovUp = VK_OEM_PLUS;    // =
    int   hotkeyFovReset = VK_NUMPAD0;
    float mouseSensitivity = 0.12f;
    float handsBackDistance = 1.0f;     // metres behind the head
    float handsBackDrop = 0.4f;         // metres below the head
    float handMoveSpeed = 1.0f;         // metres per second for the manual hand keys
    float handMoveLimit = 4.0f;         // metres the manual hand can stray from the head
    float fovStep = 0.05f;              // fraction of the current scale per press
    float fovMin = 0.35f;
    float fovMax = 2.5f;

    // Noclip. Suppress the out-of-bounds reboot script once it is loaded, in memory only.
    bool  noclip = true;

    // Phase. Skip the PlayerNav rig sync so the world pose follows the tracked pose
    // through solid geometry. P toggles it live.
    bool  phase = false;
    int   hotkeyPhase = 'P';

    // Arm computer pose, head-local metres (x right, y up, z forward) plus degrees.
    // The wrist sits where the arm-computer sweet spot expects it; the swipe path is the
    // right index fingertip travelling across the unlock slider in the same frame.
    float armX = -0.14f;
    float armY = -0.14f;
    float armZ = 0.36f;
    float armYaw = 0.0f;
    float armPitch = 0.0f;
    float armRoll = 0.0f;
    float swipeX0 = -0.08f;
    float swipeX1 = 0.12f;
    float swipeY = -0.08f;
    float swipeZ = 0.30f;
    float swipeSeconds = 0.6f;

    // Metres down the cursor ray where the pointer hand stands. Panels are touched,
    // not ray-cast at, so this is the distance the fingertip has to reach.
    float pointerReach = 1.0f;
    float pointerMin = 0.15f;           // wheel stops bringing the hand in here
    float pointerMax = 6.0f;            // ...and stops pushing it out here
    float pointerStep = 0.12f;          // fraction of the current reach per wheel notch

    // Which eye the flat window shows, and how far the view is cropped into it. Live FOV
    // now rewrites the engine's projection globals, so the crop is normally left at 1.0.
    bool  mirror = true;                // the flat window; off means zero D3D from this module
    bool  mirrorSrgb = false;           // encode linear engine output on the way to the window
    bool  eyeRight = true;
    float zoom = 1.0f;
    float zoomStep = 0.1f;
    float fovScale = 1.0f;              // widens the FOV the engine renders with, at boot

    // Metres the fingertip travels into a panel on a click. Small enough to read as a push,
    // large enough to cross a button's press threshold.
    float pressDepth = 0.06f;

    // Motion
    float speed = 4.0f;                 // metres per second, ramped by Shift and Ctrl
    float speedStep = 0.5f;             // metres per second per [ or ] press
    float speedMin = 0.5f;
    float speedMax = 100.0f;
    float speedRate = 1.0f;             // throttle ramp, x per second while held
    float rotSpeed = 180.0f;            // degrees per second on the arrow keys
    float smoothing = 12.0f;            // velocity ease, higher = snappier
    float snapSmoothing = 200.0f;       // what CapsLock swaps the ease for
    float teleportDistance = 5.0f;      // End key, pushes the body past geometry
};

// INI on disk, re-read whenever the file timestamp moves. A bad value is
// ignored rather than zeroing the setting it belongs to.
class ConfigFile {
public:
    void setPath(const std::wstring& path);
    void ensureExists() const;
    bool reloadIfChanged();

    const Config& value() const { return m_config; }

private:
    void parse(const std::string& text);

    std::wstring m_path;
    Config       m_config;
    FILETIME     m_stamp{};
    bool         m_haveStamp = false;
};

}
