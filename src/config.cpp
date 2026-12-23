#include "config.h"

#include "log.h"

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

namespace le {
namespace {

std::string trim(const std::string& s)
{
    const std::size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const std::size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

bool parseBool(const std::string& v, bool& out)
{
    if (v == "1" || v == "true" || v == "yes" || v == "on") { out = true; return true; }
    if (v == "0" || v == "false" || v == "no" || v == "off") { out = false; return true; }
    return false;
}

bool parseFloat(const std::string& v, float& out)
{
    char* end = nullptr;
    const float parsed = std::strtof(v.c_str(), &end);
    if (end == v.c_str() || *end != '\0' || !std::isfinite(parsed)) {
        return false;
    }
    out = parsed;
    return true;
}

bool parseInt(const std::string& v, int& out)
{
    char* end = nullptr;
    const long parsed = std::strtol(v.c_str(), &end, 0);   // base 0: 0x2D works
    if (end == v.c_str() || *end != '\0' || parsed < 0 || parsed > 0xFF) {
        return false;
    }
    out = static_cast<int>(parsed);
    return true;
}

const char* kDefaultIni =
    "; Lone Echo Freecam -- live config. Saved on exit, re-read on change.\n"
    "; Hotkey values are virtual-key codes; 0x2D = Insert, 0x2E = Delete, 0x24 = Home, 0x23 = End.\n"
    "\n"
    "[general]\n"
    "enabled=1\n"
    "hand_follow=1\n"
    "pointer=1\n"
    "mouse_look=1\n"
    "invert_y=0\n"
    "osd=1\n"
    "hotkey_toggle=0x2D\n"
    "hotkey_reset=0x2E\n"
    "hotkey_body=0x24\n"
    "hotkey_teleport=0x23\n"
    "hotkey_speed_down=0xDB\n"
    "hotkey_speed_up=0xDD\n"
    "hotkey_grip=0xDE\n"
    "hotkey_grip_left=0x5A\n"
    "hotkey_grip_right=0x58\n"
    "hotkey_hand_left=0xDE\n"
    "hotkey_hand_right=0xBF\n"
    "hotkey_hand_reset=0x52\n"
    "hotkey_hands_back=0x48\n"
    "hotkey_arm=0x4A\n"
    "hotkey_arm_swipe=0x4B\n"
    "hotkey_menu=0x4D\n"
    "hotkey_lthumb=0x54\n"
    "hotkey_ltrigger=0x46\n"
    "hotkey_rtrigger=0x47\n"
    "hotkey_rthumb=0xA3\n"
    "hotkey_rshoulder=0xA1\n"
    "hotkey_fov_down=0xBD\n"
    "hotkey_fov_up=0xBB\n"
    "hotkey_fov_reset=0x60\n"
    "mouse_sensitivity=0.12\n"
    "hands_back_distance=1.0\n"
    "hands_back_drop=0.4\n"
    "hand_move_speed=1.0\n"
    "hand_move_limit=4.0\n"
    "fov_step=0.05\n"
    "fov_min=0.35\n"
    "fov_max=2.5\n"
    "noclip=1\n"
    "phase=0\n"
    "hotkey_phase=0x50\n"
    "arm_x=-0.14\n"
    "arm_y=-0.14\n"
    "arm_z=0.36\n"
    "arm_yaw=0.0\n"
    "arm_pitch=0.0\n"
    "arm_roll=0.0\n"
    "swipe_x0=-0.08\n"
    "swipe_x1=0.12\n"
    "swipe_y=-0.08\n"
    "swipe_z=0.30\n"
    "swipe_seconds=0.6\n"
    "pointer_reach=1.0\n"
    "pointer_min=0.15\n"
    "pointer_max=6.0\n"
    "pointer_step=0.12\n"
    "eye_right=1\n"
    "mirror=1\n"
    "mirror_srgb=0\n"
    "zoom=1.0\n"
    "zoom_step=0.1\n"
    "fov_scale=1.0\n"
    "press_depth=0.06\n"
    "\n"
    "[motion]\n"
    "speed=4.0\n"
    "speed_step=0.5\n"
    "speed_min=0.5\n"
    "speed_max=100.0\n"
    "speed_rate=1.0\n"
    "rot_speed=180.0\n"
    "smoothing=12.0\n"
    "snap_smoothing=200.0\n"
    "teleport_distance=5.0\n";

}

void ConfigFile::setPath(const std::wstring& path)
{
    m_path = path;
}

void ConfigFile::ensureExists() const
{
    if (m_path.empty()) {
        return;
    }
    const DWORD attributes = GetFileAttributesW(m_path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        return;
    }
    std::ofstream out(m_path, std::ios::out | std::ios::trunc);
    if (out.is_open()) {
        out << kDefaultIni;
        logLine("[config] wrote default %ls", m_path.c_str());
    }
}

bool ConfigFile::reloadIfChanged()
{
    if (m_path.empty()) {
        return false;
    }

    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(m_path.c_str(), GetFileExInfoStandard, &data)) {
        return false;
    }
    if (m_haveStamp &&
        data.ftLastWriteTime.dwLowDateTime == m_stamp.dwLowDateTime &&
        data.ftLastWriteTime.dwHighDateTime == m_stamp.dwHighDateTime) {
        return false;
    }

