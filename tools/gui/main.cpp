// LEFreecamGUI -- plain Win32 front end for the freecam.
//
// One window, two buttons: launch + inject, or inject into a game already running.
// Same flow as launch.ps1 -- start through Virtual Desktop when installed, wait for
// the engine log to confirm the OVR session came up, then inject LEFreecam.dll.

#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <iterator>
#include <string>
#include <vector>

namespace {

constexpr int kEditGame = 101;
constexpr int kEditDll = 102;
constexpr int kBtnLaunch = 103;
constexpr int kBtnInject = 104;
constexpr int kStatus = 105;
constexpr int kLogEdit = 106;
constexpr int kBtnBrowseGame = 107;
constexpr int kComboRuntime = 108;

// Virtual Desktop's streamer is the one runtime launcher that takes the game exe
// as an argument and hands it a headset over its own Oculus runtime.
constexpr const wchar_t* kVdStreamer =
    L"C:\\Program Files\\Virtual Desktop Streamer\\VirtualDesktop.Streamer.exe";

enum Runtime : int {
    kRuntimeVirtualDesktop = 0,
    kRuntimeDirect = 1,
};

constexpr UINT kMsgLog = WM_APP + 1;
constexpr UINT kMsgStatus = WM_APP + 2;
constexpr UINT kMsgDone = WM_APP + 3;

HWND g_log = nullptr;
HWND g_status = nullptr;
HWND g_btnLaunch = nullptr;
HWND g_btnInject = nullptr;
HFONT g_font = nullptr;

// ------------------------------------------------------------------ strings

std::wstring moduleDirectory()
{
    wchar_t buffer[MAX_PATH * 4] = {};
    const DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= static_cast<DWORD>(std::size(buffer))) {
        return {};
    }
    std::wstring full(buffer, length);
    const std::size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : full.substr(0, slash);
}

std::wstring directoryOf(const std::wstring& path)
{
    const std::size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : path.substr(0, slash);
}

std::wstring gameRootOf(const std::wstring& exePath)
{
    // <root>\bin\win7\loneecho.exe -> <root>
    return directoryOf(directoryOf(directoryOf(exePath)));
}

bool fileExists(const std::wstring& path)
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring trim(const std::wstring& text)
{
    const wchar_t* space = L" \t\r\n\"";
    const std::size_t first = text.find_first_not_of(space);
    if (first == std::wstring::npos) {
        return {};
    }
    const std::size_t last = text.find_last_not_of(space);
    return text.substr(first, last - first + 1);
}

std::wstring getText(HWND control)
{
    const int length = GetWindowTextLengthW(control);
    if (length <= 0) {
        return {};
    }
    std::wstring buffer(static_cast<std::size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(control, buffer.data(), length + 1);
    buffer.resize(static_cast<std::size_t>(copied));
    return buffer;
}

// ------------------------------------------------------------------ process

DWORD findProcess(const std::wstring& exeName)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);

    DWORD pid = 0;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, exeName.c_str()) == 0) {
                pid = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return pid;
}

bool inject(DWORD pid, const std::wstring& dllPath, std::wstring& detail)
{
    HANDLE process = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
            PROCESS_VM_WRITE | PROCESS_VM_READ,
        FALSE, pid);
    if (process == nullptr) {
        detail = L"OpenProcess failed: " + std::to_wstring(GetLastError());
        return false;
    }

    const std::size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (remote == nullptr) {
        detail = L"VirtualAllocEx failed: " + std::to_wstring(GetLastError());
        CloseHandle(process);
        return false;
    }

    if (!WriteProcessMemory(process, remote, dllPath.c_str(), bytes, nullptr)) {
        detail = L"WriteProcessMemory failed: " + std::to_wstring(GetLastError());
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        reinterpret_cast<void*>(GetProcAddress(kernel, "LoadLibraryW")));
    if (loadLibrary == nullptr) {
        detail = L"LoadLibraryW not found";
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, remote, 0, nullptr);
    if (thread == nullptr) {
        detail = L"CreateRemoteThread failed: " + std::to_wstring(GetLastError());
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
        detail = L"LoadLibraryW returned NULL inside the game";
        return false;
    }
    return true;
}

