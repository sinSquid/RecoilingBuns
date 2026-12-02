// Recoiling Buns: reading a name out of an object that may no longer exist, without ever faulting. Header-only and free of
// game types, so an offline test can run it against real freed, reserved and guard pages.
//
// Used for a skin bone that is not one of her 3D's nodes: without RaceMenu the game leaves a mesh's extra bones (3BA's
// butt, belly, breasts...) on nodes of the mesh's own instead of her skeleton's - but such a pointer may also be stale
// (reading a freed bone's name without a guard once crashed the game). Every byte is read only from committed, readable, non-guard
// memory, and under SEH besides; no pointer chain is followed beyond the object's name field and its characters.
#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>

namespace BR::Safe
{
    inline std::size_t ReadableBytes(std::uintptr_t a_p) noexcept
    {
        constexpr DWORD kRead = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        MEMORY_BASIC_INFORMATION mbi{};
        if (!a_p || !VirtualQuery(reinterpret_cast<const void*>(a_p), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !(mbi.Protect & kRead)) return 0;
        const auto end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        return end > a_p ? end - a_p : 0;
    }

    // Committed, readable, not a guard page: all of [a_p, a_p + a_n).
    inline bool Readable(const void* a_p, std::size_t a_n) noexcept
    {
        auto            p = reinterpret_cast<std::uintptr_t>(a_p);
        const auto      end = p + a_n;
        if (!p || end < p) return false;
        while (p < end) {
            const auto bytes = ReadableBytes(p);
            if (!bytes) return false;
            p += bytes;
        }
        return true;
    }

    // The C string whose pointer sits at a_obj + a_nameOffset, copied into a_out (at most N - 1 characters). False - and
    // a_out empty - when any of it can't be read, the name is empty or doesn't end within N - 1 characters.
    template <std::size_t N>
    bool NameAt(const void* a_obj, std::size_t a_nameOffset, char (&a_out)[N]) noexcept
    {
        static_assert(N >= 2);
        a_out[0] = 0;
        const auto* obj = static_cast<const std::uint8_t*>(a_obj);
        if (!obj || !Readable(obj + a_nameOffset, sizeof(const char*))) return false;
        __try {
            const char* s = *reinterpret_cast<const char* const*>(obj + a_nameOffset);
            auto        p = reinterpret_cast<std::uintptr_t>(s);
            for (std::size_t n = 0; n < N;) {
                const auto bytes = ReadableBytes(p);
                if (!bytes) break;
                const auto count = bytes < N - n ? bytes : N - n;
                for (std::size_t i = 0; i < count; ++i, ++n) {
                    const char c = reinterpret_cast<const char*>(p)[i];
                    a_out[n] = c;
                    if (c == 0) return n != 0;
                }
                p += count;
            }
            a_out[0] = 0;
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            a_out[0] = 0;
            return false;
        }
    }
}
