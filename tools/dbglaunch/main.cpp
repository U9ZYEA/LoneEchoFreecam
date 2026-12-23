// Launches Lone Echo under a debugger that is ours.
//
// The engine ships a BugSplat crash helper and pre-empts every in-process handler: the
// vectored handler we injected never sees the access violation because the helper takes
// the exception first and the only evidence left is a minidump nothing here can open.
// Windows allows exactly one debugger per process, so attaching first wins the race --
// the fault arrives as a first-chance debug event, with the thread's registers intact.
//
// The DLL is injected at the process-creation breakpoint, before the entry point runs,
// so the Oculus-runtime redirect is already armed when the engine asks for a headset.
//
//     LEDebugLaunch.exe <dll-to-inject> [-- <game exe>]

#include <windows.h>
#include <dbghelp.h>
#include <psapi.h>

#include <cstdarg>
#include <cstdio>
#include <iterator>
#include <string>
#include <vector>

namespace {

constexpr const wchar_t* kDefaultGame = L"C:\\Games\\Lone Echo\\bin\\win7\\loneecho.exe";

std::wstring g_logPath;

void say(const wchar_t* format, ...)
{
    wchar_t buffer[4096]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, std::size(buffer), _TRUNCATE, format, args);
    va_end(args);
    wprintf(L"%ls\n", buffer);

    if (!g_logPath.empty()) {
        char narrow[8192]{};
        const int written = WideCharToMultiByte(CP_UTF8, 0, buffer, -1, narrow,
                                                static_cast<int>(std::size(narrow)) - 1,
                                                nullptr, nullptr);
        if (written > 0) {
            // Opened per line with full sharing: the tool is often inspected while it is
            // still holding the game open, and a locked log is a log nobody reads.
            HANDLE file = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                DWORD wrote = 0;
                WriteFile(file, narrow, static_cast<DWORD>(written - 1), &wrote, nullptr);
                WriteFile(file, "\r\n", 2, &wrote, nullptr);
                CloseHandle(file);
            }
        }
    }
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

struct Module {
    DWORD64 base = 0;
    DWORD   size = 0;
    std::wstring name;
};

std::vector<Module> modulesOf(HANDLE process)
{
    std::vector<Module> out;
    HMODULE handles[1024]{};
    DWORD needed = 0;
    if (!EnumProcessModulesEx(process, handles, sizeof(handles), &needed, LIST_MODULES_ALL)) {
        return out;
    }
    const std::size_t count = needed / sizeof(handles[0]);
    for (std::size_t i = 0; i < count && i < std::size(handles); ++i) {
        MODULEINFO info{};
        if (!GetModuleInformation(process, handles[i], &info, sizeof(info))) {
            continue;
        }
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameExW(process, handles[i], path, static_cast<DWORD>(std::size(path)));
        std::wstring name(path);
        const std::size_t slash = name.find_last_of(L"\\/");
        Module module{};
        module.base = reinterpret_cast<DWORD64>(info.lpBaseOfDll);
        module.size = info.SizeOfImage;
        module.name = slash == std::wstring::npos ? name : name.substr(slash + 1);
        out.push_back(std::move(module));
    }
    return out;
}

std::wstring describe(const std::vector<Module>& modules, DWORD64 address)
{
    for (const Module& module : modules) {
        if (address >= module.base && address < module.base + module.size) {
            wchar_t buffer[512]{};
            _snwprintf_s(buffer, std::size(buffer), _TRUNCATE, L"%ls+0x%llX", module.name.c_str(),
                         static_cast<unsigned long long>(address - module.base));
            return buffer;
        }
    }
    wchar_t fallback[64]{};
    _snwprintf_s(fallback, std::size(fallback), _TRUNCATE, L"0x%llX",
                 static_cast<unsigned long long>(address));
    return fallback;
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
    auto load = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(kernel32, "LoadLibraryW"));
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
    return module != 0;
}

