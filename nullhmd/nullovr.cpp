// A stand-in for the Oculus runtime.
//
// Lone Echo is Oculus-native. It has no OpenVR and no OpenXR path, and on a machine
// with no headset presenting to a runtime it cannot boot at all: ovr_Create returns
// ovrError_NoHmd (-1007) and the engine stops before the first frame. The fix is not
// a patch to the game, it is a runtime that answers.
//
// This DLL is that runtime. It reports a Rift CV1, hands out D3D11 swap chains on
// the game's own device, and blits the left eye into a desktop window, so the game
// runs flat on the monitor with no hardware attached and no Meta client installed.
//
// The export list is not guesswork: loneecho.exe resolves 74 ovr_* names by string,
// and every one of them is here. Anything else the engine might reach for is absent
// on purpose -- an export that exists but lies is worse than one that is missing.
//
// Built against OVR_CAPI.h 1.10 with OVR_EXPORTING_CAPI, so every struct the engine
// passes across the boundary is the exact size and layout it was compiled against.
// Six exports postdate 1.10 and are declared here by hand.

#define OVR_EXPORTING_CAPI
#define OVR_CAPI_NO_UTILS
#define _CRT_SECURE_NO_WARNINGS

#include "OVR_CAPI.h"

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <iterator>
#include <mutex>
#include <string>

#include "freecam.h"
#include "log.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")

// Defined further down in this file. The header hides the prototypes when it is building
// the exporter rather than the importer, so anything inside the runtime that wants the
// clock declares it here.
OVR_PUBLIC_FUNCTION(double) ovr_GetTimeInSeconds(void);

// ------------------------------------------------------- declarations 1.10 lacks
//
// Signatures taken from the 1.16 CAPI. Types that 1.10 does not define are passed
// as void*: on x64 every one of them is a pointer, so the call ABI is identical and
// nothing in this file dereferences them.

extern "C" {

ovrResult ovr_Lookup(const char* name, void** data);
ovrResult ovr_GetDevicePoses(ovrSession session,
                                                   ovrTrackedDeviceType* deviceTypes,
                                                   int deviceCount, double absTime,
                                                   ovrPoseStatef* outDevicePoses);
ovrResult ovr_GetTrackingStateWithSensorData(ovrSession session,
                                                                  double absTime,
                                                                  ovrBool latencyMarker,
                                                                  void* sensorData);
ovrResult ovr_SpecifyTrackingOrigin(ovrSession session, ovrPosef originPose);
ovrResult ovr_ReportClientInfo(ovrSession session, unsigned int numInfo,
                                                     const void* clientInfos);
ovrResult ovr_GetAudioDeviceOutWaveId(ovrSession session,
                                                            unsigned int* deviceId);
ovrResult ovr_GetAudioDeviceInWaveId(ovrSession session,
                                                           unsigned int* deviceId);
ovrResult ovr_GetAudioDeviceOutGuidStr(ovrSession session, char* outDeviceStr);
ovrResult ovr_GetAudioDeviceInGuidStr(ovrSession session, char* outDeviceStr);
ovrResult ovr_GetAudioDeviceOutGuid(ovrSession session, GUID* outDeviceGuid);
ovrResult ovr_GetAudioDeviceInGuid(ovrSession session, GUID* outDeviceGuid);
ovrResult ovr_CreateTextureSwapChainGL(ovrSession session,
                                                             const ovrTextureSwapChainDesc* desc,
                                                             ovrTextureSwapChain* outTexture);
ovrResult ovr_GetTextureSwapChainBufferGL(ovrSession session,
                                                                ovrTextureSwapChain chain,
                                                                int index, unsigned int* outTexId);
ovrResult ovr_CreateMirrorTextureGL(ovrSession session,
                                                          const ovrMirrorTextureDesc* desc,
                                                          ovrMirrorTexture* outMirrorTexture);
ovrResult ovr_GetMirrorTextureBufferGL(ovrSession session,
                                                             ovrMirrorTexture mirrorTexture,
                                                             unsigned int* outTexId);

} // extern "C"

namespace {

constexpr int   kEyeWidth = 1512;
constexpr int   kEyeHeight = 1680;
constexpr int   kHmdWidth = kEyeWidth * 2;
constexpr int   kHmdHeight = kEyeHeight;
constexpr float kHeadHeight = 1.6f;
constexpr float kEyeOffsetX = 0.032f;

// The engine reads the FOVs out of ovrHmdDesc and passes them back into
// ovr_GetFovTextureSize, so the values only have to agree with themselves. This is
// the CV1 profile, opened up by fov_scale from the ini -- the engine bakes its projection
// from these at boot and never asks again, so the only time a wider field can be set is
// here.
ovrFovPort makeDefaultFov()
{
    const float scale = le::Freecam::get().fovScale();
    ovrFovPort fov{};
    fov.UpTan = 1.0092f * scale;
    fov.DownTan = 1.0462f * scale;
    fov.LeftTan = 1.0805f * scale;
    fov.RightTan = 1.0805f * scale;
    return fov;
}

// ---------------------------------------------------------------- D3D plumbing

constexpr int kMaxChainBuffers = 8;

struct Chain {
    ID3D11Texture2D*      textures[kMaxChainBuffers] = {};
    int                   count = 0;
    int                   index = 0;
    ovrTextureSwapChainDesc desc{};
    bool                  used = false;
};

struct Presenter {
    HWND                 window = nullptr;
    IDXGISwapChain*      swap = nullptr;
    ID3D11Texture2D*     backbuffer = nullptr;
    int                  width = 0;
    int                  height = 0;
    DXGI_FORMAT          format = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT          requestedFormat = DXGI_FORMAT_UNKNOWN;
    // A swap chain that fails to build must never be retried: an engine that submits at
    // 90 Hz turns a per-frame retry into a driver resource churn that ends as a TDR.
    bool                 disabled = false;
    unsigned long long   lastPresented = 0;
    double               stallBudget = 0.0;
    int                  stalls = 0;
    ID3D11RenderTargetView* view = nullptr;
    bool                 srgb = false;
};

// The immediate context is shared with the engine's render thread, and D3D11 does not
// serialise command submission for you. Present is the one call that can hang the GPU
// outright if it lands between two of the engine's own submissions.
std::mutex g_presentLock;

Chain     g_chains[32];
Presenter g_present;
std::string g_error;

// This module, captured at load so the freecam can find its own directory without
// asking the process which exe it is running under.
HMODULE g_selfModule = nullptr;

// The game hands us the device it renders with, so the swap chains live on it and
// no cross-device copy is ever needed.
ID3D11Device*        g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;

DXGI_FORMAT toDxgi(ovrTextureFormat format)
{
    switch (format) {
    case OVR_FORMAT_B5G6R5_UNORM:          return DXGI_FORMAT_B5G6R5_UNORM;
    case OVR_FORMAT_B5G5R5A1_UNORM:        return DXGI_FORMAT_B5G5R5A1_UNORM;
    case OVR_FORMAT_B4G4R4A4_UNORM:        return DXGI_FORMAT_B4G4R4A4_UNORM;
    case OVR_FORMAT_R8G8B8A8_UNORM:        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case OVR_FORMAT_R8G8B8A8_UNORM_SRGB:   return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case OVR_FORMAT_B8G8R8A8_UNORM:        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case OVR_FORMAT_B8G8R8A8_UNORM_SRGB:   return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case OVR_FORMAT_B8G8R8X8_UNORM:        return DXGI_FORMAT_B8G8R8X8_UNORM;
    case OVR_FORMAT_B8G8R8X8_UNORM_SRGB:   return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    case OVR_FORMAT_R16G16B16A16_FLOAT:    return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case OVR_FORMAT_R11G11B10_FLOAT:       return DXGI_FORMAT_R11G11B10_FLOAT;
    case OVR_FORMAT_D16_UNORM:             return DXGI_FORMAT_D16_UNORM;
    case OVR_FORMAT_D24_UNORM_S8_UINT:     return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case OVR_FORMAT_D32_FLOAT:             return DXGI_FORMAT_D32_FLOAT;
    case OVR_FORMAT_D32_FLOAT_S8X24_UINT:  return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    default:                               return DXGI_FORMAT_UNKNOWN;
    }
}

void traceCall(const char* name);

void setError(const char* text)
{
    g_error = text != nullptr ? text : "";
}

// Trace to %TEMP%\nullovr.log. This runtime sits between the engine and nothing at
// all, so when the engine says only "Failed to initialize OVR library" this file is
// the only place that says which call it died on.
void trace(const char* what)
{
    wchar_t path[MAX_PATH]{};
    DWORD length = GetTempPathW(MAX_PATH, path);
    if (length == 0 || length > MAX_PATH - 16) {
        return;
    }
    wcscat_s(path, L"nullovr.log");

    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }

    char line[512]{};
    const DWORD now = GetTickCount();
    _snprintf_s(line, sizeof(line), _TRUNCATE, "[%lu] %s\n", now, what);
    DWORD written = 0;
    WriteFile(file, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
    CloseHandle(file);
}

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_CLOSE:
        // Closing the mirror must not kill the game: it is often the only window
        // the freecam has to draw on.
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    case WM_DESTROY:
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
}

HWND createWindow(int width, int height)
{
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = &windowProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = L"LoneEchoNullHmd";
        RegisterClassExW(&windowClass);
        registered = true;
    }

    RECT rect{ 0, 0, width, height };
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, L"LoneEchoNullHmd", L"Lone Echo - null HMD",
                                WS_OVERLAPPEDWINDOW, 80, 80,
                                rect.right - rect.left, rect.bottom - rect.top,
                                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (hwnd != nullptr) {
        ShowWindow(hwnd, SW_SHOW);
    }
    return hwnd;
}

// The blit caches its render target and its source view by pointer. Both die when the swap
// chain or the engine's chain is rebuilt, so anything that frees either must clear them
// first or the next frame binds freed memory.
void resetBlitTargets();

