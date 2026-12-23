#pragma once

#include <cstddef>
#include <cstdint>

namespace le {

// Minimal x64 inline detour. The first instruction group covering five bytes is
// relocated into a trampoline allocated within +-2 GB of the target, so the
// patched jump stays a relative one. Anything the length decoder cannot place
// exactly is refused rather than guessed at.
class InlineHook {
public:
    InlineHook() = default;
    ~InlineHook();

    InlineHook(const InlineHook&) = delete;
    InlineHook& operator=(const InlineHook&) = delete;

    bool install(void* target, void* detour);
    void remove();

    bool  installed() const { return m_installed; }
    void* original() const { return m_trampoline; }

private:
    std::uint8_t* m_target = nullptr;
    std::uint8_t* m_block = nullptr;      // gateway + trampoline, one page
    std::uint8_t* m_trampoline = nullptr;
    std::uint8_t  m_saved[32] = {};
    std::size_t   m_savedLen = 0;
    bool          m_installed = false;
};

}
