#include "hook.h"

#include "log.h"

#include <windows.h>

#include <cstring>

namespace le {
namespace {

constexpr std::size_t kPatchLen = 5;     // E9 rel32
constexpr std::size_t kMaxInsnLen = 15;

struct Insn {
    std::size_t len = 0;
    bool        ripRel = false;
    std::size_t dispOff = 0;
    bool        rel32 = false;
    std::size_t relOff = 0;
    bool        rel8 = false;
};

// Length of exactly one x86-64 instruction. The subset below is what compilers
// emit in a function prologue; anything outside it returns false so the caller
// can refuse the hook instead of patching through the middle of an opcode.
bool decodeOne(const std::uint8_t* code, std::size_t max, Insn& out)
{
    out = Insn{};

    std::size_t i = 0;
    bool p66 = false;
    bool p67 = false;
    bool rexW = false;

    for (;;) {
        if (i >= max) {
            return false;
        }
        const std::uint8_t b = code[i];
        if (b == 0x66) { p66 = true; ++i; continue; }
        if (b == 0x67) { p67 = true; ++i; continue; }
        if (b == 0xF0 || b == 0xF2 || b == 0xF3 ||
            b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26 ||
            b == 0x64 || b == 0x65) { ++i; continue; }
        break;
    }
    if (i >= max) {
        return false;
    }

    std::uint8_t op = code[i];
    if (op >= 0x40 && op <= 0x4F) {
        rexW = (op & 0x08) != 0;
        ++i;
        if (i >= max) {
            return false;
        }
        op = code[i];
    }
    ++i;

    if (op == 0x62 || op == 0xC4 || op == 0xC5) {
        return false;                       // EVEX / VEX: no reason to meet one here
    }

    bool modrm = false;
    bool modrmImmByReg = false;             // F6/F7: immediate only for /0 and /1
    int  immFixed = -1;                     // -1 = none
    bool immOpsize = false;
    bool immAddress = false;

    bool        sawRipRel = false;
    std::size_t sawDispOff = 0;

    auto walkModrm = [&](int* regOut) -> bool {
        if (i >= max) {
            return false;
        }
        const std::uint8_t m = code[i++];
        const std::uint8_t mod = static_cast<std::uint8_t>(m >> 6);
        const std::uint8_t reg = static_cast<std::uint8_t>((m >> 3) & 0x07);
        const std::uint8_t rm = static_cast<std::uint8_t>(m & 0x07);
        if (regOut != nullptr) {
            *regOut = reg;
        }
        if (mod == 3) {
            return true;
        }
        if (rm == 4) {
            if (i >= max) {
                return false;
            }
            const std::uint8_t sib = code[i++];
            if (mod == 0 && (sib & 0x07) == 5) {
                if (i + 4 > max) {
                    return false;
                }
                i += 4;
            }
        } else if (rm == 5 && mod == 0) {
            if (i + 4 > max) {
                return false;
            }
            if (!p67) {
                sawRipRel = true;
                sawDispOff = i;
            }
            i += 4;
            return true;
        }
        if (mod == 1) {
            if (i + 1 > max) {
                return false;
            }
            i += 1;
        } else if (mod == 2) {
            if (i + 4 > max) {
                return false;
            }
            i += 4;
        }
        return true;
    };

    if (op == 0x0F) {
        if (i >= max) {
            return false;
        }
        const std::uint8_t op2 = code[i++];
        if (op2 == 0x38) {
            if (i >= max) {
                return false;
            }
            ++i;
            modrm = true;
        } else if (op2 == 0x3A) {
            if (i >= max) {
                return false;
            }
            ++i;
            modrm = true;
            immFixed = 1;
        } else if (op2 >= 0x80 && op2 <= 0x8F) {
            if (i + 4 > max) {
                return false;
            }
            out.rel32 = true;
            out.relOff = i;
            i += 4;
        } else if (op2 == 0x05 || op2 == 0x06 || op2 == 0x07 || op2 == 0x08 ||
                   op2 == 0x09 || op2 == 0x0B || op2 == 0x0E ||
                   op2 == 0x30 || op2 == 0x31 || op2 == 0x32 || op2 == 0x33 ||
                   op2 == 0x34 || op2 == 0x35 || op2 == 0x37 || op2 == 0x77 ||
                   op2 == 0xA0 || op2 == 0xA1 || op2 == 0xA2 ||
                   op2 == 0xA8 || op2 == 0xA9 || op2 == 0xAA) {
            // no operands
        } else if (op2 == 0x70 || op2 == 0x71 || op2 == 0x72 || op2 == 0x73 ||
                   op2 == 0xA4 || op2 == 0xAC || op2 == 0xBA || op2 == 0xC2 ||
                   op2 == 0xC4 || op2 == 0xC5 || op2 == 0xC6) {
            modrm = true;
            immFixed = 1;
        } else {
            modrm = true;
        }
    } else if (op <= 0x3F) {
        const std::uint8_t lo = static_cast<std::uint8_t>(op & 0x07);
        if (lo <= 3) {
            modrm = true;
        } else if (lo == 4) {
            immFixed = 1;
        } else if (lo == 5) {
            immOpsize = true;
        } else {
            return false;                   // 06/07/0E/... illegal in 64-bit
        }
    } else if (op >= 0x50 && op <= 0x5F) {
        // push / pop
    } else if (op == 0x63) {
        modrm = true;
    } else if (op == 0x68) {
        immFixed = 4;
    } else if (op == 0x69) {
        modrm = true;
        immOpsize = true;
    } else if (op == 0x6A) {
        immFixed = 1;
    } else if (op == 0x6B) {
        modrm = true;
        immFixed = 1;
    } else if (op >= 0x6C && op <= 0x6F) {
        // ins / outs
    } else if (op >= 0x70 && op <= 0x7F) {
        if (i + 1 > max) {
            return false;
        }
        out.rel8 = true;
        i += 1;
    } else if (op == 0x80) {
        modrm = true;
        immFixed = 1;
    } else if (op == 0x81) {
        modrm = true;
        immOpsize = true;
    } else if (op == 0x82) {
        return false;
    } else if (op == 0x83) {
        modrm = true;
        immFixed = 1;
    } else if (op >= 0x84 && op <= 0x8F) {
        modrm = true;
    } else if (op >= 0x90 && op <= 0x9F) {
        // xchg / cwde / cdqe / cwd / lahf / sahf
    } else if (op >= 0xA0 && op <= 0xA3) {
        immAddress = true;
    } else if (op >= 0xA4 && op <= 0xA7) {
        // movs / cmps
    } else if (op == 0xA8) {
        immFixed = 1;
    } else if (op == 0xA9) {
        immOpsize = true;
    } else if (op >= 0xAA && op <= 0xAF) {
        // stos / lods / scas
    } else if (op >= 0xB0 && op <= 0xB7) {
        immFixed = 1;
    } else if (op >= 0xB8 && op <= 0xBF) {
        immFixed = rexW ? 8 : (p66 ? 2 : 4);
    } else if (op == 0xC0 || op == 0xC1) {
        modrm = true;
        immFixed = 1;
    } else if (op == 0xC2) {
        immFixed = 2;
    } else if (op == 0xC3) {
        // ret
    } else if (op == 0xC6) {
        modrm = true;
        immFixed = 1;
    } else if (op == 0xC7) {
        modrm = true;
        immOpsize = true;
    } else if (op == 0xC8) {
        immFixed = 3;                       // enter imm16, imm8
    } else if (op == 0xC9) {
        // leave
    } else if (op == 0xCA) {
        immFixed = 2;
    } else if (op == 0xCB) {
        // retf
    } else if (op == 0xCC) {
        // int3
    } else if (op == 0xCD) {
        immFixed = 1;
    } else if (op == 0xCE || op == 0xCF) {
        return false;
    } else if (op >= 0xD0 && op <= 0xD3) {
        modrm = true;
    } else if (op >= 0xD4 && op <= 0xD6) {
        return false;
    } else if (op == 0xD7) {
        // xlat
    } else if (op >= 0xD8 && op <= 0xDF) {
        modrm = true;
    } else if (op >= 0xE0 && op <= 0xE3) {
        if (i + 1 > max) {
            return false;
        }
        out.rel8 = true;
        i += 1;
    } else if (op == 0xE4 || op == 0xE5 || op == 0xE6 || op == 0xE7) {
        immFixed = 1;
    } else if (op == 0xE8 || op == 0xE9) {
        if (i + 4 > max) {
            return false;
        }
        out.rel32 = true;
        out.relOff = i;
        i += 4;
    } else if (op == 0xEA) {
        return false;
    } else if (op == 0xEB) {
        if (i + 1 > max) {
            return false;
        }
        out.rel8 = true;
        i += 1;
    } else if (op >= 0xEC && op <= 0xEF) {
        // in / out dx
    } else if (op == 0xF1 || op == 0xF4 || op == 0xF5) {
        // int1 / hlt / cmc
    } else if (op == 0xF6 || op == 0xF7) {
        modrm = true;
        modrmImmByReg = true;
        if (op == 0xF6) {
            immFixed = 1;
        } else {
            immOpsize = true;
        }
    } else if (op >= 0xF8 && op <= 0xFD) {
        // clc / stc / cli / sti / cld / std
    } else if (op == 0xFE || op == 0xFF) {
        modrm = true;
    } else {
        return false;
    }

    if (modrm) {
        int reg = -1;
        if (!walkModrm(&reg)) {
            return false;
        }
        if (modrmImmByReg && reg > 1) {
            immFixed = -1;
            immOpsize = false;
        }
    }

    if (immAddress) {
        const std::size_t n = p67 ? 4 : 8;
        if (i + n > max) {
            return false;
        }
        i += n;
    }
    if (immFixed > 0) {
        const std::size_t n = static_cast<std::size_t>(immFixed);
        if (i + n > max) {
            return false;
        }
        i += n;
    }
    if (immOpsize) {
        const std::size_t n = rexW ? 4 : (p66 ? 2 : 4);
        if (i + n > max) {
            return false;
        }
        i += n;
    }

    if (i == 0 || i > kMaxInsnLen) {
        return false;
    }

    out.len = i;
    out.ripRel = sawRipRel;
    out.dispOff = sawDispOff;
    return true;
}

// A gateway and a trampoline both have to sit within +-2 GB of the target so the
// patched E9 and the relocated RIP-relative operands stay in range.
std::uint8_t* allocateNear(void* target, std::size_t size)
{
    constexpr std::uintptr_t kGran = 0x10000;
    constexpr std::uintptr_t kReach = 0x7FFF0000;

    const std::uintptr_t t = reinterpret_cast<std::uintptr_t>(target);
    const std::uintptr_t base = t & ~(kGran - 1);

    for (std::uintptr_t a = base; a > kGran && (t - a) < kReach; a -= kGran) {
        void* p = VirtualAlloc(reinterpret_cast<void*>(a), size,
                               MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (p != nullptr) {
            return static_cast<std::uint8_t*>(p);
        }
    }
    for (std::uintptr_t a = base + kGran; (a - t) < kReach; a += kGran) {
        void* p = VirtualAlloc(reinterpret_cast<void*>(a), size,
                               MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (p != nullptr) {
            return static_cast<std::uint8_t*>(p);
        }
    }
    return nullptr;
}

void writeAbsJump(std::uint8_t* at, const void* destination)
{
    at[0] = 0xFF;
    at[1] = 0x25;
    at[2] = 0x00;
    at[3] = 0x00;
    at[4] = 0x00;
    at[5] = 0x00;
    const std::uint64_t address = reinterpret_cast<std::uint64_t>(destination);
    std::memcpy(at + 6, &address, sizeof(address));
}

}

InlineHook::~InlineHook()
{
    remove();
}

bool InlineHook::install(void* target, void* detour)
{
    if (m_installed || target == nullptr || detour == nullptr) {
        return false;
    }

    auto* t = static_cast<std::uint8_t*>(target);

    Insn insns[8];
    std::size_t count = 0;
    std::size_t total = 0;
    while (total < kPatchLen) {
        if (count >= 8) {
            return false;
        }
        if (!decodeOne(t + total, kMaxInsnLen, insns[count])) {
            logLine("[hook] length decoder refused at +%zu", total);
            return false;
        }
        if (insns[count].rel8) {
            logLine("[hook] short branch inside prologue at +%zu", total);
            return false;
        }
        total += insns[count].len;
        ++count;
    }
    if (total > sizeof(m_saved)) {
        return false;
    }

    std::uint8_t* block = allocateNear(t, 0x1000);
    if (block == nullptr) {
        logLine("[hook] no code cave within 2 GB of %p", static_cast<void*>(t));
        return false;
    }

    writeAbsJump(block, detour);

    std::uint8_t* tramp = block + 16;
    const std::int64_t delta =
        static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(t)) -
        static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(tramp));

