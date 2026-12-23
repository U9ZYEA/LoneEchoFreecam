cmake_minimum_required(VERSION 3.20)
project(LoneEchoFreecam LANGUAGES CXX)

if(NOT MSVC)
    message(FATAL_ERROR "LEFreecam targets MSVC x64. Windows-only, x64-only.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_library(LEFreecam SHARED
    src/dllmain.cpp
    src/log.cpp
    src/config.cpp
    src/freecam.cpp
    src/hook.cpp
    src/ovrhook.cpp
    src/osd.cpp
)

target_compile_definitions(LEFreecam PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

target_compile_options(LEFreecam PRIVATE
    /W4
    /permissive-
    /EHsc
    /MP
    $<$<CONFIG:Release>:/O2>
)

target_link_libraries(LEFreecam PRIVATE user32 gdi32)

set_target_properties(LEFreecam PROPERTIES
    PREFIX ""
    OUTPUT_NAME "LEFreecam"
)

add_executable(LEFreecamInject tools/inject/main.cpp)

target_compile_definitions(LEFreecamInject PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

target_compile_options(LEFreecamInject PRIVATE
    /W4
    /permissive-
    /EHsc
    $<$<CONFIG:Release>:/O2>
)

set_target_properties(LEFreecamInject PROPERTIES
    OUTPUT_NAME "LEFreecamInject"
)

# Plain Win32 front end: launch + inject, or inject into a game already running.
add_executable(LEFreecamGUI WIN32 tools/gui/main.cpp)

target_compile_definitions(LEFreecamGUI PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

target_compile_options(LEFreecamGUI PRIVATE
    /W4
    /permissive-
    /EHsc
    $<$<CONFIG:Release>:/O2>
)

target_link_libraries(LEFreecamGUI PRIVATE user32 gdi32 shell32 comdlg32)

set_target_properties(LEFreecamGUI PROPERTIES
    OUTPUT_NAME "LEFreecamGUI"
)

add_executable(LEFreecamSelftest tests/selftest.cpp src/hook.cpp src/log.cpp)

target_include_directories(LEFreecamSelftest PRIVATE src)
target_compile_definitions(LEFreecamSelftest PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

target_compile_options(LEFreecamSelftest PRIVATE
    /W4
    /permissive-
    /EHsc
    $<$<CONFIG:Release>:/O2>
)

# Fake Oculus runtime + integration harness. The DLL must land next to the game
# exe under the exact name the real runtime uses, or the freecam will not find it.
add_library(FakeOvr SHARED tests/fakeovr/fakeovr.cpp)
target_include_directories(FakeOvr PRIVATE tests/fakeovr)
target_compile_definitions(FakeOvr PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(FakeOvr PRIVATE /W4 /permissive- /EHsc)
set_target_properties(FakeOvr PROPERTIES PREFIX "" OUTPUT_NAME "LibOVRRT64_1")

add_executable(FakeGame tests/fakegame/main.cpp)
target_include_directories(FakeGame PRIVATE tests/fakeovr)
target_compile_definitions(FakeGame PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(FakeGame PRIVATE /W4 /permissive- /EHsc)
add_dependencies(FakeGame FakeOvr LEFreecam)

# Runs the shipping detour engine across the prologue of the ovr_GetTrackingState
# export that is actually installed on this machine. Needs no headset.
add_executable(LEFreecamRealRuntime tests/realruntime/main.cpp src/hook.cpp src/log.cpp)
target_include_directories(LEFreecamRealRuntime PRIVATE src)
target_compile_definitions(LEFreecamRealRuntime PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(LEFreecamRealRuntime PRIVATE /W4 /permissive- /EHsc)

# The null HMD: a whole Oculus runtime that reports a Rift and mirrors the left eye
# to a desktop window, so the game boots with no headset and no Meta client. The
# freecam lives inside it -- it already owns the pose the engine reads, so no detour
# of the engine or the runtime is needed at all.
add_library(NullHmd SHARED
    nullhmd/nullovr.cpp
    nullhmd/nullovr.def
    src/freecam.cpp
    src/config.cpp
    src/log.cpp
    src/osd.cpp
)
target_include_directories(NullHmd PRIVATE vendor/oculus src)
target_compile_definitions(NullHmd PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(NullHmd PRIVATE /W4 /permissive- /EHsc $<$<CONFIG:Release>:/O2>)
target_link_libraries(NullHmd PRIVATE d3d11 dxgi user32 gdi32)
set_target_properties(NullHmd PROPERTIES
    PREFIX ""
    OUTPUT_NAME "LENullOvr"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# Injected into the suspended game process before it runs, so the engine's Oculus
# runtime load lands on the null HMD instead of the installed runtime.
add_library(LEOvrRedirect SHARED tools/redirect/redirect.cpp src/hook.cpp src/log.cpp)
target_include_directories(LEOvrRedirect PRIVATE src)
target_link_libraries(LEOvrRedirect PRIVATE psapi)
target_compile_definitions(LEOvrRedirect PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(LEOvrRedirect PRIVATE /W4 /permissive- /EHsc $<$<CONFIG:Release>:/O2>)
set_target_properties(LEOvrRedirect PROPERTIES
    PREFIX ""
    OUTPUT_NAME "LEOvrRedirect"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# Names the frames in a BugSplat dump: no debugger on this machine, so DbgHelp is
# driven over the dump's captured memory instead of a live process.
add_executable(LEUnwind tools/unwind/main.cpp)
target_compile_definitions(LEUnwind PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(LEUnwind PRIVATE /W4 /permissive- /EHsc $<$<CONFIG:Release>:/O2>)
target_link_libraries(LEUnwind PRIVATE dbghelp)

# Same injection, but owning the process' single debugger slot so the first-chance
# fault is seen before the engine's crash helper can hide it.
add_executable(LEDebugLaunch tools/dbglaunch/main.cpp)
target_compile_definitions(LEDebugLaunch PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(LEDebugLaunch PRIVATE /W4 /permissive- /EHsc $<$<CONFIG:Release>:/O2>)
target_link_libraries(LEDebugLaunch PRIVATE dbghelp psapi)

# Starts the game suspended, injects the redirect, resumes. Nothing on disk is changed.
add_executable(LEEarlyLaunch tools/earlylaunch/main.cpp)
target_compile_definitions(LEEarlyLaunch PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(LEEarlyLaunch PRIVATE /W4 /permissive- /EHsc $<$<CONFIG:Release>:/O2>)

# Drop both artefacts side by side so the injector finds the DLL with a
# relative path.
set_target_properties(LEFreecam LEFreecamInject LEFreecamGUI LEFreecamSelftest FakeOvr FakeGame LEFreecamRealRuntime LEEarlyLaunch LEUnwind PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
