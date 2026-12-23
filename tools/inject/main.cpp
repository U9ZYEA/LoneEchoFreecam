// LEFreecamInject -- waits for the game, then loads the DLL into it.
//
//   LEFreecamInject.exe LoneEcho.exe "C:\path\to\LEFreecam.dll"
//
// Launch the game from the Oculus library first, then run this. It polls for the
// process, injects once, and exits.

#include <windows.h>
#include <tlhelp32.h>

#include <cstdio>
#include <iterator>
#include <string>

namespace {

DWORD findProcess(const std::wstring& exeName)
{
    for (;;) {
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot == INVALID_HANDLE_VALUE) {
            return 0;
        }

        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);

        if (Process32FirstW(snapshot, &entry)) {
            do {
                if (_wcsicmp(entry.szExeFile, exeName.c_str()) == 0) {
                    const DWORD pid = entry.th32ProcessID;
                    CloseHandle(snapshot);
                    return pid;
                }
            } while (Process32NextW(snapshot, &entry));
        }

        CloseHandle(snapshot);
        Sleep(500);
    }
}

bool inject(DWORD pid, const std::wstring& dllPath)
{
    HANDLE process = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
            PROCESS_VM_WRITE | PROCESS_VM_READ,
        FALSE, pid);
    if (process == nullptr) {
        std::wprintf(L"OpenProcess failed: %lu\n", GetLastError());
        return false;
    }

    const std::size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (remote == nullptr) {
        std::wprintf(L"VirtualAllocEx failed: %lu\n", GetLastError());
        CloseHandle(process);
        return false;
    }

    if (!WriteProcessMemory(process, remote, dllPath.c_str(), bytes, nullptr)) {
        std::wprintf(L"WriteProcessMemory failed: %lu\n", GetLastError());
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        GetProcAddress(kernel, "LoadLibraryW"));
    if (loadLibrary == nullptr) {
        std::wprintf(L"LoadLibraryW not found\n");
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, remote, 0, nullptr);
    if (thread == nullptr) {
        std::wprintf(L"CreateRemoteThread failed: %lu\n", GetLastError());
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    WaitForSingleObject(thread, 10000);
    DWORD exitCode = 0;
    GetExitCodeThread(thread, &exitCode);

    CloseHandle(thread);
    VirtualFreeEx(process, remote, 0, MEM_RELEASE);
    CloseHandle(process);

    if (exitCode == 0) {
        std::wprintf(L"LoadLibraryW returned NULL inside the game, nothing loaded\n");
        return false;
    }
    std::wprintf(L"injected into pid %lu\n", pid);
    return true;
}

}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 3) {
        std::wprintf(L"usage: LEFreecamInject.exe <exe-name> <dll-path>\n");
        std::wprintf(L"  e.g. LEFreecamInject.exe LoneEcho.exe .\\LEFreecam.dll\n");
        return 1;
    }

    const std::wstring exeName = argv[1];

    wchar_t resolved[MAX_PATH * 4] = {};
    const DWORD length = GetFullPathNameW(argv[2], static_cast<DWORD>(std::size(resolved)), resolved, nullptr);
    if (length == 0 || length >= std::size(resolved)) {
        std::wprintf(L"cannot resolve %ls\n", argv[2]);
        return 1;
    }
    if (GetFileAttributesW(resolved) == INVALID_FILE_ATTRIBUTES) {
        std::wprintf(L"%ls does not exist\n", resolved);
        return 1;
    }

    std::wprintf(L"waiting for %ls ...\n", exeName.c_str());
    const DWORD pid = findProcess(exeName);
    if (pid == 0) {
        std::wprintf(L"could not enumerate processes\n");
        return 1;
    }
    std::wprintf(L"found pid %lu\n", pid);

    return inject(pid, resolved) ? 0 : 1;
}
