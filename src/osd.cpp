#include "osd.h"

#include "freecam.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cwchar>

namespace le {
namespace {

constexpr const wchar_t* kClassName = L"LEFreecamOSD";
constexpr int kWidth = 420;
constexpr int kHeight = 330;
constexpr int kPad = 10;
constexpr int kRowHeight = 24;

// The Orion Drift spectator palette, sampled off their own GUI: near-black window, a navy
// title strip, grey control rows, lavender fill, white values.
constexpr COLORREF kWindow = RGB(20, 20, 23);
constexpr COLORREF kTitle = RGB(10, 10, 50);
constexpr COLORREF kControl = RGB(46, 46, 46);
constexpr COLORREF kAccent = RGB(140, 130, 255);
constexpr COLORREF kWhite = RGB(255, 255, 255);
constexpr COLORREF kSoft = RGB(216, 216, 226);
constexpr COLORREF kDim = RGB(130, 130, 145);
constexpr COLORREF kAlarm = RGB(232, 120, 110);
constexpr COLORREF kIdle = RGB(235, 190, 110);

HANDLE g_thread = nullptr;
HWND   g_window = nullptr;
volatile bool g_stop = false;

HMODULE moduleHandle()
{
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&moduleHandle), &module);
    return module;
}

HFONT makeFont(int size, int weight)
{
    return CreateFontW(-size, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, L"Consolas");
}