// -------------------------------------------------------------- engine log

std::vector<std::wstring> listLogs(const std::wstring& logDir)
{
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW((logDir + L"\\*.log").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return names;
    }
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            names.emplace_back(data.cFileName);
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return names;
}

std::wstring newestNewLog(const std::wstring& logDir, const std::vector<std::wstring>& baseline)
{
    std::wstring best;
    ULARGE_INTEGER bestTime{};
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW((logDir + L"\\*.log").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return best;
    }
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        const std::wstring name(data.cFileName);
        if (std::find(baseline.begin(), baseline.end(), name) != baseline.end()) {
            continue;
        }
        ULARGE_INTEGER writeTime{};
        writeTime.LowPart = data.ftLastWriteTime.dwLowDateTime;
        writeTime.HighPart = data.ftLastWriteTime.dwHighDateTime;
        if (best.empty() || writeTime.QuadPart > bestTime.QuadPart) {
            best = logDir + L"\\" + name;
            bestTime = writeTime;
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return best;
}

std::string readText(const std::wstring& path)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return {};
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > (16 << 20)) {
        CloseHandle(file);
        return {};
    }
    std::string text(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    const bool ok = ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &read, nullptr) != FALSE;
    CloseHandle(file);
    if (!ok) {
        return {};
    }
    text.resize(read);
    return text;
}