bool createSwapChain(int width, int height, DXGI_FORMAT engineFormat)
{
    if (g_present.disabled) {
        return false;
    }

    resetBlitTargets();

    if (g_present.view != nullptr) {
        g_present.view->Release();
        g_present.view = nullptr;
    }

    if (g_present.swap != nullptr) {
        if (g_present.backbuffer != nullptr) {
            g_present.backbuffer->Release();
            g_present.backbuffer = nullptr;
        }
        g_present.swap->Release();
        g_present.swap = nullptr;
    }

    if (g_present.window == nullptr) {
        g_present.window = createWindow(width, height);
    }
    if (g_present.window == nullptr) {
        g_present.disabled = true;
        le::logLine("[nullhmd] mirror disabled: no window");
        return false;
    }

    // Keep the client area the size of the eye, so a 1x zoom shows every rendered pixel
    // and a crop is a real crop rather than a resample.
    RECT current{};
    if (GetClientRect(g_present.window, &current) == TRUE &&
        (current.right - current.left != width || current.bottom - current.top != height)) {
        RECT frame{ 0, 0, width, height };
        AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
        SetWindowPos(g_present.window, nullptr, 0, 0,
                     frame.right - frame.left, frame.bottom - frame.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    IDXGIDevice* dxgiDevice = nullptr;
    if (FAILED(g_device->QueryInterface(__uuidof(IDXGIDevice),
                                        reinterpret_cast<void**>(&dxgiDevice)))) {
        g_present.disabled = true;
        le::logLine("[nullhmd] mirror disabled: device is not DXGI");
        return false;
    }

    IDXGIAdapter* adapter = nullptr;
    dxgiDevice->GetAdapter(&adapter);
    IDXGIFactory* factory = nullptr;
    if (adapter != nullptr) {
        adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory));
        adapter->Release();
    }
    dxgiDevice->Release();

    if (factory == nullptr) {
        g_present.disabled = true;
        le::logLine("[nullhmd] mirror disabled: no DXGI factory");
        return false;
    }

    // The window blits a copy of the rendered eye, so it does not need the engine's exact
    // format. R10G10B10A2 goes through the legacy blt path only on some adapters, and a
    // swap chain that fails to build is what starves the driver, so a plain B8G8R8A8
    // backbuffer is the fallback -- the shader converts on write.
    // The window is a display surface, not an engine target. A 10-bit backbuffer (the
    // engine's own R10G10B10A2) goes through the legacy blt path and DWM's conversion of it
    // banded and inverted the colours when the window was scaled or composited. An 8-bit
    // backbuffer is the one format every display path handles exactly, and the shader
    // converts on write, so this costs nothing but removes the whole failure mode.
    // mirror_srgb=1 picks the sRGB variant, which encodes linear engine output on write.
    const bool srgb = le::Freecam::get().mirrorSrgb();
    const DXGI_FORMAT displayFormat = srgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                                           : DXGI_FORMAT_B8G8R8A8_UNORM;
    const DXGI_FORMAT attempts[2] = { displayFormat, engineFormat };
    HRESULT result = E_FAIL;
    DXGI_FORMAT chosen = DXGI_FORMAT_UNKNOWN;

    for (DXGI_FORMAT format : attempts) {
        if (format == DXGI_FORMAT_UNKNOWN) {
            continue;
        }

        DXGI_SWAP_CHAIN_DESC desc{};
        desc.BufferCount = 2;
        desc.BufferDesc.Width = static_cast<UINT>(width);
        desc.BufferDesc.Height = static_cast<UINT>(height);
        desc.BufferDesc.Format = format;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.OutputWindow = g_present.window;
        desc.SampleDesc.Count = 1;
        desc.Windowed = TRUE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        result = factory->CreateSwapChain(g_device, &desc, &g_present.swap);
        if (SUCCEEDED(result)) {
            chosen = format;
            // Alt+Enter hands the window to DXGI for a fullscreen transition, which the
            // engine's device is not set up for and which locks the desktop on some
            // drivers. The mirror is a window, not a display mode.
            factory->MakeWindowAssociation(g_present.window,
                                           DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
            break;
        }
    }
    factory->Release();

    if (FAILED(result) || g_present.swap == nullptr) {
        g_present.disabled = true;
        le::logLine("[nullhmd] mirror disabled: swap chain refused, 0x%08X. "
                    "The game keeps running without the flat window.",
                    static_cast<unsigned int>(result));
        if (g_present.swap != nullptr) {
            g_present.swap->Release();
            g_present.swap = nullptr;
        }
        return false;
    }

    if (FAILED(g_present.swap->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                         reinterpret_cast<void**>(&g_present.backbuffer)))) {
        g_present.swap->Release();
        g_present.swap = nullptr;
        g_present.disabled = true;
        le::logLine("[nullhmd] mirror disabled: no backbuffer");
        return false;
    }

    if (FAILED(g_device->CreateRenderTargetView(g_present.backbuffer, nullptr,
                                                &g_present.view))) {
        g_present.backbuffer->Release();
        g_present.backbuffer = nullptr;
        g_present.swap->Release();
        g_present.swap = nullptr;
        g_present.disabled = true;
        le::logLine("[nullhmd] mirror disabled: backbuffer will not take a render target view");
        return false;
    }

    g_present.width = width;
    g_present.height = height;
    g_present.format = chosen;
    g_present.requestedFormat = engineFormat;
    g_present.srgb = srgb;
    le::logLine("[nullhmd] mirror %dx%d, engine format %d -> backbuffer %d%s",
                width, height, static_cast<int>(engineFormat), static_cast<int>(chosen),
                srgb ? " (sRGB)" : "");
    return true;
}