void fillSolid(HDC dc, const RECT& area, COLORREF colour)
{
    HBRUSH brush = CreateSolidBrush(colour);
    FillRect(dc, &area, brush);
    DeleteObject(brush);
}

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_TIMER: {
        const bool visible = Freecam::get().osdEnabled();
        ShowWindow(hwnd, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        if (dc == nullptr) {
            return 0;
        }

        RECT client{};
        GetClientRect(hwnd, &client);
        fillSolid(dc, client, kWindow);

        SetBkMode(dc, TRANSPARENT);

        HFONT mono = makeFont(14, FW_NORMAL);
        HFONT monoBold = makeFont(14, FW_SEMIBOLD);
        HFONT small = makeFont(12, FW_NORMAL);

        const auto text = [&](HFONT face, COLORREF colour, int x, int y, const wchar_t* value) {
            HGDIOBJ previous = SelectObject(dc, face);
            SetTextColor(dc, colour);
            TextOutW(dc, x, y, value, static_cast<int>(wcslen(value)));
            SelectObject(dc, previous);
        };
        const auto right = [&](HFONT face, COLORREF colour, int xRight, int y, const wchar_t* value) {
            SIZE size{};
            HGDIOBJ previous = SelectObject(dc, face);
            GetTextExtentPoint32W(dc, value, static_cast<int>(wcslen(value)), &size);
            SetTextColor(dc, colour);
            TextOutW(dc, xRight - size.cx, y, value, static_cast<int>(wcslen(value)));
            SelectObject(dc, previous);
        };

        const Freecam::Status status = Freecam::get().status();

        // Title strip: caret, name, state, the way their camera window reads.
        RECT strip{ 0, 0, kWidth, 22 };
        fillSolid(dc, strip, kTitle);

        POINT caret[3] = { { 10, 8 }, { 10, 14 }, { 15, 11 } };
        HBRUSH caretBrush = CreateSolidBrush(kAccent);
        HGDIOBJ oldBrush = SelectObject(dc, caretBrush);
        HPEN caretPen = CreatePen(PS_NULL, 0, kAccent);
        HGDIOBJ oldPen = SelectObject(dc, caretPen);
        Polygon(dc, caret, 3);
        SelectObject(dc, oldPen);
        SelectObject(dc, oldBrush);
        DeleteObject(caretPen);
        DeleteObject(caretBrush);

        text(small, kWhite, 22, 4, L"LONE ECHO   SPECTATOR FREECAM");
        right(small, status.enabled ? kAccent : kIdle, kWidth - kPad, 4,
              status.enabled ? L"ARMED" : L"SAFE");

        wchar_t value[96];
        const auto row = [&](int y, float fraction, const wchar_t* shown, const wchar_t* label) {
            RECT control{ kPad, y, kWidth - kPad, y + kRowHeight };
            fillSolid(dc, control, kControl);

            if (fraction > 0.0f) {
                const float clamped = fraction > 1.0f ? 1.0f : fraction;
                RECT filled = control;
                filled.right = control.left +
                               static_cast<int>((control.right - control.left) * clamped);
                if (filled.right > filled.left) {
                    fillSolid(dc, filled, kAccent);
                }
                RECT grip{ filled.right - 1, control.top + 4, filled.right + 1, control.bottom - 4 };
                if (grip.left > control.left) {
                    fillSolid(dc, grip, kWhite);
                }
            }

            text(monoBold, kWhite, control.left + 10, y + 4, shown);
            right(small, kSoft, control.right - 10, y + 5, label);
        };

        std::swprintf(value, 96, L"%.1f m/s", status.speed);
        row(30, status.speedMax > 0.0f ? status.speed / status.speedMax : 0.0f,
            value, L"Move Speed");

        std::swprintf(value, 96, L"%.2f m", status.reach);
        row(58, status.reachMax > status.reachMin
                    ? (status.reach - status.reachMin) / (status.reachMax - status.reachMin)
                    : 0.0f,
            value, L"Arm Reach");

        std::swprintf(value, 96, L"%.2f m", status.travel);
        row(86, 0.0f, value, L"Travelled");

        std::swprintf(value, 96, L"%.2f x  (%s)", status.fov, status.eyeRight ? L"R" : L"L");
        row(114, status.fovMax > status.fovMin
                    ? (status.fov - status.fovMin) / (status.fovMax - status.fovMin)
                    : 0.0f,
            value, L"FOV");

        RECT rule{ kPad, 148, kWidth - kPad, 149 };
        fillSolid(dc, rule, kControl);

        text(small, kDim, kPad, 156, L"WASD  planar         E / Q  up down      Shift / Ctrl  throttle");
        text(small, kDim, kPad, 175, L"Mouse  pan           RMB drag  roll      Caps  smoothing");
        text(small, kDim, kPad, 194, L"Wheel  arm reach     - / =  FOV          F10  eye   Num0  reset");
        text(small, kDim, kPad, 213, L"Ins  arm / safe      Del  reset pose    End  dash   [ ]  speed");
        text(small, kDim, kPad, 232, L"M menu  T L-stick  F/G trig  H stow  Z/X grip  \" both");
        text(small, kDim, kPad, 251, L"' L-hand arrows    / R-hand WASD    R reset hands");
        text(small, kDim, kPad, 270, L"J  arm computer    K  swipe slider    P  phase");
        right(small, status.noclip ? kAccent : kDim, kWidth - kPad, 251, L"NOCLIP");
        if (status.phase) {
            right(small, kAlarm, kWidth - kPad, 270, L"PHASE ON");
        }

        RECT foot{ kPad, 294, kWidth - kPad, 295 };
        fillSolid(dc, foot, kControl);

        if (status.handsBack) {
            text(small, kIdle, kPad, 300, L"hands stowed behind head -- H to return");
        } else if (status.armSwipe) {
            text(small, kIdle, kPad, 300, L"arm computer: swiping unlock slider");
        } else if (status.armPose) {
            text(small, kIdle, kPad, 300, L"arm computer up -- K swipes, J lowers");
        } else if (status.leftHandManual && status.rightHandManual) {
            text(small, kIdle, kPad, 300, L"manual hands: arrows L / WASD+EQ R -- R resets");
        } else if (status.leftHandManual) {
            text(small, kIdle, kPad, 300, L"left hand manual (arrows) -- R resets hands");
        } else if (status.rightHandManual) {
            text(small, kIdle, kPad, 300, L"right hand manual (WASD + E/Q) -- R resets");
        } else if (!status.hooked) {
            text(small, kIdle, kPad, 300, L"waiting for the Oculus runtime");
        } else if (!status.enabled) {
            text(small, kIdle, kPad, 300, L"camera safe -- Insert to arm");
        } else if (status.pointer) {
            text(small, kSoft, kPad, 300, L"hand on the centre ray");
        } else {
            text(small, kSoft, kPad, 300, L"camera only");
        }
        right(small, kSoft, kWidth - kPad, 300, status.smooth ? L"EASE" : L"SNAP");

        const HFONT faces[] = { mono, monoBold, small };
        for (HFONT face : faces) {
            if (face != nullptr) {
                DeleteObject(face);
            }
        }

        EndPaint(hwnd, &paint);
        return 0;
    }

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        g_window = nullptr;
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

DWORD WINAPI threadProc(void*)
{
    const HMODULE module = moduleHandle();

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = &windowProc;
    windowClass.hInstance = module;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kClassName;
    RegisterClassExW(&windowClass);

    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kClassName, L"LEFreecam", WS_POPUP,
        16, 16, kWidth, kHeight,
        nullptr, nullptr, module, nullptr);

    if (hwnd == nullptr) {
        UnregisterClassW(kClassName, module);
        return 0;
    }

    SetLayeredWindowAttributes(hwnd, 0, 232, LWA_ALPHA);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetTimer(hwnd, 1, 150, nullptr);
    g_window = hwnd;

    MSG message{};
    while (!g_stop && GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    if (IsWindow(hwnd)) {
        KillTimer(hwnd, 1);
        DestroyWindow(hwnd);
    }
    UnregisterClassW(kClassName, module);
    return 0;
}

}

void osdStart()
{
    if (g_thread != nullptr) {
        return;
    }
    g_stop = false;
    g_thread = CreateThread(nullptr, 0, &threadProc, nullptr, 0, nullptr);
}

void osdStop()
{
    g_stop = true;
    if (g_window != nullptr) {
        PostMessageW(g_window, WM_CLOSE, 0, 0);
    }
    if (g_thread != nullptr) {
        WaitForSingleObject(g_thread, 2000);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }
}

}
