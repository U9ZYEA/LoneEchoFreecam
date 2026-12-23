#include <windows.h>

#include <iterator>
#include <string>

#include "freecam.h"
#include "log.h"
#include "osd.h"
#include "ovrhook.h"

namespace {

HMODULE       g_self = nullptr;
HANDLE        g_worker = nullptr;
volatile bool g_stop = false;

std::wstring moduleDirectory()
{
    wchar_t buffer[MAX_PATH * 4] = {};
    const DWORD length = GetModuleFileNameW(g_self, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer)) {
        return {};
    }
    std::wstring full(buffer, length);
    const std::size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : full.substr(0, slash);
}

DWORD WINAPI worker(void*)
{
    const std::wstring directory = moduleDirectory();

    le::logInit(directory);
    le::logLine("LEFreecam -- WASD freecam for Lone Echo (RAD engine, Oculus native)");

    le::Freecam::get().init(directory);

    if (!le::installRuntimeHook()) {
        le::logLine("no hook, thread exiting");
        le::logShutdown();
        return 0;
    }

    le::osdStart();

    while (!g_stop) {
        Sleep(100);
    }

    le::osdStop();
    le::removeRuntimeHook();
    le::Freecam::get().shutdown();
    le::logLine("shutdown clean");
    le::logShutdown();
    return 0;
}

}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        g_self = module;
        DisableThreadLibraryCalls(module);
        g_worker = CreateThread(nullptr, 0, &worker, nullptr, 0, nullptr);
        if (g_worker == nullptr) {
            return FALSE;
        }
        return TRUE;

    case DLL_PROCESS_DETACH:
        // reserved != NULL means the process is going away and other threads may
        // already be gone. Unpatching code pages there buys nothing and risks a
        // deadlock under the loader lock, so let the OS reclaim everything.
        if (reserved != nullptr) {
            break;
        }
        g_stop = true;
        if (g_worker != nullptr) {
            WaitForSingleObject(g_worker, 3000);
            CloseHandle(g_worker);
            g_worker = nullptr;
        }
        break;

    default:
        break;
    }
    return TRUE;
}