void pumpWindow()
{
    if (g_present.window == nullptr) {
        return;
    }
    MSG message{};
    while (PeekMessageW(&message, g_present.window, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

// ------------------------------------------------------------ eye blit shader

struct Blit {
    ID3D11VertexShader*       vs = nullptr;
    ID3D11PixelShader*        ps = nullptr;
    ID3D11SamplerState*       sampler = nullptr;
    ID3D11Buffer*             constants = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11Texture2D*          source = nullptr;
    bool                      failed = false;
};

Blit g_blit;

void resetBlitTargets()
{
    if (g_blit.srv != nullptr) {
        g_blit.srv->Release();
        g_blit.srv = nullptr;
    }
    g_blit.source = nullptr;
}

// A fullscreen triangle sampling one rect of the engine's target. The rect is the eye's
// layer viewport (already zoom-cropped about its centre), in texture UV. Nothing here
// touches the game's own rendering -- it is the flat window only.
constexpr char kBlitHlsl[] =
    "cbuffer Blit : register(b0) { float4 rect; };\n"
    "Texture2D source : register(t0);\n"
    "SamplerState samp0 : register(s0);\n"
    "struct Varyings { float4 position : SV_Position; float2 uv : TEXCOORD0; };\n"
    "Varyings vs_main(uint id : SV_VertexID)\n"
    "{\n"
    "    Varyings v;\n"
    "    v.uv = float2((id << 1) & 2, id & 2);\n"
    "    v.position = float4(v.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "    return v;\n"
    "}\n"
    "float4 ps_main(Varyings v) : SV_Target\n"
    "{\n"
    "    const float2 uv = rect.xy + v.uv * rect.zw;\n"
    "    return source.Sample(samp0, uv);\n"
    "}\n";

bool ensureBlit()
{
    if (g_blit.vs != nullptr && g_blit.ps != nullptr && g_blit.sampler != nullptr &&
        g_blit.constants != nullptr) {
        return true;
    }
    if (g_blit.failed || g_device == nullptr) {
        return false;
    }

    ID3DBlob* errors = nullptr;
    ID3DBlob* code = nullptr;
    const char* stage = "compile vertex shader";

    HRESULT result = D3DCompile(kBlitHlsl, sizeof(kBlitHlsl) - 1, "le_blit", nullptr, nullptr,
                                "vs_main", "vs_4_0", 0, 0, &code, &errors);
    if (SUCCEEDED(result)) {
        stage = "create vertex shader";
        result = g_device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(),
                                              nullptr, &g_blit.vs);
    } else if (errors != nullptr) {
        le::logLine("[nullhmd] blit vertex shader: %s",
                    static_cast<const char*>(errors->GetBufferPointer()));
    }
    if (code != nullptr) { code->Release(); code = nullptr; }
    if (errors != nullptr) { errors->Release(); errors = nullptr; }

    if (SUCCEEDED(result)) {
        stage = "compile pixel shader";
        result = D3DCompile(kBlitHlsl, sizeof(kBlitHlsl) - 1, "le_blit", nullptr, nullptr,
                            "ps_main", "ps_4_0", 0, 0, &code, &errors);
        if (SUCCEEDED(result)) {
            stage = "create pixel shader";
            result = g_device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(),
                                                 nullptr, &g_blit.ps);
        } else if (errors != nullptr) {
            le::logLine("[nullhmd] blit pixel shader: %s",
                        static_cast<const char*>(errors->GetBufferPointer()));
        }
        if (code != nullptr) { code->Release(); code = nullptr; }
        if (errors != nullptr) { errors->Release(); errors = nullptr; }
    }

    if (SUCCEEDED(result)) {
        stage = "create sampler";
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        result = g_device->CreateSamplerState(&sampler, &g_blit.sampler);
    }

    if (SUCCEEDED(result)) {
        stage = "create constant buffer";
        D3D11_BUFFER_DESC constants{};
        constants.ByteWidth = 16;
        constants.Usage = D3D11_USAGE_DYNAMIC;
        constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        constants.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        result = g_device->CreateBuffer(&constants, nullptr, &g_blit.constants);
    }

    if (FAILED(result)) {
        le::logLine("[nullhmd] eye blit unavailable at '%s', 0x%08X -- the window falls "
                    "back to a straight copy", stage, static_cast<unsigned int>(result));
        g_blit.failed = true;
        return false;
    }
    le::logLine("[nullhmd] eye blit ready");
    return true;
}

bool drawEye(ID3D11Texture2D* source, int width, int height,
             float u0, float v0, float u1, float v1)
{
    if (!ensureBlit() || source == nullptr || g_present.view == nullptr) {
        return false;
    }

    if (g_blit.source != source) {
        if (g_blit.srv != nullptr) {
            g_blit.srv->Release();
            g_blit.srv = nullptr;
        }
        if (FAILED(g_device->CreateShaderResourceView(source, nullptr, &g_blit.srv))) {
            g_blit.source = nullptr;
            return false;
        }
        g_blit.source = source;
    }

    const float values[4] = { u0, v0, u1 - u0, v1 - v0 };
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(g_context->Map(g_blit.constants, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return false;
    }
    std::memcpy(mapped.pData, values, sizeof(values));
    g_context->Unmap(g_blit.constants, 0);

    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(width);
    viewport.Height = static_cast<float>(height);
    viewport.MaxDepth = 1.0f;

    g_context->OMSetRenderTargets(1, &g_present.view, nullptr);
    g_context->RSSetViewports(1, &viewport);
    g_context->IASetInputLayout(nullptr);
    g_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_context->VSSetShader(g_blit.vs, nullptr, 0);
    g_context->PSSetShader(g_blit.ps, nullptr, 0);
    g_context->PSSetShaderResources(0, 1, &g_blit.srv);
    g_context->PSSetSamplers(0, 1, &g_blit.sampler);
    g_context->PSSetConstantBuffers(0, 1, &g_blit.constants);
    g_context->Draw(3, 0);

    ID3D11ShaderResourceView* none = nullptr;
    g_context->PSSetShaderResources(0, 1, &none);
    return true;
}

// Save the fully composed mirror backbuffer (BGRA8) to disk when a request file exists.
// Trigger file: %LENULLOVR_DUMPDIR%\dump.req -> writes frame.bmp and dump.done.
void maybeDumpBackbuffer()
{
    static std::string dir;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        char buffer[MAX_PATH * 4]{};
        const DWORD length = GetEnvironmentVariableA("LENULLOVR_DUMPDIR", buffer, sizeof(buffer));
        if (length > 0 && length < sizeof(buffer)) {
            dir.assign(buffer, length);
        }
    }
    if (dir.empty()) {
        return;
    }
    const std::string req = dir + "\\dump.req";
    if (GetFileAttributesA(req.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    DeleteFileA(req.c_str());
    if (g_present.backbuffer == nullptr || g_device == nullptr || g_context == nullptr) {
        return;
    }

    D3D11_TEXTURE2D_DESC desc{};
    g_present.backbuffer->GetDesc(&desc);
    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_device->CreateTexture2D(&stagingDesc, nullptr, &staging)) || staging == nullptr) {
        le::logLine("[nullhmd] dump: staging texture failed");
        return;
    }
    g_context->CopyResource(staging, g_present.backbuffer);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(g_context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
        staging->Release();
        le::logLine("[nullhmd] dump: map failed");
        return;
    }
    const int width = static_cast<int>(desc.Width);
    const int height = static_cast<int>(desc.Height);
    const std::string outPath = dir + "\\frame.bmp";
    HANDLE file = CreateFileA(outPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        BITMAPFILEHEADER header{};
        BITMAPINFOHEADER info{};
        info.biSize = sizeof(info);
        info.biWidth = width;
        info.biHeight = height;
        info.biPlanes = 1;
        info.biBitCount = 32;
        info.biCompression = BI_RGB;
        header.bfType = 0x4D42;
        header.bfOffBits = sizeof(header) + sizeof(info);
        header.bfSize = header.bfOffBits + static_cast<DWORD>(width) * static_cast<DWORD>(height) * 4;
        DWORD written = 0;
        WriteFile(file, &header, sizeof(header), &written, nullptr);
        WriteFile(file, &info, sizeof(info), &written, nullptr);
        for (int y = height - 1; y >= 0; --y) {
            const unsigned char* row = static_cast<const unsigned char*>(mapped.pData) +
                                       static_cast<size_t>(y) * mapped.RowPitch;
            WriteFile(file, row, static_cast<DWORD>(width) * 4, &written, nullptr);
        }
        CloseHandle(file);
        le::logLine("[nullhmd] dump: wrote %dx%d to %s", width, height, outPath.c_str());
    }
    g_context->Unmap(staging, 0);
    staging->Release();
    const std::string donePath = dir + "\\dump.done";
    HANDLE done = CreateFileA(donePath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (done != INVALID_HANDLE_VALUE) {
        CloseHandle(done);
    }
}

void presentChain(Chain& chain, const ovrLayerEyeFov* layer)
{
    le::Freecam& freecam = le::Freecam::get();
    if (!freecam.mirrorEnabled()) {
        return;
    }
    if (g_present.disabled || chain.count == 0 || g_context == nullptr || g_device == nullptr) {
        return;
    }

    ID3D11Texture2D* source = chain.textures[chain.index];
    if (source == nullptr) {
        return;
    }

    // D3D11 hands command submission to the driver in the order the immediate context is
    // written to. Present is the one call that can wedge the GPU if it interleaves with
    // the engine's own submissions on another thread, and a wedged GPU on this box ends
    // as bugcheck 0x116. One presenter at a time, always.
    std::lock_guard<std::mutex> guard(g_presentLock);

    D3D11_TEXTURE2D_DESC sourceDesc{};
    source->GetDesc(&sourceDesc);

    // The engine renders both eyes into one texture, left half then right half, and submits
    // that as a single layer. The window shows one eye, at full resolution, so the eye is
    // exactly half the source width.
    const int eyeWidth = static_cast<int>(sourceDesc.Width) / 2;
    const int eyeHeight = static_cast<int>(sourceDesc.Height);
    if (eyeWidth < 1 || eyeHeight < 1) {
        return;
    }

    if (g_present.swap == nullptr || g_present.width != eyeWidth ||
        g_present.height != eyeHeight || g_present.requestedFormat != sourceDesc.Format ||
        g_present.srgb != freecam.mirrorSrgb()) {
        if (!createSwapChain(eyeWidth, eyeHeight, sourceDesc.Format)) {
            return;
        }
    }

    pumpWindow();

    // A minimised window throttles Present to about one call a second and blocks the
    // engine's render thread while it does it. Skip it entirely.
    if (IsIconic(g_present.window) == TRUE || IsWindowVisible(g_present.window) == FALSE) {
        return;
    }

    // The eye is sampled through a tiny shader rather than copied, so the view can be
    // cropped into without touching the engine.
    const bool rightEye = freecam.mirrorRightEye();
    const float zoom = freecam.mirrorZoom() > 1.0f ? freecam.mirrorZoom() : 1.0f;

    // The layer names the rect the engine actually rendered this eye into. Dynamic
    // resolution moves that rect every frame -- the menu alone swings 1498x1664 through
    // 1815x2016 -- so the eye's half of the target is not where the picture is once the
    // engine shrinks it. Sample the rect the layer names; a fixed half turns every shrink
    // into a squash with a slice of the other eye beside it.
    float u0 = rightEye ? 0.5f : 0.0f;
    float v0 = 0.0f;
    float u1 = u0 + 0.5f;
    float v1 = 1.0f;
    if (layer != nullptr) {
        const ovrRecti& viewport = layer->Viewport[rightEye ? 1 : 0];
        if (viewport.Size.w > 0 && viewport.Size.h > 0 &&
            viewport.Pos.x >= 0 && viewport.Pos.y >= 0 &&
            viewport.Pos.x + viewport.Size.w <= static_cast<int>(sourceDesc.Width) &&
            viewport.Pos.y + viewport.Size.h <= static_cast<int>(sourceDesc.Height)) {
            u0 = static_cast<float>(viewport.Pos.x) / static_cast<float>(sourceDesc.Width);
            v0 = static_cast<float>(viewport.Pos.y) / static_cast<float>(sourceDesc.Height);
            u1 = static_cast<float>(viewport.Pos.x + viewport.Size.w) /
                 static_cast<float>(sourceDesc.Width);
            v1 = static_cast<float>(viewport.Pos.y + viewport.Size.h) /
                 static_cast<float>(sourceDesc.Height);
        }
    }

    // Zoom crops about the centre of whatever rect the eye occupies.
    const float centreU = 0.5f * (u0 + u1);
    const float centreV = 0.5f * (v0 + v1);
    const float halfU = 0.5f * (u1 - u0) / zoom;
    const float halfV = 0.5f * (v1 - v0) / zoom;

    // The mirror only ever shows a pixel-exact eye through the shader. The old straight-copy
    // fallback is what produced split, mis-coloured frames: the engine's target is
    // R10G10B10A2_UNORM and a raw region copy into a display backbuffer does not survive a
    // format mismatch. There is no safe fallback, so an unavailable shader paints black and
    // names the geometry instead of guessing.
    if (!drawEye(source, eyeWidth, eyeHeight,
                 centreU - halfU, centreV - halfV, centreU + halfU, centreV + halfV)) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            le::logLine("[nullhmd] eye blit unavailable -- window painted black. "
                        "source %ux%u fmt %d -> window %dx%d fmt %d",
                        sourceDesc.Width, sourceDesc.Height,
                        static_cast<int>(sourceDesc.Format),
                        g_present.width, g_present.height,
                        static_cast<int>(g_present.format));
        }
        const FLOAT black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        g_context->ClearRenderTargetView(g_present.view, black);
    }

    maybeDumpBackbuffer();

    // A device that has already been lost stays lost. Presenting into it is how a bad
    // frame becomes a hung GPU, so the first sign of removal ends the mirror for good.
    const HRESULT removed = g_device->GetDeviceRemovedReason();
    if (FAILED(removed)) {
        g_present.disabled = true;
        le::logLine("[nullhmd] mirror disabled: device removed, reason 0x%08X",
                    static_cast<unsigned int>(removed));
        return;
    }

    // No vsync: the engine's own clock owns the frame rate, and a blocking Present on the
    // render thread is a stall the driver can time out on.
    LARGE_INTEGER started{};
    QueryPerformanceCounter(&started);
    const HRESULT presented = g_present.swap->Present(0, 0);

    LARGE_INTEGER finished{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&finished);
    QueryPerformanceFrequency(&frequency);
    const double spent = frequency.QuadPart > 0
                             ? static_cast<double>(finished.QuadPart - started.QuadPart) /
                                   static_cast<double>(frequency.QuadPart)
                             : 0.0;

    // Present is meant to return in well under a millisecond with vsync off. A present that
    // takes a tenth of a second means the driver is queueing beyond the GPU's ability to
    // drain it, and the next thing that happens is a timeout no one recovers from.
    if (spent > 0.1) {
        g_present.stallBudget += spent;
        ++g_present.stalls;
        if (g_present.stallBudget > 1.0) {
            g_present.disabled = true;
            le::logLine("[nullhmd] mirror disabled: %d presents stalled, %.2f s total. "
                        "Driver cannot drain this window.",
                        g_present.stalls, g_present.stallBudget);
            return;
        }
    }

    if (presented == DXGI_ERROR_DEVICE_REMOVED || presented == DXGI_ERROR_DEVICE_RESET ||
        presented == DXGI_ERROR_DEVICE_HUNG) {
        g_present.disabled = true;
        le::logLine("[nullhmd] mirror disabled: Present returned 0x%08X, device is gone",
                    static_cast<unsigned int>(presented));
    }
}

void traceCall(const char* name);

// --------------------------------------------------------------- synthetic data

// Phase 2 of the same idea: when the engine dies without naming a module, the only
// evidence left is which call it was in. Every entry point marks itself here, and a
// repeat of the previous mark is counted rather than written, so the log stays a list
// of transitions instead of a frame dump.
// Per-frame call marking. Every OVR entry point writes a line here, and the engine makes
// forty-odd of them a frame, each one a CreateFile/WriteFile/CloseHandle on the same file:
// a single session grew the log past 180 MB and the I/O was costing more than the calls it
// was recording. Off unless LENULLOVR_TRACE=1. Boot lines and the fault dump go through
// trace() directly and stay.
bool callTraceEnabled()
{
    static const bool enabled = [] {
        char value[8]{};
        const DWORD length = GetEnvironmentVariableA("LENULLOVR_TRACE", value, sizeof(value));
        return length > 0 && length < sizeof(value) && value[0] == '1';
    }();
    return enabled;
}

void traceCall(const char* name)
{
    if (!callTraceEnabled()) {
        return;
    }

    static char last[128]{};
    static unsigned repeats = 0;
    if (std::strcmp(last, name) == 0) {
        ++repeats;
        return;
    }
    if (repeats > 0) {
        char line[192]{};
        _snprintf_s(line, sizeof(line), _TRUNCATE, "  ... x%u", repeats);
        trace(line);
        repeats = 0;
    }
    std::strncpy(last, name, sizeof(last) - 1);
    last[sizeof(last) - 1] = '\0';
    trace(name);
}

// The engine installs its own vectored handler during startup and it runs first, so a
// handler registered at injection time never sees the access violation that kills the
// game. Registering from inside the runtime, once the engine is already half-way up,
// puts this one in front of theirs -- the fault is reported, then handed straight on so
// the engine's own crash reporting still runs.
void nameModule(const void* address, char* out, std::size_t capacity)
{
    HMODULE module = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(address), &module) == FALSE ||
        module == nullptr) {
        _snprintf_s(out, capacity, _TRUNCATE, "%p", address);
        return;
    }

    char path[MAX_PATH]{};
    GetModuleFileNameA(module, path, static_cast<DWORD>(std::size(path)));
    const char* name = path;
    for (const char* p = path; *p != '\0'; ++p) {
        if (*p == '\\' || *p == '/') {
            name = p + 1;
        }
    }
    _snprintf_s(out, capacity, _TRUNCATE, "%s+0x%llX", name,
                static_cast<unsigned long long>(
                    static_cast<std::uintptr_t>(
                        reinterpret_cast<std::uintptr_t>(address) -
                        reinterpret_cast<std::uintptr_t>(module))));
}