bool containsAny(const std::string& text, const char* const* needles, std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i) {
        if (text.find(needles[i]) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// -------------------------------------------------------------------- worker

struct Job {
    HWND hwnd;
    std::wstring gameExe;
    std::wstring dll;
    bool launch;
    int runtime;
};

void postLog(HWND hwnd, const std::wstring& line)
{
    auto* text = new std::wstring(line);
    if (!PostMessageW(hwnd, kMsgLog, 0, reinterpret_cast<LPARAM>(text))) {
        delete text;
    }
}

void postStatus(HWND hwnd, const std::wstring& line)
{
    auto* text = new std::wstring(line);
    if (!PostMessageW(hwnd, kMsgStatus, 0, reinterpret_cast<LPARAM>(text))) {
        delete text;
    }
}

bool startGame(const std::wstring& gameExe, int runtime, std::wstring& detail)
{
    const std::wstring gameDir = directoryOf(gameExe);

    if (runtime == kRuntimeVirtualDesktop) {
        if (!fileExists(kVdStreamer)) {
            detail = std::wstring(L"Virtual Desktop Streamer not found at ") + kVdStreamer;
            return false;
        }
        const std::wstring params = L"\"" + gameExe + L"\"";
        const HINSTANCE result = ShellExecuteW(nullptr, L"open", kVdStreamer, params.c_str(),
                                               gameDir.c_str(), SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(result) <= 32) {
            detail = L"could not start Virtual Desktop Streamer";
            return false;
        }
        detail = L"launched through Virtual Desktop";
        return true;
    }

    std::wstring command = L"\"" + gameExe + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(gameExe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        gameDir.c_str(), &startup, &info)) {
        detail = L"CreateProcess failed: " + std::to_wstring(GetLastError());
        return false;
    }
    CloseHandle(info.hThread);
    CloseHandle(info.hProcess);
    detail = L"launched directly";
    return true;
}

DWORD WINAPI workerProc(LPVOID param)
{
    Job* job = static_cast<Job*>(param);
    const HWND hwnd = job->hwnd;
    const std::wstring gameExe = job->gameExe;
    const std::wstring dll = job->dll;
    const bool launch = job->launch;
    const int runtime = job->runtime;
    delete job;

    const std::wstring exeName = L"loneecho.exe";

    if (launch) {
        const std::wstring logDir = gameRootOf(gameExe) + L"\\_local\\r14logs";
        DWORD pid = findProcess(exeName);
        // Fresh launch: only logs created after this point count. Already running:
        // leave the baseline empty so the current session's newest log is read.
        std::vector<std::wstring> baseline;
        if (pid == 0) {
            baseline = listLogs(logDir);
            postStatus(hwnd, L"Launching Lone Echo...");
            std::wstring detail;
            if (!startGame(gameExe, runtime, detail)) {
                postLog(hwnd, detail);
                postStatus(hwnd, L"Launch failed");
                PostMessageW(hwnd, kMsgDone, 0, 0);
                return 0;
            }
            postLog(hwnd, detail);

            const ULONGLONG deadline = GetTickCount64() + 90ull * 1000ull;
            while (pid == 0 && GetTickCount64() < deadline) {
                Sleep(500);
                pid = findProcess(exeName);
            }
            if (pid == 0) {
                postLog(hwnd, L"loneecho.exe never appeared -- is Virtual Desktop streaming?");
                postStatus(hwnd, L"Game did not start");
                PostMessageW(hwnd, kMsgDone, 0, 0);
                return 0;
            }
        } else {
            postLog(hwnd, L"Lone Echo already running (pid " + std::to_wstring(pid) + L")");
        }

        postStatus(hwnd, L"Waiting for VR session...");
        static const char* const kOk[] = {"Successfully initialized OVR session"};
        static const char* const kFail[] = {
            "Failed to initialize OVR library", "No HMD attached", "ovrError_NoHmd",
            "Failed to create OVR session", "Failed to initialize OVR"};

        bool live = false;
        bool failed = false;
        const ULONGLONG verdictDeadline = GetTickCount64() + 60ull * 1000ull;
        while (GetTickCount64() < verdictDeadline) {
            const std::wstring logFile = newestNewLog(logDir, baseline);
            if (!logFile.empty()) {
                const std::string text = readText(logFile);
                if (containsAny(text, kOk, std::size(kOk))) {
                    live = true;
                    break;
                }
                if (containsAny(text, kFail, std::size(kFail))) {
                    failed = true;
                    break;
                }
            }
            Sleep(400);
        }

        if (!live) {
            postLog(hwnd, failed ? L"engine log: the runtime did not hand over a headset"
                                 : L"engine log: no VR session verdict within 60 s");
            postStatus(hwnd, L"VR session not live");
            PostMessageW(hwnd, kMsgDone, 0, 0);
            return 0;
        }
        postLog(hwnd, L"VR session live");
    }

    // Wait for the process (game already running, or a beat after the verdict).
    DWORD pid = findProcess(exeName);
    const ULONGLONG processDeadline = GetTickCount64() + (launch ? 5000ull : 60000ull);
    while (pid == 0 && GetTickCount64() < processDeadline) {
        Sleep(500);
        pid = findProcess(exeName);
    }
    if (pid == 0) {
        postLog(hwnd, L"loneecho.exe is not running");
        postStatus(hwnd, L"Game not running");
        PostMessageW(hwnd, kMsgDone, 0, 0);
        return 0;
    }

    postStatus(hwnd, L"Injecting...");
    postLog(hwnd, L"injecting into pid " + std::to_wstring(pid));
    std::wstring detail;
    const bool ok = inject(pid, dll, detail);

    if (!ok) {
        postLog(hwnd, L"injection failed: " + detail);
        postStatus(hwnd, L"Injection failed");
        PostMessageW(hwnd, kMsgDone, 0, 0);
        return 0;
    }

    postLog(hwnd, L"injected");

    Sleep(1200);
    const std::wstring modLog = directoryOf(dll) + L"\\LEFreecam.log";
    if (fileExists(modLog)) {
        postLog(hwnd, L"LEFreecam.log written beside LEFreecam.dll");
    } else {
        postLog(hwnd, L"injected, but no LEFreecam.log yet (give it a second)");
    }

    postStatus(hwnd, L"Injected -- Insert toggles the freecam");
    PostMessageW(hwnd, kMsgDone, 1, 0);
    return 0;
}

// ---------------------------------------------------------------- UI helpers

void appendLog(const std::wstring& line)
{
    if (g_log == nullptr) {
        return;
    }
    SendMessageW(g_log, EM_SETREADONLY, FALSE, 0);
    const int length = GetWindowTextLengthW(g_log);
    SendMessageW(g_log, EM_SETSEL, static_cast<WPARAM>(length), static_cast<LPARAM>(length));
    const std::wstring text = line + L"\r\n";
    SendMessageW(g_log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(text.c_str()));
    SendMessageW(g_log, EM_SCROLLCARET, 0, 0);
    SendMessageW(g_log, EM_SETREADONLY, TRUE, 0);
}

void setBusy(bool busy)
{
    EnableWindow(g_btnLaunch, busy ? FALSE : TRUE);
    EnableWindow(g_btnInject, busy ? FALSE : TRUE);
}

int defaultRuntime()
{
    return fileExists(kVdStreamer) ? kRuntimeVirtualDesktop : kRuntimeDirect;
}

void browseForGame(HWND hwnd)
{
    wchar_t file[MAX_PATH * 4] = {};
    const std::wstring current = trim(getText(GetDlgItem(hwnd, kEditGame)));
    if (!current.empty()) {
        wcsncpy_s(file, current.c_str(), _TRUNCATE);
    }

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = L"Executable (*.exe)\0*.exe\0All files (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = static_cast<DWORD>(std::size(file));
    ofn.lpstrTitle = L"Pick loneecho.exe";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetOpenFileNameW(&ofn) != FALSE) {
        SetDlgItemTextW(hwnd, kEditGame, file);
    }
}

