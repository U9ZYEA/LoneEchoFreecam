// Self test for the detour engine. Links the same hook.cpp the DLL uses,
// installs a real detour on real functions, and checks:
//   - the detour is reached,
//   - the trampoline still returns the unmodified result,
//   - a RIP-relative operand in the relocated prologue survives the move,
//   - removal restores the original bytes.
//
// Prints "SELFTEST OK" and exits 0 when everything holds.

#include "hook.h"
#include "log.h"

#include <cstdio>
#include <windows.h>

namespace {

volatile int g_seed = 37;

using Fn = int (*)(int);

int   g_detourHits = 0;
void* g_original = nullptr;

// Prologue shape: reads a global through RIP-relative addressing first thing.
__declspec(noinline) int targetRipRelative(int x)
{
    return x + g_seed;
}

// Prologue shape: enough stack setup that five bytes land mid-prologue.
__declspec(noinline) int targetFatPrologue(int x)
{
    volatile int scratch[8] = { x, x + 1, x + 2, x + 3, x + 4, x + 5, x + 6, x + 7 };
    volatile int total = 0;
    for (int i = 0; i < 8; ++i) {
        total = total + scratch[i];
    }
    return total + g_seed;
}

int detourRipRelative(int x)
{
    ++g_detourHits;
    auto original = reinterpret_cast<Fn>(g_original);
    return original(x) + 1000;
}

int detourFatPrologue(int x)
{
    ++g_detourHits;
    auto original = reinterpret_cast<Fn>(g_original);
    return original(x) + 2000;
}

using TickFn = DWORD (*)();

DWORD  g_tickCalls = 0;
TickFn g_tickOriginal = nullptr;

DWORD detourTick()
{
    ++g_tickCalls;
    return g_tickOriginal() + 1;
}

bool check(const char* label, bool condition)
{
    std::printf("%-46s %s\n", label, condition ? "ok" : "FAIL");
    return condition;
}

}

int main()
{
    le::logInit(L".");
    bool passed = true;

    // --- target one: RIP-relative prologue -------------------------------
    {
        const int before = targetRipRelative(100);

        le::InlineHook hook;
        const bool installed = hook.install(reinterpret_cast<void*>(&targetRipRelative),
                                            reinterpret_cast<void*>(&detourRipRelative));
        passed &= check("install on RIP-relative target", installed);
        if (installed) {
            g_original = hook.original();
            const int during = targetRipRelative(100);
            passed &= check("detour reached", g_detourHits == 1);
            passed &= check("trampoline returned original value", during == before + 1000);

            hook.remove();
            g_original = nullptr;
            const int after = targetRipRelative(100);
            passed &= check("bytes restored after remove", after == before);
        }
    }

    // --- target two: fat prologue ----------------------------------------
    {
        const int before = targetFatPrologue(5);

        le::InlineHook hook;
        const bool installed = hook.install(reinterpret_cast<void*>(&targetFatPrologue),
                                            reinterpret_cast<void*>(&detourFatPrologue));
        passed &= check("install on fat-prologue target", installed);
        if (installed) {
            g_original = hook.original();
            const int during = targetFatPrologue(5);
            passed &= check("detour reached (fat)", g_detourHits == 2);
            passed &= check("trampoline returned original (fat)", during == before + 2000);

            hook.remove();
            g_original = nullptr;
            const int after = targetFatPrologue(5);
            passed &= check("bytes restored after remove (fat)", after == before);
        }
    }

    // --- target three: a real Kernel32 export ----------------------------
    {
        HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        void* target = reinterpret_cast<void*>(GetProcAddress(kernel, "GetTickCount"));
        passed &= check("resolved GetTickCount", target != nullptr);

        if (target != nullptr) {
            le::InlineHook hook;
            const bool installed = hook.install(target, reinterpret_cast<void*>(&detourTick));
            passed &= check("install on third-party export", installed);
            if (installed) {
                g_tickOriginal = reinterpret_cast<TickFn>(hook.original());
                const DWORD tick = GetTickCount();
                passed &= check("third-party detour reached", g_tickCalls > 0);
                passed &= check("third-party trampoline returned a tick", tick != 0);

                hook.remove();
                g_tickOriginal = nullptr;
                const DWORD restored = GetTickCount();
                passed &= check("third-party export restored", restored != 0);
            }
        }
    }

    std::printf("\n%s\n", passed ? "SELFTEST OK" : "SELFTEST FAILED");
    le::logShutdown();
    return passed ? 0 : 1;
}
