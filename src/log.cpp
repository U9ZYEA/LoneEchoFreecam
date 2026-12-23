#include "log.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>

namespace le {
namespace {

std::mutex  g_mutex;
std::ofstream g_sink;
bool        g_ready = false;

// The redirect and the null runtime both link this file, and they live in the same
// directory. A fixed name means the second one to open truncates the first one's
// evidence mid-run, so each module logs under its own name: LEOvrRedirect.log,
// LENullOvr.log. The DLL is found from this function's own address.
std::wstring logFileName()
{
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&logInit), &self) == FALSE ||
        self == nullptr) {
        return L"LEFreecam.log";
    }

    wchar_t path[MAX_PATH * 2]{};
    const DWORD length = GetModuleFileNameW(self, path, static_cast<DWORD>(std::size(path)));
    if (length == 0 || length >= std::size(path)) {
        return L"LEFreecam.log";
    }

    const std::wstring full(path, length);
    const std::size_t slash = full.find_last_of(L"\\/");
    const std::size_t start = slash == std::wstring::npos ? 0 : slash + 1;
    const std::size_t dot = full.find_last_of(L'.');
    const std::size_t end = (dot == std::wstring::npos || dot < start) ? full.size() : dot;
    return full.substr(start, end - start) + L".log";
}

}

void logInit(const std::wstring& dir)
{
    std::lock_guard<std::mutex> guard(g_mutex);
    if (g_ready) {
        return;
    }
    std::wstring path = dir;
    if (!path.empty() && path.back() != L'\\') {
        path.push_back(L'\\');
    }
    path += logFileName();

    // Truncate per run: a stale log is worse than no log when chasing a hook.
    g_sink.open(path, std::ios::out | std::ios::trunc);
    g_ready = g_sink.is_open();
}

void logShutdown()
{
    std::lock_guard<std::mutex> guard(g_mutex);
    if (g_sink.is_open()) {
        g_sink.flush();
        g_sink.close();
    }
    g_ready = false;
}

void logLine(const char* fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) {
        return;
    }

    std::lock_guard<std::mutex> guard(g_mutex);
    if (!g_ready) {
        return;
    }
    g_sink << buf << '\n';
    g_sink.flush();
}

}