// One frame per line, unwound with the target's own .pdata through the debugger's
// process handle. DbgHelp reads the target with ReadProcessMemory; the thread is
// stopped inside the debug event, so the stack is exactly as the fault left it.
void dumpStack(HANDLE process, HANDLE thread, const CONTEXT& context,
               const std::vector<Module>& modules, int maxFrames = 32)
{
    STACKFRAME64 frame{};
    frame.AddrPC.Offset = context.Rip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrStack.Offset = context.Rsp;
    frame.AddrStack.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = context.Rbp;
    frame.AddrFrame.Mode = AddrModeFlat;

    CONTEXT walk = context;
    for (int depth = 0; depth < maxFrames; ++depth) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, &frame, &walk,
                         nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr)) {
            break;
        }
        const DWORD64 address = frame.AddrPC.Offset;
        if (address == 0) {
            break;
        }

        std::wstring name = describe(modules, address);
        char symbolBuffer[sizeof(SYMBOL_INFO) + 256]{};
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(symbolBuffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 256;
        DWORD64 displacement = 0;
        if (SymFromAddr(process, address, &displacement, symbol)) {
            const wchar_t* wideName = nullptr;
            wchar_t converted[256]{};
            MultiByteToWideChar(CP_UTF8, 0, symbol->Name, -1, converted,
                                static_cast<int>(std::size(converted)));
            wideName = converted;
            name += L"  ";
            name += wideName;
        }
        say(L"  #%d %ls", depth, name.c_str());
    }
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    std::wstring dll;
    std::wstring game = kDefaultGame;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--") {
            if (i + 1 < argc) {
                game = argv[++i];
            }
        } else if (dll.empty()) {
            dll = arg;
        } else {
            game = arg;
        }
    }

    if (dll.empty()) {
        say(L"usage: LEDebugLaunch.exe <dll-to-inject> [game exe]");
        return 2;
    }

    dll = fullPath(dll.c_str());
    game = fullPath(game.c_str());

    std::wstring directory = game;
    const std::size_t slash = directory.find_last_of(L'\\');
    directory = slash == std::wstring::npos ? std::wstring{} : directory.substr(0, slash);

    wchar_t self[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
    std::wstring selfDir(self);
    const std::size_t selfSlash = selfDir.find_last_of(L'\\');
    selfDir = selfSlash == std::wstring::npos ? std::wstring{} : selfDir.substr(0, selfSlash);

    g_logPath = selfDir + L"\\LEDebugLaunch.log";
    DeleteFileW(g_logPath.c_str());

    const std::wstring nullOvr = selfDir + L"\\LENullOvr.dll";
    if (GetFileAttributesW(nullOvr.c_str()) != INVALID_FILE_ATTRIBUTES) {
        SetEnvironmentVariableW(L"LENULLOVR_PATH", nullOvr.c_str());
        say(L"null HMD: %ls", nullOvr.c_str());
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};

    std::wstring commandLine = L"\"" + game + L"\"";
    std::wstring mutableCommand = commandLine;

    say(L"starting %ls under the debugger", game.c_str());
    if (!CreateProcessW(game.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE,
                        DEBUG_ONLY_THIS_PROCESS, nullptr, directory.c_str(),
                        &startup, &process)) {
        say(L"CreateProcessW failed: %lu", GetLastError());
        return 1;
    }

    say(L"pid %lu", process.dwProcessId);

    bool injected = false;
    bool injectAfterContinue = false;
    bool sawFault = false;
    bool running = true;

    while (running) {
        DEBUG_EVENT event{};
        if (!WaitForDebugEvent(&event, INFINITE)) {
            break;
        }

        DWORD continueStatus = DBG_CONTINUE;
        const std::vector<Module> modules = modulesOf(process.hProcess);

        switch (event.dwDebugEventCode) {
        case CREATE_PROCESS_DEBUG_EVENT:
            if (event.u.CreateProcessInfo.hFile != nullptr) {
                CloseHandle(event.u.CreateProcessInfo.hFile);
            }
            // The target is frozen while this event is being handled, so a remote thread
            // started now could never run. Mark it and inject right after the continue,
            // while the process is live but still inside ntdll's startup.
            injectAfterContinue = true;
            break;

        case LOAD_DLL_DEBUG_EVENT:
            if (event.u.LoadDll.hFile != nullptr) {
                CloseHandle(event.u.LoadDll.hFile);
            }
            break;

        case EXCEPTION_DEBUG_EVENT: {
            const EXCEPTION_RECORD& record = event.u.Exception.ExceptionRecord;
            const DWORD code = record.ExceptionCode;

            // Debug prints, thread names, C++ throws and the initial breakpoint are
            // normal traffic. Only report what could actually kill the process.
            const bool noise = code == 0x40010006 || code == 0x406D1388 ||
                               code == 0xE06D7363 || code == EXCEPTION_BREAKPOINT;
            if (!noise) {
                say(L"exception 0x%08lX at %ls (chance %u)", code,
                    describe(modules, reinterpret_cast<DWORD64>(record.ExceptionAddress)).c_str(),
                    event.u.Exception.dwFirstChance);

                if (!sawFault) {
                    sawFault = true;
                    CONTEXT context{};
                    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;

                    // The debug event's thread is not the process' primary handle: open
                    // it by id, read its registers, walk, then let it go.
                    HANDLE faultThread = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME |
                                                        THREAD_QUERY_INFORMATION,
                                                    FALSE, event.dwThreadId);
                    if (faultThread != nullptr) {
                        if (GetThreadContext(faultThread, &context)) {
                            dumpStack(process.hProcess, faultThread, context, modules);
                        } else {
                            say(L"  (no thread context: GetThreadContext failed %lu)", GetLastError());
                        }
                        CloseHandle(faultThread);
                    } else {
                        say(L"  (no thread context: OpenThread failed %lu)", GetLastError());
                    }
                }
                // Do not swallow it: the game's own handler should still see what happened.
                continueStatus = DBG_EXCEPTION_NOT_HANDLED;
            }
            break;
        }

        case EXIT_PROCESS_DEBUG_EVENT:
            say(L"process exited, code 0x%08lX", event.u.ExitProcess.dwExitCode);
            running = false;
            break;

        case EXIT_THREAD_DEBUG_EVENT:
        case CREATE_THREAD_DEBUG_EVENT:
        case UNLOAD_DLL_DEBUG_EVENT:
        case OUTPUT_DEBUG_STRING_EVENT:
        case RIP_EVENT:
        default:
            break;
        }

        ContinueDebugEvent(event.dwProcessId, event.dwThreadId, continueStatus);

        if (injectAfterContinue) {
            injectAfterContinue = false;
            injected = inject(process.hProcess, dll);
            say(injected ? L"injected before the entry point ran" : L"injection FAILED");
        }
    }


    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return injected ? 0 : 1;
}
