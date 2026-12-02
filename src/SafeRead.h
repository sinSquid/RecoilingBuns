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
    // Committed, readable, not a guard page: all of [a_p, a_p + a_n).
    inline bool Readable(const void* a_p, std::size_t a_n) noexcept
    {
        constexpr DWORD kRead = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        auto            p = reinterpret_cast<std::uintptr_t>(a_p);
        const auto      end = p + a_n;
        if (!p || end < p) return false;
        while (p < end) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<const void*>(p), &mbi, sizeof(mbi))) return false;
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !(mbi.Protect & kRead)) return false;
            p = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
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
            if (!Readable(s, N)) return false;
            std::size_t n = 0;
            for (; n + 1 < N && s[n]; ++n) a_out[n] = s[n];
            a_out[n] = 0;
            if (n == 0 || n + 1 >= N) {
                a_out[0] = 0;
                return false;
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            a_out[0] = 0;
            return false;
        }
    }
}
