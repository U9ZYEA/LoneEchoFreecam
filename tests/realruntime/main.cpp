// Proof against the real thing.
//
// Loads the Oculus runtime that is actually installed on this machine, resolves
// ovr_GetTrackingState through its forwarder, and drives the same InlineHook the
// shipping freecam uses across the real export prologue. No headset, no game, no
// stand-in DLL -- this is the exact code path the mod takes in Lone Echo.
//
// Usage:
//   LEFreecamRealRuntime             hook, verify relocation, unhook
//   LEFreecamRealRuntime --call      same, then call the hooked export once
//
// --call is separate because calling the runtime before ovr_Initialize is not
// documented to be safe; the plain mode proves the hook without executing it.
//
// Exits 0 on success.

#include "hook.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>

namespace {

using GetTrackingStateFn = void* (*)(void* retBuf, void* session, double absTime, int latencyMarker);

le::InlineHook     g_hook;
GetTrackingStateFn g_original = nullptr;
int                g_detourHits = 0;
bool               g_forwardToRuntime = true;

// Same shape as the shipping detour: forward, then touch the buffer.
void* testDetour(void* retBuf, void* session, double absTime, int latencyMarker)
{
    ++g_detourHits;
    if (!g_forwardToRuntime) {
        // Reached but deliberately not forwarded: proves the patch lands in this
        // function without executing an uninitialised runtime.
        return retBuf;
    }
    return g_original(retBuf, session, absTime, latencyMarker);
}

// The second tracking export the engine may call instead. Same ABI, one extra
// argument, so it needs its own trampoline and its own detour.
using GetTrackingSensorFn = void* (*)(void* retBuf, void* session, double absTime,
                                      int latencyMarker, void* sensorData);

le::InlineHook      g_sensorHook;
GetTrackingSensorFn g_sensorOriginal = nullptr;
int                 g_sensorHits = 0;
bool                g_sensorForward = true;

void* testSensorDetour(void* retBuf, void* session, double absTime, int latencyMarker,
                       void* sensorData)
{
    ++g_sensorHits;
    if (!g_sensorForward) {
        return retBuf;
    }
    return g_sensorOriginal(retBuf, session, absTime, latencyMarker, sensorData);
}

bool check(const char* label, bool condition)
{
    std::printf("%-52s %s\n", label, condition ? "ok" : "FAIL");
    return condition;
}

// The runtime is wherever the Oculus installer says it is; read the same key the
// loader uses instead of hard-coding a path that moves between releases.
bool findRuntimeDirectory(std::wstring& out)
{
    wchar_t base[MAX_PATH * 2] = {};
    DWORD bytes = static_cast<DWORD>(sizeof(base));
    const LSTATUS status = RegGetValueW(HKEY_LOCAL_MACHINE,
                                        L"SOFTWARE\\WOW6432Node\\Oculus VR, LLC\\Oculus",
                                        L"Base", RRF_RT_REG_SZ, nullptr, base, &bytes);
    if (status != ERROR_SUCCESS) {
        return false;
    }

    std::wstring root(base);
    while (!root.empty() && (root.back() == L'\\' || root.back() == L'/')) {
        root.pop_back();
    }
    out = root + L"\\Support\\oculus-runtime";
    return true;
}

std::wstring baseName(const wchar_t* path)
{
    std::wstring full(path);
    const std::size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? full : full.substr(slash + 1);
}

std::wstring moduleOfAddress(const void* address)
{
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(address), &module) == FALSE) {
        return L"<unknown>";
    }
    wchar_t path[MAX_PATH * 2] = {};
    if (GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path))) == 0) {
        return L"<unknown>";
    }
    return baseName(path);
}

std::string hex(const std::uint8_t* bytes, std::size_t count)
{
    std::string out;
    char cell[4] = {};
    for (std::size_t i = 0; i < count; ++i) {
        std::snprintf(cell, sizeof(cell), "%02X ", bytes[i]);
        out += cell;
    }
    if (!out.empty()) {
        out.pop_back();
    }
    return out;
}

}

