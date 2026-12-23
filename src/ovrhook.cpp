#include "ovrhook.h"

#include "freecam.h"
#include "hook.h"
#include "log.h"

#include <windows.h>

#include <cstddef>
#include <iterator>
#include <string>

namespace le {
namespace {

constexpr const wchar_t* kRuntimeDll = L"LibOVRRT64_1.dll";

// The runtime exports these as forwarders, so the bytes that carry the patch
// live in LibOVRRTImpl64_1.dll. Getting the address through GetProcAddress is
// enough: Windows follows the forwarder for us.
constexpr const char* kTrackingExport = "ovr_GetTrackingState";
constexpr const char* kTrackingSensorExport = "ovr_GetTrackingStateWithSensorData";

// Both exports return ovrTrackingState by value. On x64 that means the caller
// hands the callee a hidden return buffer in RCX, and the callee hands the same
// pointer back in RAX. Declaring the pointer explicitly keeps our detour and our
// call into the trampoline byte-identical to the original ABI, and lets us poke
// the buffer instead of copying a struct whose size we would have to guess.
using GetTrackingStateFn = void* (*)(void* retBuf, void* session, double absTime, int latencyMarker);
using GetTrackingSensorFn = void* (*)(void* retBuf, void* session, double absTime, int latencyMarker, void* sensorData);

struct Target {
    const char* name;
    InlineHook  hook;
    void*       original;
};

Target g_plain{ kTrackingExport, {}, nullptr };
Target g_sensor{ kTrackingSensorExport, {}, nullptr };

// The runtime is free to implement the WithSensorData variant by calling the
// plain one, and if it does, both detours see the same buffer. Applying the
// offset at every level would move the camera twice per frame, so only the
// outermost call in a given thread gets to write.
thread_local int g_depth = 0;

void applyIfOutermost(void* result)
{
    if (result != nullptr && g_depth == 0) {
        Freecam::get().applyToTracking(result);
    }
}

void* detourPlain(void* retBuf, void* session, double absTime, int latencyMarker)
{
    const auto original = reinterpret_cast<GetTrackingStateFn>(g_plain.original);
    ++g_depth;
    void* result = original(retBuf, session, absTime, latencyMarker);
    --g_depth;
    applyIfOutermost(result);
    return result;
}

void* detourSensor(void* retBuf, void* session, double absTime, int latencyMarker, void* sensorData)
{
    const auto original = reinterpret_cast<GetTrackingSensorFn>(g_sensor.original);
    ++g_depth;
    void* result = original(retBuf, session, absTime, latencyMarker, sensorData);
    --g_depth;
    applyIfOutermost(result);
    return result;
}

std::wstring moduleNameForAddress(const void* address)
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
    std::wstring full(path);
    const std::size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? full : full.substr(slash + 1);
}

HMODULE waitForRuntime(DWORD timeoutMs)
{
    const DWORD start = GetTickCount();
    DWORD lastReport = start;

    for (;;) {
        HMODULE module = GetModuleHandleW(kRuntimeDll);
        if (module != nullptr) {
            return module;
        }
        const DWORD now = GetTickCount();
        if (now - start > timeoutMs) {
            return nullptr;
        }
        if (now - lastReport > 15000) {
            lastReport = now;
            logLine("[ovr] still waiting for %ls (%lu ms)", kRuntimeDll, now - start);
        }
        Sleep(200);
    }
}

// Returns true if the export exists and the detour went in. A missing export is
// not a failure -- older SDK builds shipped neither, newer ones ship both.
bool installOne(Target& target, HMODULE module, void* detour)
{
    void* address = reinterpret_cast<void*>(GetProcAddress(module, target.name));
    if (address == nullptr) {
        logLine("[ovr] %s absent, skipping", target.name);
        return false;
    }

    if (!target.hook.install(address, detour)) {
        logLine("[ovr] %s detour refused, prologue outside decoder subset", target.name);
        return false;
    }

    target.original = target.hook.original();
    logLine("[ovr] %s -> %p in %ls, trampoline %p",
            target.name, address, moduleNameForAddress(address).c_str(), target.original);
    return true;
}

}

bool installRuntimeHook()
{
    HMODULE module = waitForRuntime(600000);
    if (module == nullptr) {
        logLine("[ovr] %ls never loaded, nothing to hook", kRuntimeDll);
        return false;
    }
    logLine("[ovr] %ls at %p", kRuntimeDll, static_cast<void*>(module));

    const bool plain = installOne(g_plain, module, reinterpret_cast<void*>(&detourPlain));
    const bool sensor = installOne(g_sensor, module, reinterpret_cast<void*>(&detourSensor));

    if (!plain && !sensor) {
        logLine("[ovr] no usable tracking export, freecam inactive");
        return false;
    }

    Freecam::get().setHookInstalled(true);
    return true;
}

void removeRuntimeHook()
{
    bool any = false;
    Target* targets[2] = { &g_plain, &g_sensor };
    for (Target* target : targets) {
        if (target->hook.installed()) {
            target->hook.remove();
            any = true;
        }
        target->original = nullptr;
    }

    if (any) {
        Freecam::get().setHookInstalled(false);
        logLine("[ovr] hooks removed");
    }
}

}
