// Starts Lone Echo suspended, injects the Oculus-runtime redirect while the process is
// still stopped, then lets it run.
//
// The redirect only works if it is in place before the engine's first instruction: the
// runtime is loaded early and a detour installed afterwards is a detour installed too
// late. Creating the process suspended and resuming it after the injection is the only
// way to guarantee the order.
//
// Usage
//     LEEarlyLaunch.exe <dll-to-inject> [-- <game exe>]
//
// Defaults to the Lone Echo install path. Exit code is 0 when the process was started
// and the DLL reported a successful load, non-zero otherwise.

#include <windows.h>

#include <cstdarg>
#include <iterator>
#include <string>

namespace {

constexpr const wchar_t* kDefaultGame = L"C:\\Games\\Lone Echo\\bin\\win7\\loneecho.exe";

void say(const wchar_t* format, ...)
{
    wchar_t buffer[2048]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, std::size(buffer), _TRUNCATE, format, args);
    va_end(args);
    wprintf(L"%ls\n", buffer);
}

std::wstring fullPath(const wchar_t* path)
{
    wchar_t buffer[MAX_PATH * 4]{};
    const DWORD length = GetFullPathNameW(path, static_cast<DWORD>(std::size(buffer)), buffer,
                                          nullptr);
    if (length == 0 || length >= std::size(buffer)) {
        return path;
    }
    return std::wstring(buffer, length);
}

bool inject(HANDLE process, const std::wstring& dll)
{
    const std::size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE,
                                  PAGE_READWRITE);
    if (remote == nullptr) {
        say(L"VirtualAllocEx failed: %lu", GetLastError());
        return false;
    }

    if (!WriteProcessMemory(process, remote, dll.c_str(), bytes, nullptr)) {
        say(L"WriteProcessMemory failed: %lu", GetLastError());
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }

    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    auto load = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        GetProcAddress(kernel32, "LoadLibraryW"));
    if (load == nullptr) {
        say(L"LoadLibraryW not found");
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }

    HANDLE thread = CreateRemoteThread(process, nullptr, 0, load, remote, 0, nullptr);
    if (thread == nullptr) {
        say(L"CreateRemoteThread failed: %lu", GetLastError());
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }

    WaitForSingleObject(thread, 30000);
    DWORD module = 0;
    GetExitCodeThread(thread, &module);
    CloseHandle(thread);
    VirtualFreeEx(process, remote, 0, MEM_RELEASE);

    if (module == 0) {
        say(L"the DLL did not load -- dependency or architecture mismatch");
        return false;
    }
    return true;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    std::wstring dll;
    std::wstring game = kDefaultGame;
    std::wstring gameArgs;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--") {
            if (i + 1 < argc) {
                game = argv[++i];
            }
        } else if (dll.empty()) {
            dll = arg;
        } else if (!arg.empty() && arg[0] == L'-') {
            // Anything dash-prefixed after the injector belongs to the game, so engine
            // switches (-skipentitlement and friends) reach it without a second launcher.
            // The switch's own value follows it as a bare token, so from here on the rest
            // of the command line is the game's.
            gameArgs += L" " + arg;
            for (int rest = i + 1; rest < argc; ++rest) {
                gameArgs += L" " + std::wstring(argv[rest]);
            }
            break;
        } else {
            game = arg;
        }
    }

    if (dll.empty()) {
        say(L"usage: LEEarlyLaunch.exe <dll-to-inject> [game exe]");
        return 2;
    }

    dll = fullPath(dll.c_str());
    game = fullPath(game.c_str());

    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        say(L"dll not found: %ls", dll.c_str());
        return 2;
    }
    if (GetFileAttributesW(game.c_str()) == INVALID_FILE_ATTRIBUTES) {
        say(L"game not found: %ls", game.c_str());
        return 2;
    }

    std::wstring directory = game;
    const std::size_t slash = directory.find_last_of(L'\\');
    directory = slash == std::wstring::npos ? std::wstring{} : directory.substr(0, slash);

    // The null HMD lives next to the injector, not next to the game, and the redirect
    // finds it through this variable.
    wchar_t self[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
    std::wstring selfDir(self);
    const std::size_t selfSlash = selfDir.find_last_of(L'\\');
    selfDir = selfSlash == std::wstring::npos ? std::wstring{} : selfDir.substr(0, selfSlash);

    const std::wstring nullOvr = selfDir + L"\\LENullOvr.dll";
    if (GetFileAttributesW(nullOvr.c_str()) != INVALID_FILE_ATTRIBUTES) {
        SetEnvironmentVariableW(L"LENULLOVR_PATH", nullOvr.c_str());
        say(L"null HMD: %ls", nullOvr.c_str());
    } else {
        say(L"note: no LENullOvr.dll next to the injector, the redirect will look for its own");
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};

    std::wstring commandLine = L"\"" + game + L"\"" + gameArgs;
    std::wstring mutableCommand = commandLine;

    say(L"starting %ls suspended", game.c_str());
    if (!CreateProcessW(game.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE,
                        CREATE_SUSPENDED, nullptr, directory.empty() ? nullptr : directory.c_str(),
                        &startup, &process)) {
        say(L"CreateProcessW failed: %lu", GetLastError());
        return 1;
    }

    say(L"pid %lu, injecting", process.dwProcessId);
    if (!inject(process.hProcess, dll)) {
        TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return 1;
    }

    // The redirect installs its detours on its own thread; give it the handful of
    // milliseconds it needs before the engine starts asking for a runtime.
    Sleep(250);

    say(L"resuming");
    if (ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
        say(L"ResumeThread failed: %lu", GetLastError());
    }

    CloseHandle(process.hThread);

    // Wait for the run to end so the exit code can be reported: a clean ExitProcess and
    // an access violation look identical from the outside otherwise.
    const DWORD waited = WaitForSingleObject(process.hProcess, 60000);
    if (waited == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(process.hProcess, &code);
        say(L"process exited, code 0x%08lX", code);
    } else {
        say(L"process still running after 60 s");
    }

    CloseHandle(process.hProcess);
    return 0;
}