void startJob(HWND hwnd, bool launch)
{
    const std::wstring gameExe = trim(getText(GetDlgItem(hwnd, kEditGame)));
    const std::wstring dll = trim(getText(GetDlgItem(hwnd, kEditDll)));

    if (!fileExists(gameExe)) {
        appendLog(L"game exe not found: " + gameExe);
        SetWindowTextW(g_status, L"Game exe not found");
        return;
    }
    if (!fileExists(dll)) {
        appendLog(L"mod DLL not found: " + dll);
        SetWindowTextW(g_status, L"Mod DLL not found");
        return;
    }

    const LRESULT selection = SendMessageW(GetDlgItem(hwnd, kComboRuntime), CB_GETCURSEL, 0, 0);
    const int runtime = (selection == kRuntimeVirtualDesktop || selection == kRuntimeDirect)
                            ? static_cast<int>(selection)
                            : defaultRuntime();

    setBusy(true);
    auto* job = new Job{hwnd, gameExe, dll, launch, runtime};
    HANDLE thread = CreateThread(nullptr, 0, &workerProc, job, 0, nullptr);
    if (thread == nullptr) {
        delete job;
        setBusy(false);
        appendLog(L"could not start worker thread");
        SetWindowTextW(g_status, L"Thread failure");
        return;
    }
    CloseHandle(thread);
}

// ----------------------------------------------------------------- wndproc

