// Redirects the engine's Oculus runtime load to the null HMD.
//
// Lone Echo does not load LibOVRRT64_1.dll by name from its own directory. At startup
// it resolves the runtime through the Oculus registry and calls LoadLibrary on the
// full path of C:\Program Files\Meta Horizon\Support\oculus-runtime\LibOVRRTImpl64_1.dll,
// which no search-order trick can reach and which would otherwise report ovrError_NoHmd
// on a machine with no headset.
//
// So this DLL hooks the two loader entry points and swaps that path for ours. It is
// injected into loneecho.exe while the process is still suspended, before the engine's
// first instruction runs, so the redirect is in place before the load is ever attempted.
//
// Nothing on disk is modified. Remove the injection and the game is stock Oculus again.

#include <windows.h>

#include <cstdint>
#include <iterator>
#include <psapi.h>
#include <string>

#include <d3d11.h>
#include <dxgi.h>

#include "hook.h"
#include "log.h"

namespace {

HMODULE g_self = nullptr;

le::InlineHook g_loadLibraryExW;
le::InlineHook g_loadLibraryW;
le::InlineHook g_outputDebugW;
le::InlineHook g_outputDebugA;
le::InlineHook g_createDevice;
le::InlineHook g_createDeviceSwapChain;
le::InlineHook g_loggedInUser;
le::InlineHook g_propertySnapshot;

// loneecho.exe+0x7A12A0 fills a snapshot struct with the engine's VR properties --
// applicationvisible, wearingheadset, headsetconnected, trackercount, hand poses --
// by calling a script-VM getter per hashed name. The front end decides whether to put
// the hardware-error panel on screen from these values; logging what the VM actually
// answers and forcing the VR-health flags true is the whole test.
using PropertySnapshotFn = void(__fastcall*)(void* out, void* context);

void __fastcall detourPropertySnapshot(void* out, void* context)
{
    auto original = reinterpret_cast<PropertySnapshotFn>(g_propertySnapshot.original());
    if (original != nullptr) {
        original(out, context);
    }
    if (out == nullptr) {
        return;
    }

    auto* bytes = static_cast<unsigned char*>(out);
    const int trackerCount = *reinterpret_cast<int*>(bytes + 4);
    const float lx = *reinterpret_cast<float*>(bytes + 8);
    const float ly = *reinterpret_cast<float*>(bytes + 12);
    const float lz = *reinterpret_cast<float*>(bytes + 16);
    const float rx = *reinterpret_cast<float*>(bytes + 0x24);
    const float ry = *reinterpret_cast<float*>(bytes + 0x28);
    const float rz = *reinterpret_cast<float*>(bytes + 0x2C);

    static LONG calls = 0;
    const LONG n = InterlockedIncrement(&calls);
    if (n <= 8 || (n % 600) == 0) {
        le::logLine("[props] #%ld visible=%u wearing=%u connected=%u trackers=%d "
                    "lpos=(%.2f,%.2f,%.2f) rpos=(%.2f,%.2f,%.2f)",
                    n, static_cast<unsigned>(bytes[0]), static_cast<unsigned>(bytes[1]),
                    static_cast<unsigned>(bytes[2]), trackerCount, lx, ly, lz, rx, ry, rz);
    }

    // The hardware-health flags the front end reads. The null runtime has a headset
    // mounted, visible and focused, with one tracker; make the VM snapshot say so.
    bytes[1] = 1;
    bytes[2] = 1;
    if (*reinterpret_cast<int*>(bytes + 4) < 1) {
        *reinterpret_cast<int*>(bytes + 4) = 1;
    }
}

// The engine gave up creating a D3D device and the next line dereferenced the null it
// got back. Logging the call tells us which adapter, feature level and flags failed and
// what the driver said, which is the difference between a guess and a fix.
using CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                        const D3D_FEATURE_LEVEL*, UINT, UINT,
                                        ID3D11Device**, D3D_FEATURE_LEVEL*,
                                        ID3D11DeviceContext**);

