// Recoiling Buns: the supported Skyrim builds, their Address Library file names and tested hook offsets.
// The binary records themselves are parsed by REL::IDDatabase before SKSE::Init.
#pragma once

#include <cstdint>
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