    std::ifstream in(m_path, std::ios::in | std::ios::binary);
    if (!in.is_open()) {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();

    parse(buffer.str());

    m_stamp = data.ftLastWriteTime;
    m_haveStamp = true;
    logLine("[config] loaded: speed=%.2f step=%.2f rate=%.2f follow=%d osd=%d",
            m_config.speed, m_config.speedStep, m_config.speedRate,
            m_config.handFollow ? 1 : 0, m_config.osd ? 1 : 0);
    return true;
}

void ConfigFile::parse(const std::string& text)
{
    std::istringstream stream(text);
    std::string line;

    while (std::getline(stream, line)) {
        const std::size_t comment = line.find_first_of(";#");
        if (comment != std::string::npos) {
            line.erase(comment);
        }
        line = trim(line);
        if (line.empty() || line.front() == '[') {
            continue;
        }
        const std::size_t equals = line.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        const std::string key = trim(line.substr(0, equals));
        const std::string val = trim(line.substr(equals + 1));
        if (key.empty() || val.empty()) {
            continue;
        }

        bool ok = false;
        if (key == "enabled")            ok = parseBool(val, m_config.enabled);
        else if (key == "hand_follow")   ok = parseBool(val, m_config.handFollow);
        else if (key == "pointer")       ok = parseBool(val, m_config.pointer);
        else if (key == "mouse_look")    ok = parseBool(val, m_config.mouseLook);
        else if (key == "invert_y")      ok = parseBool(val, m_config.invertY);
        else if (key == "osd")           ok = parseBool(val, m_config.osd);
        else if (key == "hotkey_toggle")     ok = parseInt(val, m_config.hotkeyToggle);
        else if (key == "hotkey_reset")      ok = parseInt(val, m_config.hotkeyReset);
        else if (key == "hotkey_body")       ok = parseInt(val, m_config.hotkeyBody);
        else if (key == "hotkey_teleport")   ok = parseInt(val, m_config.hotkeyTeleport);
        else if (key == "hotkey_speed_down") ok = parseInt(val, m_config.hotkeySpeedDown);
        else if (key == "hotkey_speed_up")   ok = parseInt(val, m_config.hotkeySpeedUp);
        else if (key == "hotkey_grip")       ok = parseInt(val, m_config.hotkeyGrip);
        else if (key == "hotkey_grip_left")  ok = parseInt(val, m_config.hotkeyGripLeft);
        else if (key == "hotkey_grip_right") ok = parseInt(val, m_config.hotkeyGripRight);
        else if (key == "hotkey_hand_left")  ok = parseInt(val, m_config.hotkeyHandLeft);
        else if (key == "hotkey_hand_right") ok = parseInt(val, m_config.hotkeyHandRight);
        else if (key == "hotkey_hand_reset") ok = parseInt(val, m_config.hotkeyHandReset);
        else if (key == "hotkey_hands_back") ok = parseInt(val, m_config.hotkeyHandsBack);
        else if (key == "hotkey_arm")        ok = parseInt(val, m_config.hotkeyArm);
        else if (key == "hotkey_arm_swipe")  ok = parseInt(val, m_config.hotkeyArmSwipe);
        else if (key == "noclip")            ok = parseBool(val, m_config.noclip);
        else if (key == "phase")             ok = parseBool(val, m_config.phase);
        else if (key == "hotkey_phase")      ok = parseInt(val, m_config.hotkeyPhase);
        else if (key == "arm_x")             ok = parseFloat(val, m_config.armX);
        else if (key == "arm_y")             ok = parseFloat(val, m_config.armY);
        else if (key == "arm_z")             ok = parseFloat(val, m_config.armZ);
        else if (key == "arm_yaw")           ok = parseFloat(val, m_config.armYaw);
        else if (key == "arm_pitch")         ok = parseFloat(val, m_config.armPitch);
        else if (key == "arm_roll")          ok = parseFloat(val, m_config.armRoll);
        else if (key == "swipe_x0")          ok = parseFloat(val, m_config.swipeX0);
        else if (key == "swipe_x1")          ok = parseFloat(val, m_config.swipeX1);
        else if (key == "swipe_y")           ok = parseFloat(val, m_config.swipeY);
        else if (key == "swipe_z")           ok = parseFloat(val, m_config.swipeZ);
        else if (key == "swipe_seconds")     ok = parseFloat(val, m_config.swipeSeconds);
        else if (key == "hotkey_menu")       ok = parseInt(val, m_config.hotkeyMenu);
        else if (key == "hotkey_lthumb")     ok = parseInt(val, m_config.hotkeyLThumb);
        else if (key == "hotkey_ltrigger")   ok = parseInt(val, m_config.hotkeyLTrigger);
        else if (key == "hotkey_rtrigger")   ok = parseInt(val, m_config.hotkeyRTrigger);
        else if (key == "hotkey_rthumb")     ok = parseInt(val, m_config.hotkeyRThumb);
        else if (key == "hotkey_rshoulder")  ok = parseInt(val, m_config.hotkeyRShoulder);
        else if (key == "hotkey_fov_down")   ok = parseInt(val, m_config.hotkeyFovDown);
        else if (key == "hotkey_fov_up")     ok = parseInt(val, m_config.hotkeyFovUp);
        else if (key == "hotkey_fov_reset")  ok = parseInt(val, m_config.hotkeyFovReset);
        else if (key == "mouse_sensitivity") ok = parseFloat(val, m_config.mouseSensitivity);
        else if (key == "hands_back_distance") ok = parseFloat(val, m_config.handsBackDistance);
        else if (key == "hands_back_drop")   ok = parseFloat(val, m_config.handsBackDrop);
        else if (key == "hand_move_speed")   ok = parseFloat(val, m_config.handMoveSpeed);
        else if (key == "hand_move_limit")   ok = parseFloat(val, m_config.handMoveLimit);
        else if (key == "fov_step")          ok = parseFloat(val, m_config.fovStep);
        else if (key == "fov_min")           ok = parseFloat(val, m_config.fovMin);
        else if (key == "fov_max")           ok = parseFloat(val, m_config.fovMax);
        else if (key == "pointer_reach")     ok = parseFloat(val, m_config.pointerReach);
        else if (key == "pointer_min")       ok = parseFloat(val, m_config.pointerMin);
        else if (key == "pointer_max")       ok = parseFloat(val, m_config.pointerMax);
        else if (key == "pointer_step")      ok = parseFloat(val, m_config.pointerStep);
        else if (key == "eye_right")         ok = parseBool(val, m_config.eyeRight);
        else if (key == "mirror")            ok = parseBool(val, m_config.mirror);
        else if (key == "mirror_srgb")       ok = parseBool(val, m_config.mirrorSrgb);
        else if (key == "zoom")              ok = parseFloat(val, m_config.zoom);
        else if (key == "zoom_step")         ok = parseFloat(val, m_config.zoomStep);
        else if (key == "fov_scale")         ok = parseFloat(val, m_config.fovScale);
        else if (key == "press_depth")       ok = parseFloat(val, m_config.pressDepth);
        else if (key == "speed")             ok = parseFloat(val, m_config.speed);
        else if (key == "speed_step")        ok = parseFloat(val, m_config.speedStep);
        else if (key == "speed_min")         ok = parseFloat(val, m_config.speedMin);
        else if (key == "speed_max")         ok = parseFloat(val, m_config.speedMax);
        else if (key == "speed_rate")        ok = parseFloat(val, m_config.speedRate);
        else if (key == "rot_speed")         ok = parseFloat(val, m_config.rotSpeed);
        else if (key == "smoothing")         ok = parseFloat(val, m_config.smoothing);
        else if (key == "snap_smoothing")    ok = parseFloat(val, m_config.snapSmoothing);
        else if (key == "teleport_distance") ok = parseFloat(val, m_config.teleportDistance);
        else continue;

        if (!ok) {
            logLine("[config] ignored bad value for %s: %s", key.c_str(), val.c_str());
        }
    }

    // Keep the numbers usable even if the file was hand-edited into nonsense.
    m_config.speedMin = std::fmax(m_config.speedMin, 0.01f);
    m_config.speedMax = std::fmax(m_config.speedMax, m_config.speedMin + 0.01f);
    m_config.speed = std::fmin(std::fmax(m_config.speed, m_config.speedMin), m_config.speedMax);
    m_config.speedStep = std::fmax(m_config.speedStep, 0.01f);
    m_config.speedRate = std::fmin(std::fmax(m_config.speedRate, 0.05f), 10.0f);
    m_config.rotSpeed = std::fmin(std::fmax(m_config.rotSpeed, 5.0f), 720.0f);
    m_config.smoothing = std::fmin(std::fmax(m_config.smoothing, 0.5f), 120.0f);
    m_config.snapSmoothing = std::fmin(std::fmax(m_config.snapSmoothing, 1.0f), 1000.0f);
    m_config.mouseSensitivity = std::fmin(std::fmax(m_config.mouseSensitivity, 0.001f), 5.0f);
    m_config.handsBackDistance = std::fmin(std::fmax(m_config.handsBackDistance, 0.2f), 5.0f);
    m_config.handsBackDrop = std::fmin(std::fmax(m_config.handsBackDrop, 0.0f), 2.0f);
    m_config.handMoveSpeed = std::fmin(std::fmax(m_config.handMoveSpeed, 0.05f), 20.0f);
    m_config.handMoveLimit = std::fmin(std::fmax(m_config.handMoveLimit, 0.5f), 20.0f);
    m_config.fovStep = std::fmin(std::fmax(m_config.fovStep, 0.01f), 1.0f);
    m_config.fovMin = std::fmin(std::fmax(m_config.fovMin, 0.1f), 2.0f);
    m_config.fovMax = std::fmin(std::fmax(m_config.fovMax, m_config.fovMin + 0.05f), 4.0f);
    m_config.pointerMin = std::fmin(std::fmax(m_config.pointerMin, 0.05f), 20.0f);
    m_config.pointerMax = std::fmin(std::fmax(m_config.pointerMax, m_config.pointerMin + 0.05f), 20.0f);
    m_config.pointerStep = std::fmin(std::fmax(m_config.pointerStep, 0.01f), 1.0f);
    m_config.zoom = std::fmin(std::fmax(m_config.zoom, 1.0f), 4.0f);
    m_config.zoomStep = std::fmin(std::fmax(m_config.zoomStep, 0.01f), 1.0f);
    m_config.fovScale = std::fmin(std::fmax(m_config.fovScale, 0.5f), 2.0f);
    m_config.pointerReach = std::fmin(std::fmax(m_config.pointerReach, m_config.pointerMin),
                                      m_config.pointerMax);
    m_config.pressDepth = std::fmin(std::fmax(m_config.pressDepth, 0.0f), 0.3f);
    m_config.armX = std::fmin(std::fmax(m_config.armX, -3.0f), 3.0f);
    m_config.armY = std::fmin(std::fmax(m_config.armY, -3.0f), 3.0f);
    m_config.armZ = std::fmin(std::fmax(m_config.armZ, -3.0f), 3.0f);
    m_config.armYaw = std::fmin(std::fmax(m_config.armYaw, -360.0f), 360.0f);
    m_config.armPitch = std::fmin(std::fmax(m_config.armPitch, -360.0f), 360.0f);
    m_config.armRoll = std::fmin(std::fmax(m_config.armRoll, -360.0f), 360.0f);
    m_config.swipeX0 = std::fmin(std::fmax(m_config.swipeX0, -3.0f), 3.0f);
    m_config.swipeX1 = std::fmin(std::fmax(m_config.swipeX1, -3.0f), 3.0f);
    m_config.swipeY = std::fmin(std::fmax(m_config.swipeY, -3.0f), 3.0f);
    m_config.swipeZ = std::fmin(std::fmax(m_config.swipeZ, -3.0f), 3.0f);
    m_config.swipeSeconds = std::fmin(std::fmax(m_config.swipeSeconds, 0.05f), 5.0f);
}

}