HRESULT WINAPI detourCreateDevice(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType,
                                  HMODULE software, UINT flags,
                                  const D3D_FEATURE_LEVEL* levels, UINT levelCount,
                                  UINT sdkVersion, ID3D11Device** device,
                                  D3D_FEATURE_LEVEL* featureLevel,
                                  ID3D11DeviceContext** context)
{
    le::logLine("[d3d] D3D11CreateDevice driver=%d flags=0x%X levels=%u sdk=%u",
                static_cast<int>(driverType), flags, levelCount, sdkVersion);
    if (adapter != nullptr) {
        DXGI_ADAPTER_DESC adapterDesc{};
        if (SUCCEEDED(adapter->GetDesc(&adapterDesc))) {
            le::logLine("[d3d]   adapter '%ls' luid %08lX:%08lX", adapterDesc.Description,
                        static_cast<unsigned long>(adapterDesc.AdapterLuid.HighPart),
                        static_cast<unsigned long>(adapterDesc.AdapterLuid.LowPart));
        }
    } else {
        le::logLine("[d3d]   adapter: NULL (default)");
    }

    auto original = reinterpret_cast<CreateDeviceFn>(g_createDevice.original());
    if (original == nullptr) {
        return E_FAIL;
    }
    const HRESULT result = original(adapter, driverType, software, flags, levels, levelCount,
                                    sdkVersion, device, featureLevel, context);
    le::logLine("[d3d]   -> hr=0x%08lX device=%p featureLevel=0x%X", static_cast<unsigned long>(result),
                static_cast<void*>(device != nullptr ? *device : nullptr),
                featureLevel != nullptr ? static_cast<unsigned>(*featureLevel) : 0u);
    return result;
}

// RAD writes its assert and fatal messages through OutputDebugString, which is invisible
// unless a debugger is attached. Routing them to the log is the difference between a
// dump with no story and the engine naming its own failure.
void WINAPI detourOutputDebugW(LPCWSTR text)
{
    if (text != nullptr) {
        le::logLine("[odb] %ls", text);
    }
    auto original = reinterpret_cast<void(WINAPI*)(LPCWSTR)>(g_outputDebugW.original());
    if (original != nullptr) {
        original(text);
    }
}

void WINAPI detourOutputDebugA(LPCSTR text)
{
    if (text != nullptr) {
        le::logLine("[odb] %hs", text);
    }
    auto original = reinterpret_cast<void(WINAPI*)(LPCSTR)>(g_outputDebugA.original());
    if (original != nullptr) {
        original(text);
    }
}

const wchar_t* fileNameOf(const wchar_t* path);

// Name the module an address belongs to, so a fault is reported as
// "nvd3dumx.dll+0x1234" instead of a bare pointer.
void describeAddress(const void* address, wchar_t* out, std::size_t capacity)
{
    HMODULE modules[512]{};
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed)) {
        _snwprintf_s(out, capacity, _TRUNCATE, L"%p", address);
        return;
    }

    const std::size_t count = needed / sizeof(modules[0]);
    HMODULE owner = nullptr;
    const unsigned char* ownerBase = nullptr;
    for (std::size_t i = 0; i < count && i < std::size(modules); ++i) {
        MODULEINFO info{};
        if (!GetModuleInformation(GetCurrentProcess(), modules[i], &info, sizeof(info))) {
            continue;
        }
        const auto* base = static_cast<const unsigned char*>(info.lpBaseOfDll);
        if (static_cast<const unsigned char*>(address) >= base &&
            static_cast<const unsigned char*>(address) < base + info.SizeOfImage) {
            owner = modules[i];
            ownerBase = base;
            break;
        }
    }

    if (owner == nullptr) {
        _snwprintf_s(out, capacity, _TRUNCATE, L"%p (no module)", address);
        return;
    }

    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(owner, path, static_cast<DWORD>(std::size(path)));
    const wchar_t* name = fileNameOf(path);
    _snwprintf_s(out, capacity, _TRUNCATE, L"%ls+0x%llX", name,
                 static_cast<unsigned long long>(
                     static_cast<const unsigned char*>(address) -
                     ownerBase));
}