    std::size_t src = 0;
    std::size_t dst = 0;
    for (std::size_t k = 0; k < count; ++k) {
        std::memcpy(tramp + dst, t + src, insns[k].len);

        if (insns[k].ripRel) {
            std::int32_t disp = 0;
            std::memcpy(&disp, tramp + dst + insns[k].dispOff, sizeof(disp));
            const std::int64_t fixed = static_cast<std::int64_t>(disp) + delta;
            if (fixed < INT32_MIN || fixed > INT32_MAX) {
                VirtualFree(block, 0, MEM_RELEASE);
                logLine("[hook] relocated displacement out of range");
                return false;
            }
            const std::int32_t narrowed = static_cast<std::int32_t>(fixed);
            std::memcpy(tramp + dst + insns[k].dispOff, &narrowed, sizeof(narrowed));
        }
        if (insns[k].rel32) {
            std::int32_t disp = 0;
            std::memcpy(&disp, tramp + dst + insns[k].relOff, sizeof(disp));
            const std::int64_t fixed = static_cast<std::int64_t>(disp) + delta;
            if (fixed < INT32_MIN || fixed > INT32_MAX) {
                VirtualFree(block, 0, MEM_RELEASE);
                logLine("[hook] relocated branch out of range");
                return false;
            }
            const std::int32_t narrowed = static_cast<std::int32_t>(fixed);
            std::memcpy(tramp + dst + insns[k].relOff, &narrowed, sizeof(narrowed));
        }

        src += insns[k].len;
        dst += insns[k].len;
    }