int main(int argc, char** argv)
{
    // The runtime is loaded into this process later, and it is not shy about
    // touching the process environment. Unbuffered output means nothing printed
    // before that point can be swallowed by a redirected or re-opened stream.
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    bool passed = true;
    bool callIt = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--call") == 0) {
            callIt = true;
        }
    }

    std::wstring directory;
    passed &= check("runtime directory found in the registry", findRuntimeDirectory(directory));
    if (!passed) {
        std::printf("\nSELFTEST FAILED\n");
        return 1;
    }
    std::wprintf(L"runtime: %ls\n", directory.c_str());

    const std::wstring path = directory + L"\\LibOVRRT64_1.dll";
    // LOAD_WITH_ALTERED_SEARCH_PATH so the forwarder resolves LibOVRRTImpl64_1
    // out of the runtime directory rather than the test's own directory.
    HMODULE runtime = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    passed &= check("real LibOVRRT64_1.dll loaded", runtime != nullptr);
    if (runtime == nullptr) {
        std::printf("LoadLibrary failed: %lu\n", GetLastError());
        std::printf("\nSELFTEST FAILED\n");
        return 1;
    }

    auto* target = reinterpret_cast<std::uint8_t*>(
        GetProcAddress(runtime, "ovr_GetTrackingState"));
    passed &= check("ovr_GetTrackingState resolved", target != nullptr);
    if (target == nullptr) {
        std::printf("\nSELFTEST FAILED\n");
        return 1;
    }

    const std::wstring site = moduleOfAddress(target);
    std::wprintf(L"patch site: %p in %ls\n", target, site.c_str());
    passed &= check("forwarder resolved into the implementation module",
                    site == L"LibOVRRTImpl64_1.dll");

    constexpr std::size_t kPeek = 16;
    std::uint8_t original[kPeek] = {};
    std::memcpy(original, target, kPeek);
    std::printf("prologue : %s\n", hex(original, kPeek).c_str());
    passed &= check("export is not already hooked", original[0] != 0xE9);

    if (!g_hook.install(target, reinterpret_cast<void*>(&testDetour))) {
        std::printf("\nSELFTEST FAILED (hook refused the real prologue)\n");
        return 1;
    }
    g_original = reinterpret_cast<GetTrackingStateFn>(g_hook.original());

    passed &= check("hook installed on the real export", g_hook.installed());
    passed &= check("target now begins with E9", target[0] == 0xE9);
    passed &= check("trampoline was built", g_original != nullptr);

    const auto* trampoline = static_cast<const std::uint8_t*>(g_hook.original());
    if (trampoline != nullptr) {
        std::printf("trampoline: %s\n", hex(trampoline, 16).c_str());
        // The relocated first instruction is `mov [rsp+10h], rbx`; nothing in it
        // is RIP-relative, so the bytes must survive the move unchanged except
        // for the absolute jump that follows them.
        passed &= check("first instruction relocated byte-for-byte",
                        std::memcmp(trampoline, original, 5) == 0);
    }

    {
        // Call the patched export, not the trampoline: this is the only way to
        // prove the E9 at the real entry point lands in our detour.
        const auto callable = reinterpret_cast<GetTrackingStateFn>(target);
        g_detourHits = 0;
        g_forwardToRuntime = false;

        struct ReturnBuffer
        {
            float bytes[78];   // sizeof(ovrTrackingState) >= 280 on every SDK
        } buffer{};

        (void)callable(&buffer, nullptr, 0.0, 0);
        passed &= check("detour reached through the real export", g_detourHits == 1);

        if (callIt) {
            g_forwardToRuntime = true;
            g_detourHits = 0;
            (void)callable(&buffer, nullptr, 0.0, 0);
            passed &= check("detour forwarded through the real trampoline",
                            g_detourHits == 1);
        }
        g_forwardToRuntime = true;
    }

    g_hook.remove();
    g_original = nullptr;

    passed &= check("export restored byte-for-byte",
                    std::memcmp(target, original, kPeek) == 0);
    passed &= check("hook reports uninstalled", !g_hook.installed());

    {
        // The engine may call the sensor variant instead of the plain one, so the
        // shipping build hooks both. Prove the second prologue decodes too.
        auto* sensorTarget = reinterpret_cast<std::uint8_t*>(
            GetProcAddress(runtime, "ovr_GetTrackingStateWithSensorData"));
        passed &= check("ovr_GetTrackingStateWithSensorData resolved", sensorTarget != nullptr);

        if (sensorTarget != nullptr) {
            std::uint8_t sensorOriginal[kPeek] = {};
            std::memcpy(sensorOriginal, sensorTarget, kPeek);
            std::printf("sensor   : %s\n", hex(sensorOriginal, kPeek).c_str());

            if (g_sensorHook.install(sensorTarget, reinterpret_cast<void*>(&testSensorDetour))) {
                g_sensorOriginal = reinterpret_cast<GetTrackingSensorFn>(g_sensorHook.original());
                passed &= check("hook installed on the sensor export", g_sensorHook.installed());
                passed &= check("sensor target now begins with E9", sensorTarget[0] == 0xE9);

                const auto callable = reinterpret_cast<GetTrackingSensorFn>(sensorTarget);
                struct ReturnBuffer
                {
                    float bytes[78];
                } buffer{};

                g_sensorHits = 0;
                g_sensorForward = false;
                (void)callable(&buffer, nullptr, 0.0, 0, nullptr);
                g_sensorForward = true;
                passed &= check("detour reached through the sensor export", g_sensorHits == 1);

                g_sensorHook.remove();
                g_sensorOriginal = nullptr;
                passed &= check("sensor export restored byte-for-byte",
                                std::memcmp(sensorTarget, sensorOriginal, kPeek) == 0);
            } else {
                passed &= check("hook installed on the sensor export", false);
            }
        }
    }

    std::printf("\n%s\n", passed ? "SELFTEST OK" : "SELFTEST FAILED");
    return passed ? 0 : 1;
}