LRESULT CALLBACK wndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_CREATE: {
        NONCLIENTMETRICSW metrics{};
        metrics.cbSize = sizeof(metrics);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
            g_font = CreateFontIndirectW(&metrics.lfMessageFont);
        }

        auto add = [&](const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle,
                       int x, int y, int w, int h, int id) {
            HWND control = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style, x, y,
                                           w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                           GetModuleHandleW(nullptr), nullptr);
            if (control != nullptr && g_font != nullptr) {
                SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
            }
            return control;
        };

        add(L"STATIC", L"Game exe:", SS_LEFT, 0, 12, 15, 72, 20, 0);
        add(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 0, 88, 12, 480, 24, kEditGame);
        add(L"BUTTON", L"...", BS_PUSHBUTTON | WS_TABSTOP, 0, 574, 12, 34, 24, kBtnBrowseGame);
        add(L"STATIC", L"VR runtime:", SS_LEFT, 0, 12, 46, 72, 20, 0);
        add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 88, 43, 520, 120,
            kComboRuntime);
        add(L"STATIC", L"Mod DLL:", SS_LEFT, 0, 12, 77, 72, 20, 0);
        add(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 0, 88, 74, 520, 24, kEditDll);
        g_btnLaunch = add(L"BUTTON", L"Launch + Inject", BS_PUSHBUTTON | WS_TABSTOP, 0, 12, 110, 180,
                          34, kBtnLaunch);
        g_btnInject = add(L"BUTTON", L"Inject into running game", BS_PUSHBUTTON | WS_TABSTOP, 0,
                          204, 110, 200, 34, kBtnInject);
        g_status = add(L"STATIC", L"Ready", SS_LEFT, 0, 12, 156, 596, 20, kStatus);
        g_log = add(L"EDIT", L"", WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
                    WS_EX_CLIENTEDGE, 12, 182, 596, 264, kLogEdit);

        HWND runtimeBox = GetDlgItem(hwnd, kComboRuntime);
        SendMessageW(runtimeBox, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(L"Virtual Desktop (streamer)"));
        SendMessageW(runtimeBox, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(L"Direct (Meta / Oculus default)"));
        SendMessageW(runtimeBox, CB_SETCURSEL, static_cast<WPARAM>(defaultRuntime()), 0);

        const std::wstring dir = moduleDirectory();
        const std::wstring dll = dir + L"\\LEFreecam.dll";
        std::wstring game = L"C:\\Games\\Lone Echo\\bin\\win7\\loneecho.exe";
        if (!fileExists(game)) {
            game.clear();
        }
        SetDlgItemTextW(hwnd, kEditGame, game.c_str());
        SetDlgItemTextW(hwnd, kEditDll, dll.c_str());
        return 0;
    }

    case WM_COMMAND: {
        const int id = LOWORD(wparam);
        if (id == kBtnLaunch && HIWORD(wparam) == BN_CLICKED) {
            startJob(hwnd, true);
        } else if (id == kBtnInject && HIWORD(wparam) == BN_CLICKED) {
            startJob(hwnd, false);
        } else if (id == kBtnBrowseGame && HIWORD(wparam) == BN_CLICKED) {
            browseForGame(hwnd);
        }
        return 0;
    }

    case kMsgLog: {
        auto* text = reinterpret_cast<std::wstring*>(lparam);
        if (text != nullptr) {
            appendLog(*text);
            delete text;
        }
        return 0;
    }

    case kMsgStatus: {
        auto* text = reinterpret_cast<std::wstring*>(lparam);
        if (text != nullptr) {
            SetWindowTextW(g_status, text->c_str());
            delete text;
        }
        return 0;
    }

    case kMsgDone:
        setBusy(false);
        return 0;

    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wparam);
        if (reinterpret_cast<HWND>(lparam) == g_log) {
            SetBkColor(dc, GetSysColor(COLOR_WINDOW));
            return reinterpret_cast<LRESULT>(GetStockObject(WHITE_BRUSH));
        }
        SetBkColor(dc, GetSysColor(COLOR_BTNFACE));
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
    }

    case WM_DESTROY:
        if (g_font != nullptr) {
            DeleteObject(g_font);
            g_font = nullptr;
        }
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand)
{
    const wchar_t* className = L"LEFreecamGuiWindow";
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = &wndProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    windowClass.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    windowClass.lpszClassName = className;
    if (RegisterClassExW(&windowClass) == 0) {
        return 1;
    }

    RECT rect{0, 0, 620, 458};
    AdjustWindowRectEx(&rect, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0);

    HWND window = CreateWindowExW(
        0, className, L"LEFreecam", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
        nullptr, nullptr, instance, nullptr);
    if (window == nullptr) {
        return 1;
    }

    ShowWindow(window, showCommand);
    UpdateWindow(window);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}