    writeAbsJump(tramp + dst, t + total);
    dst += 14;

    DWORD oldProtect = 0;
    if (!VirtualProtect(t, total, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        VirtualFree(block, 0, MEM_RELEASE);
        logLine("[hook] VirtualProtect failed on %p", static_cast<void*>(t));
        return false;
    }

    std::memcpy(m_saved, t, total);
    m_savedLen = total;

    const std::int64_t relative =
        static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(block)) -
        static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(t) + 5);
    if (relative < INT32_MIN || relative > INT32_MAX) {
        VirtualProtect(t, total, oldProtect, &oldProtect);
        VirtualFree(block, 0, MEM_RELEASE);
        logLine("[hook] gateway out of relative range");
        return false;
    }
    const std::int32_t relative32 = static_cast<std::int32_t>(relative);

    t[0] = 0xE9;
    std::memcpy(t + 1, &relative32, sizeof(relative32));
    for (std::size_t k = kPatchLen; k < total; ++k) {
        t[k] = 0x90;
    }

    DWORD ignored = 0;
    VirtualProtect(t, total, oldProtect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), t, total);
    FlushInstructionCache(GetCurrentProcess(), block, 16 + dst);

    m_target = t;
    m_block = block;
    m_trampoline = tramp;
    m_installed = true;

    logLine("[hook] installed at %p, %zu bytes relocated, trampoline %p",
            static_cast<void*>(t), total, static_cast<void*>(tramp));
    return true;
}

void InlineHook::remove()
{
    if (!m_installed || m_target == nullptr) {
        return;
    }

    DWORD oldProtect = 0;
    if (VirtualProtect(m_target, m_savedLen, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        std::memcpy(m_target, m_saved, m_savedLen);
        DWORD ignored = 0;
        VirtualProtect(m_target, m_savedLen, oldProtect, &ignored);
        FlushInstructionCache(GetCurrentProcess(), m_target, m_savedLen);
    }

    if (m_block != nullptr) {
        VirtualFree(m_block, 0, MEM_RELEASE);
    }

    m_target = nullptr;
    m_block = nullptr;
    m_trampoline = nullptr;
    m_savedLen = 0;
    m_installed = false;
}

}
