#pragma once

#include <string>

namespace le {

// Sink is opened next to the DLL so the log always travels with the build.
void logInit(const std::wstring& dir);
void logShutdown();
void logLine(const char* fmt, ...);

}
