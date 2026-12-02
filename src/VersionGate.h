// Recoiling Buns: which Skyrim builds the plugin starts on, and the Address Library check that runs BEFORE CommonLib's
// Init. Header-only and free of game types, so an offline test can run the exact rules the DLL runs.
//
//  * Builds: tested - SE 1.5.97, AE 1.6.640, 1.6.1170 and 1.7.104 (their hook sites proven offline on each one's executable);
//    allowed but untested - the GOG builds 1.6.659 and 1.6.1179 (the same game code as Steam's 1.6.640 / 1.6.1170: their
//    hook sites are looked for and checked before anything is written). Every other build stays off (VR, SE builds other
//    than 1.5.97, AE builds other than these, later 1.7 builds).
//  * Library: the file CommonLib will open for that build (version-<v>.bin for SE, versionlib-<v>.bin for AE): SE format 1,
//    AE format 2 or 5 (Address Library All in One ships 5 for 1.7.x), for the running version. Format 5: pointer size 8,
//    reserved 0, 0 < count <= 16 Mi and exactly 96 + 4 * count bytes. Formats 1 / 2: pointer size 8, 0 < count, a sane
//    name length. A missing or wrong file means the mod stays off with a log line instead of CommonLib's fatal box.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace BR::Gate
{
    struct Ver
    {
        std::uint16_t major = 0, minor = 0, patch = 0, build = 0;
        constexpr bool operator==(const Ver&) const = default;
    };

    enum class Family : std::uint8_t
    {
        kNone,
        kSE,
        kAE
    };

    // the builds the plugin was tested on in game
    constexpr bool Tested(Ver a_v)
    {
        return a_v == Ver{ 1, 5, 97, 0 } || a_v == Ver{ 1, 6, 640, 0 } || a_v == Ver{ 1, 6, 1170, 0 } || a_v == Ver{ 1, 7, 104, 0 };
    }

    // the GOG builds: allowed, untested
    constexpr bool Gog(Ver a_v) { return a_v == Ver{ 1, 6, 659, 0 } || a_v == Ver{ 1, 6, 1179, 0 }; }

    // the family of a build the plugin starts on (kNone: it stays off)
    constexpr Family FamilyOf(Ver a_v)
    {
        if (a_v == Ver{ 1, 5, 97, 0 }) return Family::kSE;
        return Tested(a_v) || Gog(a_v) ? Family::kAE : Family::kNone;
    }

    // CommonLib's own name rule (IDDatabase::load): Data/SKSE/Plugins/ + this
    inline std::string LibraryName(Ver a_v, Family a_f)
    {
        return std::string(a_f == Family::kAE ? "versionlib-" : "version-") + std::to_string(a_v.major) + "-" + std::to_string(a_v.minor) + "-" +
               std::to_string(a_v.patch) + "-" + std::to_string(a_v.build) + ".bin";
    }

    enum class Lib : std::uint8_t
    {
        kOk,
        kMissing,   // no such file (or it can't be opened)
        kShort,     // fewer bytes than its header
        kFormat,    // a format CommonLib can't read for this family
        kVersion,   // the file is for another game version
        kHeader,    // pointer size / reserved / count / name length out of range
        kSize       // format 5: the file size doesn't match its count
    };

    inline const char* LibText(Lib a_l)
    {
        switch (a_l) {
        case Lib::kOk: return "ok";
        case Lib::kMissing: return "the file isn't there";
        case Lib::kShort: return "the file is too short";
        case Lib::kFormat: return "the file has a format this mod can't read";
        case Lib::kVersion: return "the file is for another game version";
        case Lib::kHeader: return "the file's header is damaged";
        case Lib::kSize: return "the file's size doesn't match its header (damaged or cut short)";
        default: return "?";
        }
    }

    inline constexpr std::size_t   kLibHead = 96;
    inline constexpr std::uint32_t kMaxIds = 16u * 1024u * 1024u;

    namespace detail
    {
        inline std::int32_t I32(const std::uint8_t* a_p)
        {
            std::int32_t v = 0;
            std::memcpy(&v, a_p, 4);
            return v;
        }
    }

    // a_head = the file's first a_headLen bytes (up to kLibHead), a_size = the whole file's size
    inline Lib CheckLibrary(const std::uint8_t* a_head, std::size_t a_headLen, std::uint64_t a_size, Ver a_v, Family a_f)
    {
        using detail::I32;
        if (!a_head) return Lib::kMissing;
        if (a_headLen < 24) return Lib::kShort;
        const std::int32_t fmt = I32(a_head);
        const bool         okFmt = a_f == Family::kSE ? fmt == 1 : a_f == Family::kAE ? (fmt == 2 || fmt == 5) : false;
        if (!okFmt) return Lib::kFormat;
        const Ver fileVer{ std::uint16_t(I32(a_head + 4)), std::uint16_t(I32(a_head + 8)), std::uint16_t(I32(a_head + 12)), std::uint16_t(I32(a_head + 16)) };
        if (!(fileVer == a_v)) return Lib::kVersion;
        if (fmt == 5) {
            if (a_headLen < kLibHead) return Lib::kShort;
            const std::int32_t ptr = I32(a_head + 84), reserved = I32(a_head + 88), count = I32(a_head + 92);
            if (ptr != 8 || reserved != 0 || count <= 0 || std::uint32_t(count) > kMaxIds) return Lib::kHeader;
            if (a_size != kLibHead + 4ull * std::uint64_t(count)) return Lib::kSize;
            return Lib::kOk;
        }
        const std::int32_t nameLen = I32(a_head + 20);
        if (nameLen < 0 || nameLen > 0x1000) return Lib::kHeader;
        const std::size_t at = 24 + std::size_t(nameLen);
        if (a_headLen < at + 8) return a_size < at + 8 ? Lib::kShort : Lib::kOk;   // a name longer than the head we read: unchecked
        const std::int32_t ptr = I32(a_head + at), count = I32(a_head + at + 4);
        if (ptr != 8 || count <= 0 || std::uint32_t(count) > kMaxIds) return Lib::kHeader;
        return Lib::kOk;
    }

    // Where the two calls the plugin hooks sit in Main::Update (offsets from the function's start), on the tested builds -
    // proven offline on each build's executable: the per-frame call (the frame hook) and the frame's render call (the render
    // hook). An untested build (GOG) has none: its calls are looked for by what they call.
    struct Sites
    {
        std::uint32_t frame = 0, render = 0;
        bool          known = false;
    };
    constexpr Sites SitesFor(Ver a_v)
    {
        if (a_v == Ver{ 1, 5, 97, 0 }) return { 0x748, 0x5D2, true };
        if (a_v == Ver{ 1, 6, 640, 0 }) return { 0xC21, 0xA92, true };
        if (a_v == Ver{ 1, 6, 1170, 0 }) return { 0xC26, 0xA97, true };
        if (a_v == Ver{ 1, 7, 104, 0 }) return { 0xC38, 0xAA9, true };
        return {};
    }
}