LONG CALLBACK onException(EXCEPTION_POINTERS* info)
{
    if (info == nullptr || info->ExceptionRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const EXCEPTION_RECORD* record = info->ExceptionRecord;

    // 0x40010006 is a debug print and 0xE06D7363 is a C++ throw: both are normal traffic
    // in a shipping engine and neither names the crash. Counting them against a report
    // budget is how the real access violation got swallowed earlier.
    if (record->ExceptionCode == 0x40010006 || record->ExceptionCode == 0xE06D7363) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    wchar_t where[512]{};
    describeAddress(record->ExceptionAddress, where, std::size(where));

    static LONG reported = 0;
    if (reported != 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    InterlockedIncrement(&reported);

    le::logLine("[fault] code 0x%08lX at %ls (first chance)",
                record->ExceptionCode, where);

    // The frame that faulted is the whole point, and the stack is still intact here --
    // this is the only moment it can be read. CaptureStackBackTrace walks the live
    // unwind data of every loaded module, so the names are real.
    void* frames[64]{};
    const USHORT count = CaptureStackBackTrace(0, static_cast<DWORD>(std::size(frames)),
                                               frames, nullptr);
    for (USHORT i = 0; i < count; ++i) {
        wchar_t frame[512]{};
        describeAddress(frames[i], frame, std::size(frame));
        le::logLine("[fault]   #%u %ls", static_cast<unsigned>(i), frame);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

std::wstring g_target;   // full path to LENullOvr.dll
bool         g_active = false;

using LoadLibraryExWFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
using LoadLibraryWFn = HMODULE(WINAPI*)(LPCWSTR);

std::wstring moduleDirectory(HMODULE module)
{
    wchar_t path[MAX_PATH * 4]{};
    const DWORD length = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
    if (length == 0 || length >= std::size(path)) {
        return {};
    }
    std::wstring full(path, length);
    const std::size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : full.substr(0, slash);
}

// Only the base name matters: the engine may hand us a full path, a bare name, or a
// path with a different drive layout depending on how the runtime service reports it.
const wchar_t* fileNameOf(const wchar_t* path)
{
    if (path == nullptr) {
        return L"";
    }
    const wchar_t* slash = wcsrchr(path, L'\\');
    const wchar_t* fwd = wcsrchr(path, L'/');
    const wchar_t* last = slash != nullptr ? slash : fwd;
    if (fwd != nullptr && (last == nullptr || fwd > last)) {
        last = fwd;
    }
    return last != nullptr ? last + 1 : path;
}

bool isOculusRuntime(const wchar_t* path)
{
    const wchar_t* name = fileNameOf(path);
    static const wchar_t* const kNames[] = {
        L"LibOVRRT64_1.dll",
        L"LibOVRRTImpl64_1.dll",
        L"LibOVRRT64.dll",
        L"LibOVRRTImpl64.dll",
    };
    for (const wchar_t* candidate : kNames) {
        if (_wcsicmp(name, candidate) == 0) {
            return true;
        }
    }
    return false;
}

HMODULE WINAPI detourLoadLibraryExW(LPCWSTR fileName, HANDLE file, DWORD flags)
{
    auto original = reinterpret_cast<LoadLibraryExWFn>(g_loadLibraryExW.original());
    if (original == nullptr) {
        return nullptr;
    }

    if (g_active && isOculusRuntime(fileName)) {
        le::logLine("[redirect] %ls -> %ls", fileName, g_target.c_str());
        HMODULE module = original(g_target.c_str(), nullptr, flags);
        if (module != nullptr) {
            return module;
        }
        le::logLine("[redirect] adopting the null HMD failed, falling through");
    }
    return original(fileName, file, flags);
}

HMODULE WINAPI detourLoadLibraryW(LPCWSTR fileName)
{
    auto original = reinterpret_cast<LoadLibraryWFn>(g_loadLibraryW.original());
    if (original == nullptr) {
        return nullptr;
    }

    if (g_active && isOculusRuntime(fileName)) {
        le::logLine("[redirect] %ls -> %ls", fileName, g_target.c_str());
        HMODULE module = original(g_target.c_str());
        if (module != nullptr) {
            return module;
        }
        le::logLine("[redirect] adopting the null HMD failed, falling through");
    }
    return original(fileName);
}

// The engine's Oculus provider asks the platform library who is signed in before it hands
// the front end a persona. With no Meta client there is no signature, so the real platform
// DLL answers "must call get_signature first" and the provider reports a null user -- which
// leaves the title screen rendered but not wired to a player. The id is only used as a
// handle, so a fixed non-zero value is the whole fix.
using GetLoggedInUserFn = unsigned long long(WINAPI*)();

unsigned long long WINAPI detourGetLoggedInUser()
{
    static LONG calls = 0;
    if (InterlockedIncrement(&calls) <= 4) {
        le::logLine("[platform] ovr_User_GetLoggedInUser -> 1");
    }
    return 1ull;
}

// The export lives in whichever platform module the installed runtime ships, so the name
// is looked up across every loaded module instead of guessing the file.
void* findExport(const char* name)
{
    HMODULE modules[512]{};
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed)) {
        return nullptr;
    }
    const std::size_t count = needed / sizeof(modules[0]);
    for (std::size_t i = 0; i < count && i < std::size(modules); ++i) {
        void* fn = reinterpret_cast<void*>(GetProcAddress(modules[i], name));
        if (fn != nullptr) {
            return fn;
        }
    }
    return nullptr;
}

DWORD WINAPI platformWorker(void*)
{
    for (int attempt = 0; attempt < 2400; ++attempt) {
        void* fn = findExport("ovr_User_GetLoggedInUser");
        if (fn != nullptr) {
            if (g_loggedInUser.install(fn, reinterpret_cast<void*>(&detourGetLoggedInUser))) {
                le::logLine("[platform] logged-in user pinned at %p", fn);
            } else {
                le::logLine("[platform] user detour refused at %p", fn);
            }
            return 0;
        }
        Sleep(25);
    }
    le::logLine("[platform] never saw ovr_User_GetLoggedInUser");
    return 0;
}

DWORD WINAPI worker(void*)
{
    const std::wstring directory = moduleDirectory(g_self);
    le::logInit(directory);
    le::logLine("LEOvrRedirect -- point the engine's Oculus runtime at the null HMD");

    // The engine swallows its own crashes into a BugSplat report that names no module.
    // A first-chance handler here sees every exception before that and can name the
    // faulting module, which is the only way to tell a runtime bug from a game bug.
    AddVectoredExceptionHandler(1, &onException);

    wchar_t env[MAX_PATH * 4]{};
    const DWORD envLength = GetEnvironmentVariableW(L"LENULLOVR_PATH", env,
                                                    static_cast<DWORD>(std::size(env)));
    if (envLength > 0 && envLength < std::size(env)) {
        g_target.assign(env, envLength);
    } else {
        g_target = directory;
        if (!g_target.empty() && g_target.back() != L'\\') {
            g_target.push_back(L'\\');
        }
        g_target += L"LENullOvr.dll";
    }

    if (GetFileAttributesW(g_target.c_str()) == INVALID_FILE_ATTRIBUTES) {
        le::logLine("[redirect] null HMD not found at %ls, staying out of the way",
                    g_target.c_str());
        le::logShutdown();
        return 0;
    }
    le::logLine("[redirect] null HMD: %ls", g_target.c_str());

    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    void* loadEx = reinterpret_cast<void*>(GetProcAddress(kernel32, "LoadLibraryExW"));
    void* load = reinterpret_cast<void*>(GetProcAddress(kernel32, "LoadLibraryW"));

    // Order matters: the plain entry point is live first so an early load still
    // redirects, then the extended one covers the registry path the engine actually uses.
    if (!g_loadLibraryW.install(load, reinterpret_cast<void*>(&detourLoadLibraryW))) {
        le::logLine("[redirect] LoadLibraryW detour refused");
    }
    if (!g_loadLibraryExW.install(loadEx, reinterpret_cast<void*>(&detourLoadLibraryExW))) {
        le::logLine("[redirect] LoadLibraryExW detour refused");
    }

    // Arm the redirect before anything else on this thread: the engine reaches for the
    // runtime early, and a stall waiting for another module must not hold the door open.
    g_active = true;
    le::logLine("[redirect] armed (Ex=%d W=%d)",
                g_loadLibraryExW.installed() ? 1 : 0,
                g_loadLibraryW.installed() ? 1 : 0);

    // The engine is ASLR-relocated, so the RVA comes off the live module base.
    HMODULE engine = GetModuleHandleW(nullptr);
    if (engine != nullptr) {
        void* snapshot = reinterpret_cast<void*>(
            reinterpret_cast<std::uintptr_t>(engine) + 0x7A12A0ull);
        const bool ok = g_propertySnapshot.install(snapshot,
                                                   reinterpret_cast<void*>(&detourPropertySnapshot));
        le::logLine("[props] snapshot hook at %p (base %p) installed=%d", snapshot,
                    static_cast<void*>(engine), ok ? 1 : 0);
    } else {
        le::logLine("[props] no engine module, snapshot hook skipped");
    }

    // Independent thread: this one can spend its whole life waiting for a module the
    // engine has not loaded yet without holding up the rest of the setup.
    HANDLE platform = CreateThread(nullptr, 0, &platformWorker, nullptr, 0, nullptr);
    if (platform != nullptr) {
        CloseHandle(platform);
    }

    // D3D11 lives in a delay-loaded module: wait for it, then watch the device being
    // created. This runs on our own thread, so a stall here costs nothing.
    for (int attempt = 0; attempt < 600; ++attempt) {
        HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll");
        if (d3d11 != nullptr) {
            void* create = reinterpret_cast<void*>(GetProcAddress(d3d11, "D3D11CreateDevice"));
            if (create != nullptr) {
                g_createDevice.install(create, reinterpret_cast<void*>(&detourCreateDevice));
                le::logLine("[d3d] D3D11CreateDevice watched (installed=%d)",
                            g_createDevice.installed() ? 1 : 0);
            }
            break;
        }
        Sleep(50);
    }

    void* debugW = reinterpret_cast<void*>(GetProcAddress(kernel32, "OutputDebugStringW"));
    void* debugA = reinterpret_cast<void*>(GetProcAddress(kernel32, "OutputDebugStringA"));
    g_outputDebugW.install(debugW, reinterpret_cast<void*>(&detourOutputDebugW));
    g_outputDebugA.install(debugA, reinterpret_cast<void*>(&detourOutputDebugA));

    le::logLine("[redirect] output capture (odb=%d/%d)",
                g_outputDebugW.installed() ? 1 : 0,
                g_outputDebugA.installed() ? 1 : 0);
    return 0;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = module;
        DisableThreadLibraryCalls(module);

        // Installing a detour takes a heap and a VirtualAlloc; doing that under the
        // loader lock is how a shim deadlocks the host. Work happens on a thread.
        HANDLE thread = CreateThread(nullptr, 0, &worker, nullptr, 0, nullptr);
        if (thread != nullptr) {
            CloseHandle(thread);
        }
    }
    return TRUE;
}