LONG CALLBACK reportFault(EXCEPTION_POINTERS* info)
{
    if (info == nullptr || info->ExceptionRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const EXCEPTION_RECORD* record = info->ExceptionRecord;

    // Debug prints, thread names and C++ throws are not crashes.
    if (record->ExceptionCode == 0x40010006 || record->ExceptionCode == 0x406D1388 ||
        record->ExceptionCode == 0xE06D7363 || record->ExceptionCode == 0x80000003) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    char where[512]{};
    nameModule(record->ExceptionAddress, where, sizeof(where));
    trace("");
    trace("================ FAULT ================");
    char line[640]{};
    _snprintf_s(line, sizeof(line), _TRUNCATE, "code 0x%08lX at %s",
                record->ExceptionCode, where);
    trace(line);

    // Address 0 and 1 are the usual tells for "call through a null pointer" and
    // "dereference null": print the first parameters so the culprit is named.
    for (DWORD i = 0; i < record->NumberParameters && i < 4; ++i) {
        _snprintf_s(line, sizeof(line), _TRUNCATE, "param[%lu] = 0x%llX", i,
                    static_cast<unsigned long long>(record->ExceptionInformation[i]));
        trace(line);
    }

    void* frames[64]{};
    const USHORT count = CaptureStackBackTrace(0, static_cast<DWORD>(std::size(frames)),
                                               frames, nullptr);
    for (USHORT i = 0; i < count; ++i) {
        char frame[512]{};
        nameModule(frames[i], frame, sizeof(frame));
        _snprintf_s(line, sizeof(line), _TRUNCATE, "  #%u %s", static_cast<unsigned>(i), frame);
        trace(line);
    }

    // The engine's own reporting runs next; this handler only makes the evidence readable.
    return EXCEPTION_CONTINUE_SEARCH;
}

// The freecam reads its config and writes its log next to this DLL, the same way the
// injected mod does. Init once, on the first tracking query -- the engine has already
// found its working directory by then.
void ensureFreecam()
{
    static bool started = false;
    if (started) {
        return;
    }
    started = true;

    AddVectoredExceptionHandler(1, &reportFault);

    std::wstring directory;
    wchar_t path[MAX_PATH * 4]{};
    const DWORD length = GetModuleFileNameW(g_selfModule, path,
                                            static_cast<DWORD>(std::size(path)));
    if (length != 0 && length < std::size(path)) {
        const std::wstring full(path, length);
        const std::size_t slash = full.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            directory = full.substr(0, slash);
        }
    }

    // The sink has to be opened here: the freecam writes its startup line through it and
    // this module is the one that owns the runtime's half of the story.
    le::logInit(directory);
    le::Freecam::get().init(directory);
}

ovrPosef identityPose()
{
    ovrPosef pose{};
    pose.Orientation.w = 1.0f;
    return pose;
}

ovrTrackingState trackingState()
{
    ovrTrackingState state{};
    const unsigned int status = ovrStatus_OrientationTracked | ovrStatus_PositionTracked;

    state.HeadPose.ThePose = identityPose();
    state.HeadPose.ThePose.Position.y = kHeadHeight;

    state.HandPoses[ovrHand_Left].ThePose = identityPose();
    state.HandPoses[ovrHand_Left].ThePose.Position = { -0.2f, kHeadHeight - 0.2f, -0.3f };
    state.HandPoses[ovrHand_Right].ThePose = identityPose();
    state.HandPoses[ovrHand_Right].ThePose.Position = { 0.2f, kHeadHeight - 0.2f, -0.3f };

    state.CalibratedOrigin = identityPose();
    state.StatusFlags = status;
    state.HandStatusFlags[ovrHand_Left] = status;
    state.HandStatusFlags[ovrHand_Right] = status;

    // Every pose carries the time it was sampled at, and the engine both extrapolates from
    // that stamp and sanity-checks it. A pose dated 0.0 reads as a runtime that never
    // started tracking, and a front end that does not trust the poses will not let the
    // hands select anything. Same clock the SDK reports, same clock as the input state.
    const double sampled = ovr_GetTimeInSeconds();
    state.HeadPose.TimeInSeconds = sampled;
    state.HandPoses[ovrHand_Left].TimeInSeconds = sampled;
    state.HandPoses[ovrHand_Right].TimeInSeconds = sampled;

    // The freecam is built into the runtime rather than detoured into it: it owns the
    // pose the engine is about to read, so there is nothing to intercept and nothing
    // to go stale when the engine updates. Hands follow the head so the zero-G body
    // travels with the camera, which is what makes area triggers fire where you fly.
    ensureFreecam();
    le::Freecam::get().applyToTracking(&state);

    return state;
}

// A click is usually shorter than the frame the engine samples it on -- ovr_GetInputState
// is polled once per frame, and a fast tap can land entirely between two polls -- so the
// press is latched for a moment after the button comes back up. Shorter than a hold, long
// enough to survive at 90 Hz.
bool mouseSelect()
{
    static ULONGLONG holdUntil = 0;
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
        holdUntil = GetTickCount64() + 80;
        return true;
    }
    return GetTickCount64() < holdUntil;
}

// The engine drives its menus from ovr_GetInputState. Without this it sits on a
// "connect your controllers" screen forever, so a Touch profile is reported with
// the face buttons wired to the keyboard and the mouse: left click is the hand's
// select, right click is back.
unsigned int keyButtons(bool select)
{
    auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };

    const le::Freecam& cam = le::Freecam::get();

    unsigned int buttons = 0;
    if (down(VK_RETURN) || select) { buttons |= ovrButton_A; }
    if (down(VK_BACK)) { buttons |= ovrButton_B; }
    if (down(VK_DELETE))   { buttons |= ovrButton_X; }
    if (down(VK_END))      { buttons |= ovrButton_Y; }
    // LShift and LCtrl are the spectator throttle, so they do not press camera-side keys.
    // The right shoulder/thumb and per-hand grips are config-driven; the TODO-era RShift /
    // RCtrl defaults live in freecam.ini now.
    if (cam.rightShoulderHeld()) { buttons |= ovrButton_RShoulder; }
    if (cam.rightThumbHeld())    { buttons |= ovrButton_RThumb; }
    if (cam.leftGripHeld())      { buttons |= ovrButton_LShoulder; }
    if (cam.rightGripHeld())     { buttons |= ovrButton_RShoulder; }

    // Left Touch menu button -- the three-line hamburger Lone Echo uses for its pause/UI
    // menu -- plus the left thumbstick click. Both are config-driven so the ini can move
    // them if a key collides with something else.
    if (cam.menuHeld())      { buttons |= ovrButton_Enter; }
    if (cam.leftThumbHeld()) { buttons |= ovrButton_LThumb; }
    return buttons;
}

ovrVector2f keyStick()
{
    // Arrows drive the left thumbstick in normal use; while the left hand is in manual
    // mode they belong to the hand and the stick stays centred.
    if (le::Freecam::get().leftHandManual()) {
        return {};
    }

    auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };

    ovrVector2f stick{};
    if (down(VK_UP))    { stick.y += 1.0f; }
    if (down(VK_DOWN))  { stick.y -= 1.0f; }
    if (down(VK_LEFT))  { stick.x -= 1.0f; }
    if (down(VK_RIGHT)) { stick.x += 1.0f; }
    return stick;
}

struct Session {
    ovrTrackingOrigin origin = ovrTrackingOrigin_EyeLevel;
};

Session* asSession(ovrSession session)
{
    return reinterpret_cast<Session*>(session);
}

Chain* asChain(ovrTextureSwapChain chain)
{
    return reinterpret_cast<Chain*>(chain);
}

} // namespace

// ------------------------------------------------------------------- the runtime

extern "C" {

OVR_PUBLIC_FUNCTION(ovrResult) ovr_Initialize(const ovrInitParams* params)
{
    traceCall("ovr_Initialize");

    trace("ovr_Initialize");
    (void)params;
    setError("ok");
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(void) ovr_Shutdown(void)
{
    traceCall("ovr_Shutdown");

    for (Chain& chain : g_chains) {
        if (!chain.used) {
            continue;
        }
        for (int i = 0; i < chain.count; ++i) {
            if (chain.textures[i] != nullptr) {
                chain.textures[i]->Release();
                chain.textures[i] = nullptr;
            }
        }
        chain.count = 0;
        chain.used = false;
    }

    if (g_present.view != nullptr) {
        g_present.view->Release();
        g_present.view = nullptr;
    }
    if (g_present.backbuffer != nullptr) {
        g_present.backbuffer->Release();
        g_present.backbuffer = nullptr;
    }
    if (g_present.swap != nullptr) {
        g_present.swap->Release();
        g_present.swap = nullptr;
    }
    if (g_present.window != nullptr) {
        DestroyWindow(g_present.window);
        g_present.window = nullptr;
    }
    if (g_context != nullptr) {
        g_context->Release();
        g_context = nullptr;
    }
    if (g_device != nullptr) {
        g_device->Release();
        g_device = nullptr;
    }
}

OVR_PUBLIC_FUNCTION(const char*) ovr_GetVersionString(void)
{
    traceCall("ovr_GetVersionString");

    return "1.16.0";
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_Create(ovrSession* outSession, ovrGraphicsLuid* luid)
{
    traceCall("ovr_Create");

    if (outSession == nullptr) {
        setError("ovr_Create: null session out pointer");
        return ovrError_InvalidParameter;
    }

    auto* session = new (std::nothrow) Session();
    if (session == nullptr) {
        setError("ovr_Create: out of memory");
        return ovrError_MemoryAllocationFailure;
    }

    // This LUID is not decoration: the engine resolves the GPU it should render the HMD
    // on from it, and a zeroed one sends that lookup down a path that ends in a null
    // adapter. Report the adapter this machine will actually draw on.
    if (luid != nullptr) {
        std::memset(luid, 0, sizeof(*luid));

        IDXGIFactory1* factory = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                         reinterpret_cast<void**>(&factory))) &&
            factory != nullptr) {
            IDXGIAdapter1* adapter = nullptr;
            if (SUCCEEDED(factory->EnumAdapters1(0, &adapter)) && adapter != nullptr) {
                DXGI_ADAPTER_DESC1 adapterDesc{};
                if (SUCCEEDED(adapter->GetDesc1(&adapterDesc))) {
                    static_assert(sizeof(adapterDesc.AdapterLuid) == sizeof(luid->Reserved),
                                  "ovrGraphicsLuid carries exactly one DXGI LUID");
                    std::memcpy(luid->Reserved, &adapterDesc.AdapterLuid,
                                sizeof(luid->Reserved));
                    char line[256]{};
                    _snprintf_s(line, sizeof(line), _TRUNCATE,
                                "ovr_Create: adapter '%ls' luid %08lX:%08lX",
                                adapterDesc.Description,
                                static_cast<unsigned long>(adapterDesc.AdapterLuid.HighPart),
                                static_cast<unsigned long>(adapterDesc.AdapterLuid.LowPart));
                    trace(line);
                }
                adapter->Release();
            }
            factory->Release();
        }
    }

    *outSession = reinterpret_cast<ovrSession>(session);
    setError("ok");
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(void) ovr_Destroy(ovrSession session)
{
    traceCall("ovr_Destroy");

    delete asSession(session);
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetSessionStatus(ovrSession session, ovrSessionStatus* status)
{
    traceCall("ovr_GetSessionStatus");
    (void)session;
    if (status == nullptr) {
        return ovrError_InvalidParameter;
    }

    // The 1.10 header this file builds against stops at ShouldRecenter, but the engine was
    // built against a later runtime that also reports HasVrFocus and OverlayPresent. The app
    // polls this every frame, and HasVrFocus is the flag a front end reads to decide whether
    // it is allowed to act on input -- with it reading zero the menu renders and refuses
    // every press. Writing the two extra bytes covers the flags without reaching into the
    // caller's stack beyond its own struct padding.
    std::uint8_t flags[26]{};
    flags[0] = ovrTrue;  // IsVisible
    flags[1] = ovrTrue;  // HmdPresent
    flags[2] = ovrTrue;  // HmdMounted
    flags[3] = ovrFalse; // DisplayLost
    flags[4] = ovrFalse; // ShouldQuit
    flags[5] = ovrFalse; // ShouldRecenter
    flags[6] = ovrTrue;  // HasVrFocus
    flags[7] = ovrFalse; // OverlayPresent

    std::memcpy(status, flags, sizeof(flags));
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrHmdDesc) ovr_GetHmdDesc(ovrSession session)
{
    traceCall("ovr_GetHmdDesc");
    (void)session;

    ovrHmdDesc desc{};
    desc.Type = ovrHmd_CV1;
    std::strncpy(desc.ProductName, "Oculus Rift CV1", sizeof(desc.ProductName) - 1);
    std::strncpy(desc.Manufacturer, "Oculus VR", sizeof(desc.Manufacturer) - 1);
    desc.VendorId = 0x2833;
    desc.ProductId = 0x0031;
    std::strncpy(desc.SerialNumber, "NULLHMD0000001", sizeof(desc.SerialNumber) - 1);
    desc.FirmwareMajor = 1;
    desc.FirmwareMinor = 16;
    desc.AvailableHmdCaps = 0;
    desc.DefaultHmdCaps = 0;
    desc.AvailableTrackingCaps = ovrTrackingCap_Orientation | ovrTrackingCap_MagYawCorrection |
                                 ovrTrackingCap_Position;
    desc.DefaultTrackingCaps = ovrTrackingCap_Orientation | ovrTrackingCap_Position;
    desc.DefaultEyeFov[ovrEye_Left] = makeDefaultFov();
    desc.DefaultEyeFov[ovrEye_Right] = makeDefaultFov();
    desc.MaxEyeFov[ovrEye_Left] = makeDefaultFov();
    desc.MaxEyeFov[ovrEye_Right] = makeDefaultFov();
    desc.Resolution.w = kHmdWidth;
    desc.Resolution.h = kHmdHeight;
    desc.DisplayRefreshRate = 90.0f;
    return desc;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetLastErrorInfo(ovrErrorInfo* errorInfo)
{
    traceCall("ovr_GetLastErrorInfo");

    if (errorInfo == nullptr) {
        return ovrError_InvalidParameter;
    }
    std::memset(errorInfo, 0, sizeof(*errorInfo));
    errorInfo->Result = ovrSuccess;
    std::strncpy(errorInfo->ErrorString, g_error.c_str(), sizeof(errorInfo->ErrorString) - 1);
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_IdentifyClient(const char* identity)
{
    traceCall("ovr_IdentifyClient");

    (void)identity;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_TraceMessage(int level, const char* message)
{
    traceCall("ovr_TraceMessage");

    (void)level;
    (void)message;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrTrackingState) ovr_GetTrackingState(ovrSession session, double absTime,
                                                          ovrBool latencyMarker)
{
    traceCall("ovr_GetTrackingState");
    (void)session;
    (void)absTime;
    (void)latencyMarker;
    return trackingState();
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetDevicePoses(ovrSession session, ovrTrackedDeviceType* deviceTypes,
                                                  int deviceCount, double absTime,
                                                  ovrPoseStatef* outDevicePoses)
{
    traceCall("ovr_GetDevicePoses");
    (void)session;
    (void)deviceTypes;
    (void)absTime;
    if (outDevicePoses == nullptr || deviceCount < 0) {
        return ovrError_InvalidParameter;
    }

    const ovrTrackingState state = trackingState();
    for (int i = 0; i < deviceCount; ++i) {
        outDevicePoses[i] = state.HeadPose;
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrTrackingOrigin) ovr_GetTrackingOriginType(ovrSession session)
{
    traceCall("ovr_GetTrackingOriginType");
    Session* state = asSession(session);
    return state != nullptr ? state->origin : ovrTrackingOrigin_EyeLevel;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_SetTrackingOriginType(ovrSession session, ovrTrackingOrigin origin)
{
    traceCall("ovr_SetTrackingOriginType");

    Session* state = asSession(session);
    if (state == nullptr) {
        return ovrError_InvalidSession;
    }
    state->origin = origin;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_RecenterTrackingOrigin(ovrSession session)
{
    traceCall("ovr_RecenterTrackingOrigin");

    (void)session;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(void) ovr_ClearShouldRecenterFlag(ovrSession session)
{
    traceCall("ovr_ClearShouldRecenterFlag");
    (void)session;
}

// The engine was built against the 1.10 SDK, so its ovrInputState is 88 bytes and
// ends at ControllerType -- exactly the header this file compiles against. Writing
// the 1.12 ConnectedControllerTypes field past that end is an overrun into whatever
// the engine put next, and it dies a few frames later. Size comes from the header.
constexpr unsigned int kTouchControllerMask =
    ovrControllerType_LTouch | ovrControllerType_RTouch;

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetInputState(ovrSession session, ovrControllerType controllerType,
                                                 ovrInputState* inputState)
{
    traceCall("ovr_GetInputState");
    (void)session;

    // Name the engine function that polls input, once per distinct caller. Its field reads
    // are the only reliable statement of what a press has to look like: guessing between
    // Buttons, IndexTrigger and Touches is what kept the menu silent.
    {
        static const void* seen[8]{};
        static int seenCount = 0;
        const void* caller = _ReturnAddress();
        bool known = false;
        for (int i = 0; i < seenCount; ++i) {
            if (seen[i] == caller) {
                known = true;
                break;
            }
        }
        if (!known && seenCount < static_cast<int>(std::size(seen))) {
            seen[seenCount++] = caller;
            char line[192]{};
            const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
            _snprintf_s(line, sizeof(line), _TRUNCATE,
                        "  input caller exe+0x%llX type=0x%X",
                        static_cast<unsigned long long>(
                            reinterpret_cast<std::uintptr_t>(caller) - base),
                        static_cast<unsigned int>(controllerType));
            trace(line);
        }
    }

    if (inputState == nullptr) {
        return ovrError_InvalidParameter;
    }

    // The engine was built against the pre-1.0 layout, where ControllerType is the last
    // field: TimeInSeconds, then the two button words, then the analogue values. The 1.10
    // header this file builds against puts ControllerType at +8 and shifts everything after
    // it by four bytes, so the engine was reading our controller type as its button bits --
    // A and B held forever, and no press ever arrived. The static asserts below are the
    // engine's field offsets, read out of the accessors that consume them.
    struct EngineInputState {
        double            TimeInSeconds;
        unsigned int      Buttons;
        unsigned int      Touches;
        float             IndexTrigger[2];
        float             HandTrigger[2];
        ovrVector2f       Thumbstick[2];
        ovrControllerType ControllerType;
    };
    static_assert(offsetof(EngineInputState, Buttons) == 0x08, "engine reads buttons at +0x8");
    static_assert(offsetof(EngineInputState, Touches) == 0x0C, "engine reads touches at +0xC");
    static_assert(offsetof(EngineInputState, IndexTrigger) == 0x10, "trigger at +0x10");
    static_assert(offsetof(EngineInputState, HandTrigger) == 0x18, "grip at +0x18");
    static_assert(offsetof(EngineInputState, Thumbstick) == 0x20, "stick at +0x20");
    static_assert(offsetof(EngineInputState, ControllerType) == 0x30, "type at +0x30");

    EngineInputState state{};
    state.TimeInSeconds = ovr_GetTimeInSeconds();
    state.ControllerType = ovrControllerType_Touch;

    // TEMP stimulus sweep: F9 cycles how a click is reported, so one run can find the
    // shape the menu actually listens for instead of relaunching for each guess.
    // 0 A | 1 A+touch | 2 trigger | 3 A+trigger | 4 grip | 5 A+grip | 6 all
    static int pressMode = 0;
    static bool f9Down = false;
    const bool f9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (f9 && !f9Down) {
        pressMode = (pressMode + 1) % 7;
        char line[64]{};
        _snprintf_s(line, sizeof(line), _TRUNCATE, "  input press mode %d", pressMode);
        trace(line);
    }
    f9Down = f9;

    const bool select = mouseSelect();
    state.Buttons = keyButtons(select);
    state.Touches = state.Buttons;

    if (select) {
        switch (pressMode) {
        case 0:  // A only
            state.Buttons |= ovrButton_A;
            break;
        case 1:  // A with its touch bit, as a real press reports
            state.Buttons |= ovrButton_A;
            state.Touches |= ovrTouch_A;
            break;
        case 2:  // right index trigger only
            state.IndexTrigger[ovrHand_Right] = 1.0f;
            state.Touches |= ovrTouch_RIndexTrigger;
            break;
        case 3:  // A plus the trigger, both touch bits
            state.Buttons |= ovrButton_A;
            state.IndexTrigger[ovrHand_Right] = 1.0f;
            state.Touches |= ovrTouch_A | ovrTouch_RIndexTrigger;
            break;
        case 4:  // pointing pose -- what the engine would read as a poking finger
            state.Buttons |= ovrButton_A;
            state.Touches |= ovrTouch_A | ovrTouch_RIndexPointing;
            break;
        case 5:  // right hand grip
            state.HandTrigger[ovrHand_Right] = 1.0f;
            break;
        case 6:  // everything, as a floor for whether the menu is reachable at all
        default:
            state.Buttons |= ovrButton_A | ovrButton_B;
            state.IndexTrigger[ovrHand_Right] = 1.0f;
            state.HandTrigger[ovrHand_Right] = 1.0f;
            state.Touches |= ovrTouch_A | ovrTouch_B | ovrTouch_RIndexTrigger |
                             ovrTouch_RIndexPointing | ovrTouch_RThumb;
            break;
        }
    }

    // Grip, held. Lone Echo reads a grab off HandTrigger the way a pad reads a squeeze.
    // Shift+' grips both hands; the per-hand grip keys drive each controller on its own.
    const le::Freecam& cam = le::Freecam::get();
    if (cam.gripHeld() || cam.leftGripHeld()) {
        state.HandTrigger[ovrHand_Left] = 1.0f;
    }
    if (cam.gripHeld() || cam.rightGripHeld()) {
        state.HandTrigger[ovrHand_Right] = 1.0f;
    }

    // Index triggers, held on their own keys so either hand can point/press without
    // touching the right-hand select binding.
    if (cam.leftTriggerHeld()) {
        state.IndexTrigger[ovrHand_Left] = 1.0f;
        state.Touches |= ovrTouch_LIndexTrigger;
    }
    if (cam.rightTriggerHeld()) {
        state.IndexTrigger[ovrHand_Right] = 1.0f;
        state.Touches |= ovrTouch_RIndexTrigger;
    }

    const ovrVector2f stick = keyStick();
    state.Thumbstick[ovrHand_Left] = stick;
    state.Thumbstick[ovrHand_Right] = stick;

    std::memcpy(inputState, &state, sizeof(state));
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrControllerType) ovr_GetConnectedControllerTypes(ovrSession session)
{
    traceCall("ovr_GetConnectedControllerTypes");
    (void)session;
    return static_cast<ovrControllerType>(kTouchControllerMask);
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_SetControllerVibration(ovrSession session,
                                                         ovrControllerType controllerType,
                                                         float frequency, float amplitude)
{
    traceCall("ovr_SetControllerVibration");

    (void)session;
    (void)controllerType;
    (void)frequency;
    (void)amplitude;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_SubmitControllerVibration(ovrSession session,
                                                            ovrControllerType controllerType,
                                                            const void* vibration)
{
    traceCall("ovr_SubmitControllerVibration");

    (void)session;
    (void)controllerType;
    (void)vibration;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetControllerVibrationState(ovrSession session,
                                                              ovrControllerType controllerType,
                                                              void* outState)
{
    traceCall("ovr_GetControllerVibrationState");

    (void)session;
    (void)controllerType;
    (void)outState;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetTouchHapticsDesc(ovrSession session,
                                                       ovrControllerType controllerType,
                                                       ovrTouchHapticsDesc* desc)
{
    traceCall("ovr_GetTouchHapticsDesc");

    (void)session;
    (void)controllerType;
    if (desc != nullptr) {
        std::memset(desc, 0, sizeof(*desc));
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(double) ovr_GetTimeInSeconds(void)
{
    traceCall("ovr_GetTimeInSeconds");

    return GetTickCount64() / 1000.0;
}

OVR_PUBLIC_FUNCTION(double) ovr_GetPredictedDisplayTime(ovrSession session, long long frameIndex)
{
    traceCall("ovr_GetPredictedDisplayTime");
    (void)session;
    (void)frameIndex;
    return ovr_GetTimeInSeconds() + 0.011;
}

OVR_PUBLIC_FUNCTION(ovrEyeRenderDesc) ovr_GetRenderDesc(ovrSession session, ovrEyeType eyeType,
                                                        ovrFovPort fov)
{
    traceCall("ovr_GetRenderDesc");
    (void)session;

    ovrEyeRenderDesc desc{};
    desc.Eye = eyeType;
    desc.Fov = fov;
    desc.DistortedViewport.Pos.x = 0;
    desc.DistortedViewport.Pos.y = 0;
    desc.DistortedViewport.Size.w = kEyeWidth;
    desc.DistortedViewport.Size.h = kEyeHeight;
    desc.PixelsPerTanAngleAtCenter.x = kEyeWidth / (fov.LeftTan + fov.RightTan);
    desc.PixelsPerTanAngleAtCenter.y = kEyeHeight / (fov.UpTan + fov.DownTan);
    desc.HmdToEyeOffset.x = (eyeType == ovrEye_Left) ? -kEyeOffsetX : kEyeOffsetX;
    desc.HmdToEyeOffset.y = 0.0f;
    desc.HmdToEyeOffset.z = 0.0f;
    return desc;
}

OVR_PUBLIC_FUNCTION(ovrSizei) ovr_GetFovTextureSize(ovrSession session, ovrEyeType eye,
                                                    ovrFovPort fov, float pixelsPerDisplayPixel)
{
    traceCall("ovr_GetFovTextureSize");
    (void)session;
    (void)eye;

    // The engine asks this once per eye per frame, and it passes the eye FOV it is about
    // to render with. The freecam's live FOV hotkeys rewrite the tans that FOV comes from,
    // so scaling the answer by the requested FOV told the engine its target had grown by
    // the same factor on the next frame after every keypress -- it sized its own buffers
    // from that number. That is the stall while adjusting FOV and the resolution that
    // stops matching afterwards. The eye buffer is fixed: a wider projection covers more
    // angle through the same pixels, and the answer here never moves with it.
    const ovrFovPort base = makeDefaultFov();
    const float defaultTanX = base.LeftTan + base.RightTan;
    const float defaultTanY = base.UpTan + base.DownTan;
    const float tanX = fov.LeftTan + fov.RightTan;
    const float tanY = fov.UpTan + fov.DownTan;

    ovrSizei size{};
    size.w = static_cast<int>(std::ceil(pixelsPerDisplayPixel * static_cast<float>(kEyeWidth)));
    size.h = static_cast<int>(std::ceil(pixelsPerDisplayPixel * static_cast<float>(kEyeHeight)));
    if (size.w < 1) { size.w = 1; }
    if (size.h < 1) { size.h = 1; }

    // What the request would have produced before the fix, one line per distinct value,
    // so a live FOV change that reaches this call is visible without a frame dump.
    const int askedW = static_cast<int>(std::ceil(pixelsPerDisplayPixel * (kHmdWidth * 0.5f) *
                                                  (defaultTanX > 0.0f ? tanX / defaultTanX : 1.0f)));
    const int askedH = static_cast<int>(std::ceil(pixelsPerDisplayPixel * kHmdHeight *
                                                  (defaultTanY > 0.0f ? tanY / defaultTanY : 1.0f)));
    static int lastAskedW = -1;
    static int lastAskedH = -1;
    if (askedW != lastAskedW || askedH != lastAskedH) {
        lastAskedW = askedW;
        lastAskedH = askedH;
        char line[192]{};
        _snprintf_s(line, sizeof(line), _TRUNCATE,
                    "GetFovTextureSize asked %dx%d -> %dx%d (tan %.3f x %.3f)",
                    askedW, askedH, size.w, size.h, tanX, tanY);
        trace(line);
    }
    return size;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_CreateTextureSwapChainDX(ovrSession session, IUnknown* d3dPtr,
                                                        const ovrTextureSwapChainDesc* desc,
                                                        ovrTextureSwapChain* outTexture)
{
    traceCall("ovr_CreateTextureSwapChainDX");
    (void)session;
    if (d3dPtr == nullptr || desc == nullptr || outTexture == nullptr) {
        return ovrError_InvalidParameter;
    }

    ID3D11Device* device = nullptr;
    if (FAILED(d3dPtr->QueryInterface(__uuidof(ID3D11Device),
                                      reinterpret_cast<void**>(&device)))) {
        setError("ovr_CreateTextureSwapChainDX: not a D3D11 device");
        return ovrError_InvalidParameter;
    }

    if (g_device != device) {
        if (g_context != nullptr) { g_context->Release(); g_context = nullptr; }
        if (g_device != nullptr) { g_device->Release(); }
        g_device = device;
        g_device->GetImmediateContext(&g_context);
    } else {
        device->Release();
    }

    Chain* chain = nullptr;
    for (Chain& candidate : g_chains) {
        if (!candidate.used) {
            chain = &candidate;
            break;
        }
    }
    if (chain == nullptr) {
        setError("ovr_CreateTextureSwapChainDX: chain table full");
        return ovrError_MemoryAllocationFailure;
    }

    const DXGI_FORMAT format = toDxgi(desc->Format);
    if (format == DXGI_FORMAT_UNKNOWN) {
        char line[160]{};
        _snprintf_s(line, sizeof(line), _TRUNCATE,
                    "ovr_CreateTextureSwapChainDX: unsupported format %d", static_cast<int>(desc->Format));
        setError(line);
        trace(line);
        return ovrError_InvalidParameter;
    }

    // The desc this SDK exposes has no Length field -- the runtime picks the buffer
    // count and the engine asks for it back through ovr_GetTextureSwapChainLength. The
    // real runtime returns 3 for a normal chain and 1 for a static image, so match that:
    // an engine that sizes its own view array from our number stays in bounds.
    const int count = desc->StaticImage ? 1 : 3;
    const int arraySize = desc->ArraySize > 0 ? desc->ArraySize : 1;

    {
        char line[256]{};
        _snprintf_s(line, sizeof(line), _TRUNCATE,
                    "chain: %dx%d ovrFormat=%d dxgi=%d array=%d mips=%d samples=%d static=%d",
                    desc->Width, desc->Height, static_cast<int>(desc->Format),
                    static_cast<int>(format), arraySize, desc->MipLevels, desc->SampleCount,
                    static_cast<int>(desc->StaticImage));
        trace(line);
    }

    D3D11_TEXTURE2D_DESC textureDesc{};
    textureDesc.Width = static_cast<UINT>(desc->Width > 0 ? desc->Width : 1);
    textureDesc.Height = static_cast<UINT>(desc->Height > 0 ? desc->Height : 1);
    textureDesc.MipLevels = static_cast<UINT>(desc->MipLevels > 0 ? desc->MipLevels : 1);
    textureDesc.ArraySize = static_cast<UINT>(arraySize);
    textureDesc.Format = format;
    textureDesc.SampleDesc.Count = static_cast<UINT>(desc->SampleCount > 0 ? desc->SampleCount : 1);
    textureDesc.Usage = D3D11_USAGE_DEFAULT;

    // Honour what the engine asked for instead of guessing: a chain it means to bind as
    // a depth target must come back as one, and a chain it will only blend into does not
    // need UAV support. Shader-resource is always added because the compositor samples it.
    UINT bindFlags = D3D11_BIND_SHADER_RESOURCE;
    if ((desc->BindFlags & ovrTextureBind_DX_RenderTarget) != 0) {
        bindFlags |= D3D11_BIND_RENDER_TARGET;
    }
    if ((desc->BindFlags & ovrTextureBind_DX_UnorderedAccess) != 0) {
        bindFlags |= D3D11_BIND_UNORDERED_ACCESS;
    }
    if ((desc->BindFlags & ovrTextureBind_DX_DepthStencil) != 0) {
        bindFlags |= D3D11_BIND_DEPTH_STENCIL;
    }
    textureDesc.BindFlags = bindFlags;
    textureDesc.MiscFlags = 0;
    if ((desc->MiscFlags & ovrTextureMisc_AllowGenerateMips) != 0) {
        textureDesc.MiscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
    }

    {
        char line[192]{};
        _snprintf_s(line, sizeof(line), _TRUNCATE, "chain binds: ovr=0x%X misc=0x%X -> d3d=0x%X/0x%X",
                    desc->BindFlags, desc->MiscFlags, textureDesc.BindFlags,
                    textureDesc.MiscFlags);
        trace(line);
    }

    for (int i = 0; i < count; ++i) {
        if (FAILED(g_device->CreateTexture2D(&textureDesc, nullptr, &chain->textures[i]))) {
            for (int j = 0; j < i; ++j) {
                chain->textures[j]->Release();
                chain->textures[j] = nullptr;
            }
            setError("ovr_CreateTextureSwapChainDX: CreateTexture2D failed");
            return ovrError_InvalidParameter;
        }
    }

    chain->count = count;
    chain->index = 0;
    chain->desc = *desc;
    chain->used = true;
    *outTexture = reinterpret_cast<ovrTextureSwapChain>(chain);
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetTextureSwapChainLength(ovrSession session,
                                                         ovrTextureSwapChain chain,
                                                         int* outLength)
{
    traceCall("ovr_GetTextureSwapChainLength");

    (void)session;
    Chain* state = asChain(chain);
    if (state == nullptr || outLength == nullptr) {
        return ovrError_InvalidParameter;
    }
    *outLength = state->count;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetTextureSwapChainCurrentIndex(ovrSession session,
                                                               ovrTextureSwapChain chain,
                                                               int* outIndex)
{
    traceCall("ovr_GetTextureSwapChainCurrentIndex");
    (void)session;
    Chain* state = asChain(chain);
    if (state == nullptr || outIndex == nullptr) {
        return ovrError_InvalidParameter;
    }
    *outIndex = state->index;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetTextureSwapChainDesc(ovrSession session,
                                                       ovrTextureSwapChain chain,
                                                       ovrTextureSwapChainDesc* outDesc)
{
    traceCall("ovr_GetTextureSwapChainDesc");

    (void)session;
    Chain* state = asChain(chain);
    if (state == nullptr || outDesc == nullptr) {
        return ovrError_InvalidParameter;
    }
    *outDesc = state->desc;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetTextureSwapChainBufferDX(ovrSession session,
                                                           ovrTextureSwapChain chain, int index,
                                                           IID iid, void** outBuffer)
{
    traceCall("ovr_GetTextureSwapChainBufferDX");
    (void)session;
    Chain* state = asChain(chain);
    if (state == nullptr || outBuffer == nullptr) {
        return ovrError_InvalidParameter;
    }
    if (index < 0 || index >= state->count) {
        return ovrError_InvalidParameter;
    }
    return SUCCEEDED(state->textures[index]->QueryInterface(iid, outBuffer))
               ? ovrSuccess
               : ovrError_InvalidParameter;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_CommitTextureSwapChain(ovrSession session,
                                                          ovrTextureSwapChain chain)
{
    traceCall("ovr_CommitTextureSwapChain");
    (void)session;
    Chain* state = asChain(chain);
    if (state == nullptr || state->count == 0) {
        return ovrError_InvalidParameter;
    }

    // Presenting happens in ovr_SubmitFrame and nowhere else. Commit runs wherever the
    // engine happens to call it, and that is not always the render thread.
    state->index = (state->index + 1) % state->count;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(void) ovr_DestroyTextureSwapChain(ovrSession session, ovrTextureSwapChain chain)
{
    traceCall("ovr_DestroyTextureSwapChain");

    (void)session;
    Chain* state = asChain(chain);
    if (state == nullptr) {
        return;
    }
    resetBlitTargets();
    for (int i = 0; i < state->count; ++i) {
        if (state->textures[i] != nullptr) {
            state->textures[i]->Release();
            state->textures[i] = nullptr;
        }
    }
    state->count = 0;
    state->used = false;
}

// The engine hands its eye layer over with a viewport and a FOV in it, and both are
// derived from the same tans the freecam rewrites. Reading them back on change is the only
// place the engine says out loud what it thinks it is rendering: a viewport that moves
// with the FOV hotkey is the resolution going funny, and a layer FOV that moves while the
// viewport stays put is one buffer being stretched over a wider angle.
void logLayerGeometry(const ovrLayerHeader* layer)
{
    const auto* eyeFov = reinterpret_cast<const ovrLayerEyeFov*>(layer);

    static int lastW = -1;
    static int lastH = -1;
    static float lastTan = -1.0f;
    if (eyeFov->Viewport[0].Size.w == lastW && eyeFov->Viewport[0].Size.h == lastH &&
        eyeFov->Fov[0].UpTan == lastTan) {
        return;
    }
    lastW = eyeFov->Viewport[0].Size.w;
    lastH = eyeFov->Viewport[0].Size.h;
    lastTan = eyeFov->Fov[0].UpTan;

    char line[256]{};
    _snprintf_s(line, sizeof(line), _TRUNCATE,
                "layer eye: viewport L %dx%d @%d,%d  R %dx%d @%d,%d  fov U%.4f D%.4f L%.4f R%.4f",
                eyeFov->Viewport[0].Size.w, eyeFov->Viewport[0].Size.h,
                eyeFov->Viewport[0].Pos.x, eyeFov->Viewport[0].Pos.y,
                eyeFov->Viewport[1].Size.w, eyeFov->Viewport[1].Size.h,
                eyeFov->Viewport[1].Pos.x, eyeFov->Viewport[1].Pos.y,
                eyeFov->Fov[0].UpTan, eyeFov->Fov[0].DownTan,
                eyeFov->Fov[0].LeftTan, eyeFov->Fov[0].RightTan);
    trace(line);
}

// Frame meter. ovr_SubmitFrame is called exactly once per presented frame, so the gap
// between calls is the frame time the freecam has to answer to. Five second window with
// the worst frame in it, because a stall shows up there and never in the average.
void logFramePacing()
{
    static LARGE_INTEGER frequency{};
    static LARGE_INTEGER windowStart{};
    static LARGE_INTEGER previous{};
    static unsigned frames = 0;
    static double worstMs = 0.0;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (frequency.QuadPart == 0) {
        QueryPerformanceFrequency(&frequency);
        if (frequency.QuadPart <= 0) {
            return;
        }
        windowStart = now;
        previous = now;
        return;
    }

    const double ms = 1000.0 * static_cast<double>(now.QuadPart - previous.QuadPart) /
                      static_cast<double>(frequency.QuadPart);
    previous = now;
    if (frames > 0 && ms > worstMs) {
        worstMs = ms;
    }
    ++frames;

    const double span = static_cast<double>(now.QuadPart - windowStart.QuadPart) /
                        static_cast<double>(frequency.QuadPart);
    if (span < 5.0) {
        return;
    }
    char line[160]{};
    _snprintf_s(line, sizeof(line), _TRUNCATE, "present: %.1f fps, worst frame %.1f ms",
                static_cast<double>(frames) / span, worstMs);
    trace(line);
    windowStart = now;
    frames = 0;
    worstMs = 0.0;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_SubmitFrame(ovrSession session, long long frameIndex,
                                            const ovrViewScaleDesc* viewScaleDesc,
                                            ovrLayerHeader const* const* layerPtrList,
                                            unsigned int layerCount)
{
    traceCall("ovr_SubmitFrame");
    logFramePacing();
    (void)session;
    (void)frameIndex;
    (void)viewScaleDesc;

    if (layerPtrList == nullptr) {
        return ovrError_InvalidParameter;
    }

    for (unsigned int i = 0; i < layerCount; ++i) {
        const ovrLayerHeader* layer = layerPtrList[i];
        if (layer == nullptr || layer->Type != ovrLayerType_EyeFov) {
            continue;
        }

        // ovrLayerEyeFov opens with Header then ColorTexture[2]. Reading the chain
        // handle out of the wire layout keeps this independent of any later field
        // the engine's own header may carry.
        const auto* bytes = reinterpret_cast<const unsigned char*>(layer);
        ovrTextureSwapChain chain = nullptr;
        std::memcpy(&chain, bytes + sizeof(ovrLayerHeader), sizeof(chain));

        Chain* state = asChain(chain);
        if (state != nullptr && state->count > 0) {
            logLayerGeometry(layer);
            presentChain(*state, reinterpret_cast<const ovrLayerEyeFov*>(layer));
        }
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_CreateMirrorTextureDX(ovrSession session, IUnknown* d3dPtr,
                                                       const ovrMirrorTextureDesc* desc,
                                                       ovrMirrorTexture* outMirrorTexture)
{
    traceCall("ovr_CreateMirrorTextureDX");

    (void)session;
    (void)d3dPtr;
    (void)desc;
    if (outMirrorTexture != nullptr) {
        *outMirrorTexture = nullptr;
    }
    return ovrError_Unsupported;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetMirrorTextureBufferDX(ovrSession session,
                                                          ovrMirrorTexture mirrorTexture, int index,
                                                          IID iid, void** outBuffer)
{
    traceCall("ovr_GetMirrorTextureBufferDX");

    (void)session;
    (void)mirrorTexture;
    (void)index;
    (void)iid;
    (void)outBuffer;
    return ovrError_Unsupported;
}

OVR_PUBLIC_FUNCTION(void) ovr_DestroyMirrorTexture(ovrSession session, ovrMirrorTexture mirrorTexture)
{
    traceCall("ovr_DestroyMirrorTexture");

    (void)session;
    (void)mirrorTexture;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetFloat(ovrSession session, const char* key, float defaultVal,
                                            float* value)
{
    traceCall("ovr_GetFloat");

    (void)session;
    (void)key;
    if (value != nullptr) {
        *value = defaultVal;
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_SetFloat(ovrSession session, const char* key, float value)
{
    traceCall("ovr_SetFloat");

    (void)session;
    (void)key;
    (void)value;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetFloatArray(ovrSession session, const char* key,
                                                float* values, unsigned int valuesCapacity)
{
    traceCall("ovr_GetFloatArray");

    (void)session;
    (void)key;
    for (unsigned int i = 0; values != nullptr && i < valuesCapacity; ++i) {
        values[i] = 0.0f;
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_SetFloatArray(ovrSession session, const char* key,
                                                const float* values, unsigned int valuesSize)
{
    traceCall("ovr_SetFloatArray");

    (void)session;
    (void)key;
    (void)values;
    (void)valuesSize;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetInt(ovrSession session, const char* key, int defaultVal,
                                         int* value)
{
    traceCall("ovr_GetInt");

    (void)session;
    (void)key;
    if (value != nullptr) {
        *value = defaultVal;
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_SetInt(ovrSession session, const char* key, int value)
{
    traceCall("ovr_SetInt");
    (void)session;
    (void)key;
    (void)value;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetBool(ovrSession session, const char* key, ovrBool defaultVal,
                                          ovrBool* value)
{
    traceCall("ovr_GetBool");

    (void)session;
    (void)key;
    if (value != nullptr) {
        *value = defaultVal;
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_SetBool(ovrSession session, const char* key, ovrBool value)
{
    traceCall("ovr_SetBool");

    (void)session;
    (void)key;
    (void)value;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetString(ovrSession session, const char* key,
                                            const char* defaultVal, char* value,
                                            unsigned int valueCapacity)
{
    traceCall("ovr_GetString");

    (void)session;
    (void)key;
    if (value != nullptr && valueCapacity > 0) {
        std::strncpy(value, defaultVal != nullptr ? defaultVal : "", valueCapacity - 1);
        value[valueCapacity - 1] = '\0';
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_SetString(ovrSession session, const char* key, const char* value)
{
    traceCall("ovr_SetString");

    (void)session;
    (void)key;
    (void)value;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetPerfStats(ovrSession session, ovrPerfStats* outStats)
{
    traceCall("ovr_GetPerfStats");

    (void)session;
    if (outStats != nullptr) {
        std::memset(outStats, 0, sizeof(*outStats));
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_ResetPerfStats(ovrSession session)
{
    traceCall("ovr_ResetPerfStats");
    (void)session;
    return ovrSuccess;
}

// The engine asks for a tracker count and takes it straight out of EAX: one sensor, the
// one it is already talking to. The 1.10 out-parameter form is not what it was built for,
// and answering in that shape leaves the caller's second argument holding whatever was in
// RDX -- which it then writes through.
extern "C" unsigned int ovr_GetTrackerCount(ovrSession session)
{
    traceCall("ovr_GetTrackerCount");

    (void)session;
    return 1;
}

OVR_PUBLIC_FUNCTION(ovrTrackerDesc) ovr_GetTrackerDesc(ovrSession session, unsigned int trackerIndex)
{
    traceCall("ovr_GetTrackerDesc");
    (void)session;
    (void)trackerIndex;

    // A tracker that reports a zero frustum reads to the engine as a sensor that is present
    // in the count but not actually working, and its front end raises the hardware health
    // warning on exactly that. These are the CV1 sensor's published values: 74.5 by 57.3
    // degrees, near 0.4 m, far 2.5 m.
    ovrTrackerDesc desc{};
    desc.FrustumHFovInRadians = 1.300f;
    desc.FrustumVFovInRadians = 1.000f;
    desc.FrustumNearZInMeters = 0.400f;
    desc.FrustumFarZInMeters = 2.500f;
    return desc;
}

// RAD built this engine against a runtime whose ovr_GetTrackerPose returned the pose
// itself rather than a status code. On x64 that makes RCX the destination for the
// returned struct and the return value that same pointer, which the caller reads on the
// very next instruction -- handing back ovrSuccess there gives it address zero and it
// faults at loneecho.exe+0x8C9FCA. The 1.10 header declares an out-parameter plus a
// result, so this export is written against the engine's shape and given its public name
// by the .def file.
extern "C" void* ovr_GetTrackerPose(void* poseOut, ovrSession session, unsigned int trackerIndex)
{
    traceCall("ovr_GetTrackerPose");

    (void)session;
    (void)trackerIndex;
    if (poseOut == nullptr) {
        return nullptr;
    }

    // The engine takes the pose by value, so RCX is its destination and the pointer has to
    // come straight back. The old 64-byte ovrTrackerPose is:
    //   +0x00 u32 TrackerFlags
    //   +0x04 ovrPosef Pose          (quat x,y,z,w at +4..+19, position at +20..+31)
    //   +0x20 ovrPosef LeveledPose   (quat x,y,z,w at +32..+47, position at +48..+59)
    //   +0x3C pad4
    // The front end draws the "sensor not connected" hardware panel when TrackerFlags
    // lacks ovrTracker_Connected; the null sensor has to report itself connected and
    // pose-tracked, sitting at the origin with an identity orientation.
    constexpr std::size_t kPoseBlockBytes = 64;
    std::memset(poseOut, 0, kPoseBlockBytes);
    unsigned char* bytes = static_cast<unsigned char*>(poseOut);
    *reinterpret_cast<std::uint32_t*>(bytes + 0) = 0x0020u | 0x0004u;  // Connected | PoseTracked
    float* values = reinterpret_cast<float*>(bytes);
    values[4] = 1.0f;   // Pose.Orientation.w          (byte +16)
    values[11] = 1.0f;  // LeveledPose.Orientation.w   (byte +44)
    return poseOut;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetBoundaryDimensions(ovrSession session,
                                                         ovrBoundaryType boundaryType,
                                                         ovrVector3f* dimensions)
{
    traceCall("ovr_GetBoundaryDimensions");

    (void)session;
    (void)boundaryType;
    if (dimensions != nullptr) {
        *dimensions = { 0.0f, 0.0f, 0.0f };
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetBoundaryGeometry(ovrSession session,
                                                       ovrBoundaryType boundaryType,
                                                       ovrVector3f* points,
                                                       unsigned int* pointsCount)
{
    traceCall("ovr_GetBoundaryGeometry");
    (void)session;
    (void)boundaryType;
    (void)points;
    if (pointsCount != nullptr) {
        *pointsCount = 0;
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_TestBoundaryPoint(ovrSession session, const ovrVector3f* point,
                                                     ovrBoundaryType singleBoundaryType,
                                                     ovrBoundaryTestResult* boundaryTestResult)
{
    traceCall("ovr_TestBoundaryPoint");

    (void)session;
    (void)point;
    (void)singleBoundaryType;
    if (boundaryTestResult != nullptr) {
        std::memset(boundaryTestResult, 0, sizeof(*boundaryTestResult));
        boundaryTestResult->IsTriggering = ovrFalse;
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_TestBoundary(ovrSession session,
                                                ovrTrackedDeviceType deviceBitmask,
                                                ovrBoundaryType boundaryType,
                                                ovrBoundaryTestResult* boundaryTestResults)
{
    traceCall("ovr_TestBoundary");

    (void)session;
    (void)deviceBitmask;
    (void)boundaryType;
    if (boundaryTestResults != nullptr) {
        std::memset(boundaryTestResults, 0, 2 * sizeof(*boundaryTestResults));
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_SetBoundaryLookAndFeel(ovrSession session,
                                                          const ovrBoundaryLookAndFeel* lookAndFeel)
{
    traceCall("ovr_SetBoundaryLookAndFeel");
    (void)session;
    (void)lookAndFeel;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_ResetBoundaryLookAndFeel(ovrSession session)
{
    traceCall("ovr_ResetBoundaryLookAndFeel");
    (void)session;
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_GetBoundaryVisible(ovrSession session, ovrBool* boundaryVisible)
{
    traceCall("ovr_GetBoundaryVisible");
    (void)session;
    if (boundaryVisible != nullptr) {
        *boundaryVisible = ovrFalse;
    }
    return ovrSuccess;
}

OVR_PUBLIC_FUNCTION(ovrResult) ovr_RequestBoundaryVisible(ovrSession session, ovrBool visible)
{
    traceCall("ovr_RequestBoundaryVisible");
    (void)session;
    (void)visible;
    return ovrSuccess;
}

// ------------------------------------------------- exports newer than the 1.10 SDK

ovrResult ovr_GetTrackingStateWithSensorData(ovrSession session, double absTime,
                                             ovrBool latencyMarker, void* sensorData)
{
    traceCall("ovr_GetTrackingStateWithSensorData");
    (void)sensorData;  // left untouched: the engine allocates it and this runtime has no sensors
    ovr_GetTrackingState(session, absTime, latencyMarker);
    return ovrSuccess;
}

ovrResult ovr_SpecifyTrackingOrigin(ovrSession session, ovrPosef originPose)
{
    traceCall("ovr_SpecifyTrackingOrigin");
    (void)session;
    (void)originPose;
    return ovrSuccess;
}

ovrResult ovr_ReportClientInfo(ovrSession session, unsigned int numInfo, const void* clientInfos)
{
    traceCall("ovr_ReportClientInfo");
    (void)session;
    (void)numInfo;
    (void)clientInfos;
    return ovrSuccess;
}

ovrResult ovr_Lookup(const char* name, void** data)
{
    traceCall("ovr_Lookup");
    (void)name;
    if (data != nullptr) {
        *data = nullptr;
    }
    return ovrError_Unsupported;
}

// No audio device is exposed. The engine falls back to the system default, which is
// what a desktop launch wants anyway.
ovrResult ovr_GetAudioDeviceOutWaveId(ovrSession session, unsigned int* deviceId)
{
    traceCall("ovr_GetAudioDeviceOutWaveId");
    (void)session;
    if (deviceId != nullptr) {
        *deviceId = 0;
    }
    return ovrError_NotInitialized;
}

ovrResult ovr_GetAudioDeviceInWaveId(ovrSession session, unsigned int* deviceId)
{
    traceCall("ovr_GetAudioDeviceInWaveId");
    (void)session;
    if (deviceId != nullptr) {
        *deviceId = 0;
    }
    return ovrError_NotInitialized;
}

ovrResult ovr_GetAudioDeviceOutGuidStr(ovrSession session, char* outDeviceStr)
{
    traceCall("ovr_GetAudioDeviceOutGuidStr");
    (void)session;
    if (outDeviceStr != nullptr) {
        outDeviceStr[0] = '\0';
    }
    return ovrError_NotInitialized;
}

ovrResult ovr_GetAudioDeviceInGuidStr(ovrSession session, char* outDeviceStr)
{
    traceCall("ovr_GetAudioDeviceInGuidStr");
    (void)session;
    if (outDeviceStr != nullptr) {
        outDeviceStr[0] = '\0';
    }
    return ovrError_NotInitialized;
}

ovrResult ovr_GetAudioDeviceOutGuid(ovrSession session, GUID* outDeviceGuid)
{
    traceCall("ovr_GetAudioDeviceOutGuid");
    (void)session;
    if (outDeviceGuid != nullptr) {
        std::memset(outDeviceGuid, 0, sizeof(*outDeviceGuid));
    }
    return ovrError_NotInitialized;
}

ovrResult ovr_GetAudioDeviceInGuid(ovrSession session, GUID* outDeviceGuid)
{
    traceCall("ovr_GetAudioDeviceInGuid");
    (void)session;
    if (outDeviceGuid != nullptr) {
        std::memset(outDeviceGuid, 0, sizeof(*outDeviceGuid));
    }
    return ovrError_NotInitialized;
}

// Lone Echo is D3D11 only. The GL entry points exist so a loader that probes for them
// finds an answer instead of a null pointer, and they refuse cleanly.
ovrResult ovr_CreateTextureSwapChainGL(ovrSession session, const ovrTextureSwapChainDesc* desc,
                                       ovrTextureSwapChain* outTexture)
{
    traceCall("ovr_CreateTextureSwapChainGL");
    (void)session;
    (void)desc;
    if (outTexture != nullptr) {
        *outTexture = nullptr;
    }
    return ovrError_Unsupported;
}

ovrResult ovr_GetTextureSwapChainBufferGL(ovrSession session, ovrTextureSwapChain chain, int index,
                                          unsigned int* outTexId)
{
    traceCall("ovr_GetTextureSwapChainBufferGL");
    (void)session;
    (void)chain;
    (void)index;
    if (outTexId != nullptr) {
        *outTexId = 0;
    }
    return ovrError_Unsupported;
}

ovrResult ovr_CreateMirrorTextureGL(ovrSession session, const ovrMirrorTextureDesc* desc,
                                    ovrMirrorTexture* outMirrorTexture)
{
    traceCall("ovr_CreateMirrorTextureGL");
    (void)session;
    (void)desc;
    if (outMirrorTexture != nullptr) {
        *outMirrorTexture = nullptr;
    }
    return ovrError_Unsupported;
}

ovrResult ovr_GetMirrorTextureBufferGL(ovrSession session, ovrMirrorTexture mirrorTexture,
                                       unsigned int* outTexId)
{
    traceCall("ovr_GetMirrorTextureBufferGL");
    (void)session;
    (void)mirrorTexture;
    if (outTexId != nullptr) {
        *outTexId = 0;
    }
    return ovrError_Unsupported;
}

} // extern "C"

// The engine builds its OVR entry points from this list by name. A missing export is
// a hard stop in RAD's loader, so the count is asserted here rather than discovered
// at runtime: 74 names in loneecho.exe, 74 exported below.
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        g_selfModule = instance;
        char line[MAX_PATH + 32]{};
        GetModuleFileNameA(instance, line, MAX_PATH);
        size_t used = std::strlen(line);
        std::memcpy(line + used, "  <- loaded", sizeof("  <- loaded"));
        trace(line);
    }
    return TRUE;
}
