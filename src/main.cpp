// Recoiling Buns
//
// A travelling ripple across a woman's buttocks on each thrust of her partner that lands, on top of her physics
// jiggle (CBPC / SMP). It works with whatever body and outfit she wears: no mesh is replaced.
//
//  * Impacts (Impacts.h): by default from the motion alone (Trigger = motion): the nearest partner's genital base (or
//    pelvis) closing in on the middle of her buttocks and turning around is a thrust, and one that lands where they
//    meet (ContactGate) ripples once, when it lands. Optionally (Trigger = sound / both) Penetration Physics' impact
//    sounds say that the two collide (two entry hooks: the sound loader remembers the handles built from PPA's impact
//    files, the sound player counts their plays); without those sounds the motion detection takes over.
//  * Rules (Rules.h): in an OStim scene an impact ripples only at the speeds / stages where the wave can be seen. The
//    scene and its speed come from OStim (its plugin interface and OThread.GetSpeed), each scene's speeds from the
//    scene files, read once after the data load. In a SexLab scene (classic SexLab or SexLab P+: SexLab.h, the SexLab
//    section below) only at those stages too; its stage comes from SexLab's own scene thread.
//  * Ripple (Ripple.h): a damped wave packet runs outward over each cheek from the point nearest the contact. It is
//    written straight into the body's GPU vertex data: while a ripple runs, the shape's vertex buffer is swapped for a
//    dynamic copy of the engine's own vertex data and rewritten every frame; when it is over, the original goes back.
//    RaceMenu / OBody morph data is the base we add to, and nothing goes through the morph system (SMP would rebuild
//    its physics on every morph update).
//  * Shading: bodies are lit from a model-space normal map, which ignores vertex normals, so the wave shows in the
//    outline and as moving shading bands in the vertex colours. A body without vertex colours gets them only in the
//    copy the game draws while a ripple runs: in the 4 bytes of each vertex's position that the skinned model-space
//    shaders never read (Layout.h AliasColour). Its vertex data, its skin partition's layout and its geometry's layout
//    are never changed, so a copy another mod makes of her mesh (RaceMenu overlays, body morphs) at any moment, from
//    any thread, copies the game's own mesh. Clothing with ordinary (tangent space) normal maps gets tilted normals
//    instead.
//  * Frame: the once-per-frame main-thread call in Main::Update drives everything. Every engine write happens on the
//    main thread: there, or in ResetAll at a new game / before a load (SKSE messages, on the main thread too).

#include "PCH.h"

#include "DefaultIni.h"
#include "Impacts.h"
#include "Layout.h"
#include "MeshTopology.h"
#include "Regions.h"
#include "Ripple.h"
#include "Rules.h"
#include "SafeRead.h"
#include "SexLab.h"
#include "SMF.h"
#include "VersionGate.h"

#include "PluginInterface/InterfaceExchangeMessage.h"
#include "PluginInterface/Threading/ThreadInterface.h"

#include <DirectXPackedVector.h>
#include <d3d11.h>
#include <psapi.h>
#include <wrl/client.h>
#include <queue>

// the plugin's name (its DLL, ini and log are named after it), its title in the log and its author - the build sets
// them (CMakeLists.txt); these are the defaults
#ifndef BR_NAME
#    define BR_NAME "RecoilingBuns"
#endif
#ifndef BR_TITLE
#    define BR_TITLE "Recoiling Buns"
#endif
#ifndef BR_AUTHOR
#    define BR_AUTHOR ""
#endif
#ifndef BR_VERSION   // "major.minor.patch" and its parts (CMake's project version)
#    define BR_VERSION "1.4.0"
#    define BR_VERSION_MAJOR 1
#    define BR_VERSION_MINOR 4
#    define BR_VERSION_PATCH 0
#endif

namespace BR
{
    using V3 = RE::NiPoint3;
    using Clock = std::chrono::steady_clock;
    using Tri = RE::BSGraphics::TriShape;

    constexpr const char* kVersion = BR_VERSION;
    constexpr const char* kIni = "Data/SKSE/Plugins/" BR_NAME ".ini";
    constexpr const char* kSceneFolder = "Data/SKSE/Plugins/OStim/scenes";

    DWORD g_mainThread = 0;      // the thread plugins load on: the game's main thread
    bool  g_renderHooked = false;   // the check right before each render is in (InstallRenderHook): the colour layer may go in

    inline float Dot(const V3& a_a, const V3& a_b) { return a_a.x * a_b.x + a_a.y * a_b.y + a_a.z * a_b.z; }
    inline V3    Mul(const V3& a_v, float a_s) { return { a_v.x * a_s, a_v.y * a_s, a_v.z * a_s }; }
    inline float Smooth(float a_x)
    {
        a_x = std::clamp(a_x, 0.0f, 1.0f);
        return a_x * a_x * (3.0f - 2.0f * a_x);
    }
    V3 Normalized(const V3& a_v)
    {
        const float l = a_v.Length();
        return l > 1e-12f ? Mul(a_v, 1.0f / l) : V3{ 0, 0, 1 };
    }

    std::string Lowered(std::string_view a_s)
    {
        std::string s(a_s);
        detail::LowerInPlace(s);
        return s;
    }

    const char* OnOff(bool a_on) { return a_on ? "on" : "off"; }

    std::string Join(const std::vector<std::string>& a_items)
    {
        std::string out;
        for (const auto& s : a_items) out += (out.empty() ? "" : ", ") + s;
        return out.empty() ? "none" : out;
    }

    // ------------------------------------------------------------------------------------------------ configuration
    // Data/SKSE/Plugins/<name>.ini. The sections are for the reader only: every key is unique. Read at start and again
    // whenever the file changes (checked once a second).
    struct Config
    {
        // [General]
        bool enabled = true;
        bool debug = false;
        int  testKey = 0xC5;   // DirectInput scan code, 0 = off (0xC5 = Pause; OStim uses the numpad)
        // [Rules]
        RuleConfig rules;
        bool       sexLab = true;   // SexLab's scenes are followed (their stages); false = they count as outside a scene
        // [Ripple] (body units / seconds)
        WaveConfig wave;
        float      motionScale = 2.0f;   // how far the skin moves (and its lighting tilts); the shading bands keep their strength
        float      regionScale = 1.5f;   // rippling area, relative to the distance between the two butt bones
        float      maxAge = 1.0f;        // an impact's wave is dropped after this long
        int        maxEvents = 6;        // waves running at once per shape
        // [Regions] butt (its size is regionScale), thighs, belly, breasts (Regions.h)
        std::array<RegionConfig, kRegionCount> regions = DefaultRegions();
        // all around: every region a plain soft sphere around its centre - no cut by which way the skin faces, no gap at the
        // butt's cleft - and twin waves (the two cheeks, thighs, breasts) one field, and every mesh of hers the same centres:
        // a big region covers her whole body without seams (on by default)
        bool allAround = true;
        // [Shading]
        bool        shading = true;
        bool        addColourLayer = true;   // meshes without vertex colours get a white layer while they ripple
        bool        tiltNormals = true;
        ShadeConfig shade;
        // the light the shading bands are shaded with: 0 = fixed (above and behind her for the butt and thighs, above and in
        // front for the belly and breasts), 1 = follows the camera (above the viewer: from behind her it is the fixed light,
        // from any other side the bands read the same way)
        int bandLight = 0;
        // [Impacts]
        bool                     soundTrigger = false, motionTrigger = true;   // Trigger = motion | sound | both
        float                    soundStrength = 0.85f;                        // Strength (older name SoundStrength)
        std::vector<std::string> clapGlobs{ "Sound\\Fx\\ppa\\vagina\\clap*.wav", "Sound\\Fx\\ppa\\anus\\plap*.wav" };
        float                    minApproach = 12.0f, contactDistance = 30.0f, minInterval = 0.3f;
        float                    scanDistance = 1500.0f, partnerDistance = 120.0f;
        bool                     thrustForce = true;   // a harder thrust ripples stronger (ThrustScale)
        bool                     settle = true;        // one soft wobble once his thrusts stop (SettleJiggle)
    };
    Config            cfg;
    std::uint32_t     g_cfgGen = 0;        // + 1 whenever the settings are replaced from the ini (the settings tab takes them up)
    std::atomic<int>  g_testKey{ 0xC5 };   // what the input thread reads
    std::atomic<bool> g_logSteps{ false }; // cfg.debug, for SexLab's steps (they come on Papyrus threads)
    std::atomic<bool> g_slFollow{ true };  // cfg.sexLab, for the same

    namespace ini
    {
        bool Float(std::string_view a_v, float& a_out)
        {
            a_v = detail::Trim(a_v);
            if (!a_v.empty() && a_v.front() == '+') a_v.remove_prefix(1);
            float      v = 0.0f;
            const auto r = std::from_chars(a_v.data(), a_v.data() + a_v.size(), v);
            if (r.ec != std::errc{} || r.ptr != a_v.data() + a_v.size() || !std::isfinite(v)) return false;
            a_out = v;
            return true;
        }

        bool Int(std::string_view a_v, int& a_out)
        {
            a_v = detail::Trim(a_v);
            int base = 10;
            if (a_v.size() > 2 && a_v[0] == '0' && (a_v[1] == 'x' || a_v[1] == 'X')) {
                base = 16;
                a_v.remove_prefix(2);
            }
            int        v = 0;
            const auto r = std::from_chars(a_v.data(), a_v.data() + a_v.size(), v, base);
            if (r.ec != std::errc{} || r.ptr != a_v.data() + a_v.size()) return false;
            a_out = v;
            return true;
        }

        bool Bool(std::string_view a_v, bool& a_out)
        {
            const std::string s = Lowered(detail::Trim(a_v));
            if (s == "1" || s == "true" || s == "on" || s == "yes") a_out = true;
            else if (s == "0" || s == "false" || s == "off" || s == "no") a_out = false;
            else return false;
            return true;
        }

        // comma separated, each entry trimmed, blank entries dropped
        std::vector<std::string> List(std::string_view a_v, bool a_lower)
        {
            std::vector<std::string> out;
            while (true) {
                const auto       comma = a_v.find(',');
                std::string_view item = detail::Trim(a_v.substr(0, comma));
                if (!item.empty()) out.emplace_back(a_lower ? Lowered(item) : std::string(item));
                if (comma == std::string_view::npos) break;
                a_v.remove_prefix(comma + 1);
            }
            return out;
        }

        std::string ListText(const std::vector<std::string>& a_items)
        {
            std::string text;
            for (const auto& item : a_items) text += (text.empty() ? "" : ", ") + item;
            return text;
        }

        enum class Result
        {
            kDone,
            kBad,
            kUnknown
        };

        // one key (lower case) of the ini; every value is held in its range
        Result Apply(Config& a_c, std::string_view a_key, std::string_view a_val)
        {
            const auto num = [&](float& a_dst, float a_lo, float a_hi) {
                float v = 0.0f;
                if (!Float(a_val, v)) return Result::kBad;
                a_dst = std::clamp(v, a_lo, a_hi);
                return Result::kDone;
            };
            const auto whole = [&](int& a_dst, int a_lo, int a_hi) {
                int v = 0;
                if (!Int(a_val, v)) return Result::kBad;
                a_dst = std::clamp(v, a_lo, a_hi);
                return Result::kDone;
            };
            const auto flag = [&](bool& a_dst) { return Bool(a_val, a_dst) ? Result::kDone : Result::kBad; };

            // [General]
            if (a_key == "enabled") return flag(a_c.enabled);
            if (a_key == "debug") return flag(a_c.debug);
            if (a_key == "testkey") return whole(a_c.testKey, 0, 255);
            // [Rules]
            if (a_key == "rules") return flag(a_c.rules.enabled);
            if (a_key == "outsidescenes" || a_key == "outsideostim") return flag(a_c.rules.outsideOStim);
            if (a_key == "sexlab") return flag(a_c.sexLab);
            if (a_key == "excludemodpacks") {
                a_c.rules.excludeModpacks = List(a_val, true);
                return Result::kDone;
            }
            if (a_key == "excludesceneprefixes") {
                a_c.rules.excludePrefixes = List(a_val, true);
                return Result::kDone;
            }
            if (a_key == "minspeed") return num(a_c.rules.minSpeed, 0.0f, 100.0f);
            if (a_key == "maxspeed") return num(a_c.rules.maxSpeed, 0.0f, 100.0f);
            if (a_key == "minstage") return whole(a_c.rules.minStage, 0, 1000);
            if (a_key == "maxstage") return whole(a_c.rules.maxStage, 0, 1001);
            // [Ripple]
            if (a_key == "amplitude") return num(a_c.wave.amplitude, 0.0f, 5.0f);
            if (a_key == "wavespeed") return num(a_c.wave.waveSpeed, 1.0f, 1000.0f);
            if (a_key == "wavelength") return num(a_c.wave.wavelength, 0.5f, 100.0f);
            if (a_key == "packetwidth") return num(a_c.wave.packetWidth, 0.3f, 100.0f);
            if (a_key == "decay") return num(a_c.wave.decay, 0.01f, 10.0f);
            if (a_key == "spread") return num(a_c.wave.spread, 0.1f, 1000.0f);
            if (a_key == "dentdepth") return num(a_c.wave.dentDepth, 0.0f, 5.0f);
            if (a_key == "dentradius") return num(a_c.wave.dentRadius, 0.1f, 50.0f);
            if (a_key == "denttime") return num(a_c.wave.dentTime, 0.005f, 5.0f);
            if (a_key == "motionscale") return num(a_c.motionScale, 0.0f, 5.0f);
            if (a_key == "regionscale") return num(a_c.regionScale, 0.5f, 15.0f);
            if (a_key == "allaround") return flag(a_c.allAround);
            if (a_key == "maxage") return num(a_c.maxAge, 0.05f, 10.0f);
            if (a_key == "maxevents") return whole(a_c.maxEvents, 1, 32);
            // [Regions]: <Region><Setting>, e.g. ThighsEnabled, BellyStrength (ButtSize = RegionScale)
            for (int r = 0; r < kRegionCount; ++r) {
                const std::string p = Lowered(kRegionNames[r]);
                if (!a_key.starts_with(p)) continue;
                const std::string_view k = a_key.substr(p.size());
                auto&                  rc = a_c.regions[r];
                if (k == "enabled") return r == kButt ? Result::kDone : flag(rc.enabled);   // the butt is always on
                if (k == "strength") return num(rc.strength, 0.0f, 5.0f);
                if (k == "size") return r == kButt ? num(a_c.regionScale, 0.5f, 15.0f) : num(rc.size, 0.2f, 15.0f);
                if (k == "delay") return num(rc.delay, 0.0f, 1.0f);
                if (k == "speed") return num(rc.speed, 0.05f, 10.0f);
                if (k == "wavelength") return num(rc.wavelength, 0.1f, 10.0f);
                if (k == "decay") return num(rc.decay, 0.05f, 10.0f);
                if (k == "dent") return num(rc.dent, 0.0f, 10.0f);
            }
            // [Shading]
            if (a_key == "shading") return flag(a_c.shading);
            if (a_key == "addcolourlayer") return flag(a_c.addColourLayer);
            if (a_key == "shadegain") return num(a_c.shade.gain, 0.0f, 20.0f);
            if (a_key == "shadedarkest") return num(a_c.shade.darkest, 0.0f, 1.0f);
            if (a_key == "shadetint") {
                const auto parts = List(a_val, false);
                std::array<float, 3> tint{};
                if (parts.size() != tint.size()) return Result::kBad;
                for (std::size_t k = 0; k < tint.size(); ++k) {
                    if (!Float(parts[k], tint[k])) return Result::kBad;
                    tint[k] = std::clamp(tint[k], 0.0f, 1.0f);
                }
                a_c.shade.tint = tint;
                return Result::kDone;
            }
            if (a_key == "tiltnormals") return flag(a_c.tiltNormals);
            if (a_key == "bandlight") {
                const std::string v = Lowered(detail::Trim(a_val));
                if (v == "fixed" || v == "0") a_c.bandLight = 0;
                else if (v == "camera" || v == "1") a_c.bandLight = 1;
                else return Result::kBad;
                return Result::kDone;
            }
            // [Impacts]
            if (a_key == "trigger") {
                const std::string v = Lowered(detail::Trim(a_val));
                if (v != "sound" && v != "motion" && v != "both") return Result::kBad;
                a_c.soundTrigger = v == "sound" || v == "both";
                a_c.motionTrigger = v == "motion" || v == "both";
                return Result::kDone;
            }
            if (a_key == "strength" || a_key == "soundstrength") return num(a_c.soundStrength, 0.0f, 1.0f);
            if (a_key == "clapsounds") {
                a_c.clapGlobs = List(a_val, false);
                return Result::kDone;
            }
            if (a_key == "minapproachspeed") return num(a_c.minApproach, 0.0f, 1000.0f);
            if (a_key == "contactdistance") return num(a_c.contactDistance, 0.0f, 200.0f);
            if (a_key == "mininterval") return num(a_c.minInterval, 0.0f, 5.0f);
            // older motion strength settings: every thrust now ripples at Strength, whatever the pose - read, nothing to set
            if (a_key == "fullapproachspeed" || a_key == "strengthfloor" || a_key == "frontimpactscale") return Result::kDone;
            if (a_key == "scandistance") return num(a_c.scanDistance, 100.0f, 20000.0f);
            if (a_key == "partnerdistance") return num(a_c.partnerDistance, 10.0f, 1000.0f);
            if (a_key == "thrustforce") return flag(a_c.thrustForce);
            if (a_key == "settlejiggle") return flag(a_c.settle);
            return Result::kUnknown;
        }
    }

    // No settings file yet (a new install: the download carries none, so an update never replaces a player's settings):
    // the defaults are written with their notes, to edit by hand. A file that is there is never touched here.
    void EnsureIni()
    {
        std::error_code ec;
        if (std::filesystem::exists(kIni, ec) || ec) return;
        std::string text = std::format("; {} {}\r\n", BR_TITLE, kVersion);
        for (const char ch : kDefaultIni) {
            if (ch == '\r') continue;
            if (ch == '\n')
                text += "\r\n";
            else
                text += ch;
        }
        std::ofstream o(kIni, std::ios::binary | std::ios::trunc);
        if (!o || !o.write(text.data(), static_cast<std::streamsize>(text.size()))) {
            SKSE::log::warn("{} could not be written - the defaults are used", kIni);
            return;
        }
        SKSE::log::info("{} written with the defaults (no settings file yet)", kIni);
    }

    std::optional<Config> ReadConfig()
    {
        Config        c;
        std::ifstream in(kIni, std::ios::binary);
        if (!in) return std::nullopt;
        std::string raw;
        int         lineNo = 0;
        while (std::getline(in, raw)) {
            ++lineNo;
            std::string_view line = raw;
            if (lineNo == 1 && line.starts_with("\xEF\xBB\xBF")) line.remove_prefix(3);
            line = detail::Trim(line);
            if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
            const auto eq = line.find('=');
            if (eq == std::string_view::npos) {
                SKSE::log::warn("ini line {}: no '=' - ignored", lineNo);
                continue;
            }
            const std::string key = Lowered(detail::Trim(line.substr(0, eq)));
            std::string_view  val = line.substr(eq + 1);
            if (const auto sc = val.find(';'); sc != std::string_view::npos) val = val.substr(0, sc);
            val = detail::Trim(val);
            switch (ini::Apply(c, key, val)) {
            case ini::Result::kBad:
                SKSE::log::warn("ini line {}: bad value for {}: '{}' - the default is kept", lineNo, key, val);
                break;
            case ini::Result::kUnknown:
                SKSE::log::warn("ini line {}: unknown key '{}' - ignored", lineNo, key);
                break;
            default:
                break;
            }
        }
        if (in.bad() || !in.eof()) return std::nullopt;
        return c;
    }

    void LogConfig(const Config& a_c)
    {
        SKSE::log::info("config: enabled {}, debug {}, test key {:#04x}", OnOff(a_c.enabled), OnOff(a_c.debug), a_c.testKey);
        const auto& r = a_c.rules;
        if (!r.enabled) {
            SKSE::log::info("rules: off - every impact ripples");
        } else {
            const std::string stages = r.maxStage > r.minStage ? std::format("stages {} to {}", r.minStage, r.maxStage - 1) : "no stage";
            SKSE::log::info("rules: on - speed-based scenes ripple from {} up to (not at) {}, stage-based scenes (and SexLab's) at {}; outside "
                            "scenes {}; excluded packs: {}; excluded scene id prefixes: {}",
                detail::FormatSpeed(r.minSpeed), detail::FormatSpeed(r.maxSpeed), stages, OnOff(r.outsideOStim), Join(r.excludeModpacks),
                Join(r.excludePrefixes));
        }
        SKSE::log::info("SexLab scenes: {}", a_c.sexLab ? "followed (when SexLab is installed)" : "not followed (they count as outside a scene)");
        const auto& w = a_c.wave;
        SKSE::log::info("ripple: amplitude {:.2f}, wave speed {:.1f}, wavelength {:.2f}, packet width {:.2f}, decay {:.2f} s, spread {:.1f}, "
                        "dent {:.2f} (radius {:.2f}, {:.3f} s), motion scale {:.2f}, region scale {:.2f}, max age {:.2f} s, max events {}",
            w.amplitude, w.waveSpeed, w.wavelength, w.packetWidth, w.decay, w.spread, w.dentDepth, w.dentRadius, w.dentTime, a_c.motionScale,
            a_c.regionScale, a_c.maxAge, a_c.maxEvents);
        for (int g = 0; g < kRegionCount; ++g) {
            const auto& rc = a_c.regions[g];
            if (g != kButt && !rc.enabled) continue;
            SKSE::log::info("region {}: strength {:.2f}, size {:.2f}, delay {:.3f} s, speed x{:.2f}, wavelength x{:.2f}, decay x{:.2f}, dent x{:.2f}",
                kRegionNames[g], rc.strength, g == kButt ? a_c.regionScale : rc.size, rc.delay, rc.speed, rc.wavelength, rc.decay, rc.dent);
        }
        if (a_c.allAround || a_c.bandLight != 0)
            SKSE::log::info("regions all around (no edges): {}, band light: {}", OnOff(a_c.allAround), a_c.bandLight == 1 ? "follows the camera" : "fixed");
        SKSE::log::info("shading: {}, colour layer for meshes without one {}, gain {:.2f}, darkest {:.2f}, tint {:.2f} / {:.2f} / {:.2f}, tilted normals {}",
            OnOff(a_c.shading), OnOff(a_c.addColourLayer), a_c.shade.gain, a_c.shade.darkest, a_c.shade.tint[0], a_c.shade.tint[1],
            a_c.shade.tint[2], OnOff(a_c.tiltNormals));
        SKSE::log::info("impacts: trigger {}, strength {:.2f}, impact sounds {}, min approach {:.0f}/s, contact within {:.1f}, min interval {:.2f} s, "
                        "scan distance {:.0f}, partner distance {:.0f}, thrust force {}, settle wobble {}",
            a_c.soundTrigger && a_c.motionTrigger ? "both" : (a_c.soundTrigger ? "sound" : "motion"), a_c.soundStrength,
            a_c.soundTrigger ? Join(a_c.clapGlobs) : std::string("not used"), a_c.minApproach, a_c.contactDistance, a_c.minInterval, a_c.scanDistance,
            a_c.partnerDistance, OnOff(a_c.thrustForce), OnOff(a_c.settle));
    }

    // ------------------------------------------------------------------------------------------------ OStim scene files
    // Every Data/SKSE/Plugins/OStim/scenes/**/*.json (a mod manager's virtual Data folder shows every mod's files), read once on a
    // worker thread after the data load; the main thread takes the finished table over.
    std::mutex                        g_tableLock;
    std::shared_ptr<const SceneTable> g_tableDone;              // set by the reader
    std::atomic<bool>                 g_tableReady{ false };
    std::shared_ptr<const SceneTable> sceneTable;               // the main thread's
    std::size_t                       g_scenesRead = 0, g_scenesUnreadable = 0;   // written before g_tableReady

    std::size_t CountExcluded(const SceneTable& a_table, const RuleConfig& a_rules)
    {
        std::size_t n = 0;
        a_table.ForEach([&](const std::string& a_id, const SceneMeta& a_meta) {
            if (!ExclusionOf(a_rules, a_id, &a_meta).empty()) ++n;
        });
        return n;
    }

    void LogSceneCounts(const SceneTable& a_table, const RuleConfig& a_rules)
    {
        SKSE::log::info("OStim scenes: {} read, {} excluded by ExcludeModpacks / ExcludeScenePrefixes, {} unreadable{}", g_scenesRead,
            CountExcluded(a_table, a_rules), g_scenesUnreadable,
            a_table.Size() != g_scenesRead ? std::format(" ({} distinct scene ids)", a_table.Size()) : std::string());
    }

    // A scene file is a few kilobytes: anything larger than this is not one (and is not read into memory).
    constexpr std::streamoff kMaxSceneFile = 16 * 1024 * 1024;

    bool ReadText(const std::filesystem::path& a_path, std::string& a_out)
    {
        std::ifstream in(a_path, std::ios::binary | std::ios::ate);
        if (!in) return false;
        const auto size = static_cast<std::streamoff>(in.tellg());
        if (size < 0 || size > kMaxSceneFile) return false;
        a_out.resize(static_cast<std::size_t>(size));
        in.seekg(0);
        return static_cast<bool>(in.read(a_out.data(), size));
    }

    std::string Utf8(const std::u8string& a_s) { return std::string(reinterpret_cast<const char*>(a_s.data()), a_s.size()); }

    void ReadScenes(RuleConfig a_rules)
    {
        try {
            auto            table = std::make_shared<SceneTable>();
            std::size_t     read = 0, unreadable = 0;
            std::error_code ec;
            if (!std::filesystem::is_directory(kSceneFolder, ec)) {
                SKSE::log::info("OStim scenes: no {} folder - every OStim scene counts as unknown", kSceneFolder);
            } else {
                namespace fs = std::filesystem;
                for (fs::recursive_directory_iterator it(kSceneFolder, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
                     it.increment(ec)) {
                    std::error_code fe;
                    if (!it->is_regular_file(fe)) continue;
                    const auto& path = it->path();
                    if (Lowered(Utf8(path.extension().u8string())) != ".json") continue;
                    std::string text;
                    if (!ReadText(path, text)) {
                        ++unreadable;
                        continue;
                    }
                    auto meta = ParseScene(text);
                    if (!meta) {
                        ++unreadable;
                        continue;
                    }
                    table->Add(Utf8(path.stem().u8string()), std::move(*meta));
                    ++read;
                }
                if (ec) SKSE::log::warn("OStim scenes: the folder walk stopped early ({})", ec.message());
            }
            g_scenesRead = read;
            g_scenesUnreadable = unreadable;
            LogSceneCounts(*table, a_rules);
            {
                std::scoped_lock l(g_tableLock);
                g_tableDone = std::move(table);
            }
            g_tableReady = true;
        } catch (const std::exception& e) {
            SKSE::log::error("OStim scenes: could not be read ({}) - every OStim scene counts as unknown", e.what());
        }
    }

    // ------------------------------------------------------------------------------------------------ OStim threads
    // OStim calls the listeners from its own threads: they only queue what happened; Tick (main thread) applies it.
    OStim::ThreadInterface* oThreads = nullptr;

    enum class SceneKind
    {
        kStart,
        kNode,
        kSpeed,
        kStop
    };

    struct SceneEvent
    {
        SceneKind               kind = SceneKind::kStart;
        std::int32_t            thread = -1;
        std::vector<RE::FormID> actors;
        std::string             node;   // the scene id now (lower case)
    };
    std::mutex              g_sceneLock;
    std::vector<SceneEvent> g_sceneEvents;
    // OStim sends a few events per scene change and the queue is drained every frame: this many means the main thread
    // is not running (a load), and later events are dropped rather than queued without end.
    constexpr std::size_t kMaxQueuedEvents = 1024;

    void QueueThread(OStim::Thread* a_thread, SceneKind a_kind)
    {
        if (!a_thread) return;
        SceneEvent e;
        e.kind = a_kind;
        e.thread = a_thread->getThreadID();
        for (std::uint32_t i = 0; i < a_thread->getActorCount(); ++i) {
            auto* ta = a_thread->getActor(i);
            auto* a = ta ? static_cast<RE::Actor*>(ta->getGameActor()) : nullptr;
            if (a) e.actors.push_back(a->GetFormID());
        }
        if (a_kind != SceneKind::kStop)
            if (auto* n = a_thread->getCurrentNode())
                if (const char* id = n->getNodeID()) e.node = Lowered(id);
        std::scoped_lock l(g_sceneLock);
        if (g_sceneEvents.size() < kMaxQueuedEvents) g_sceneEvents.push_back(std::move(e));
    }

    struct StartListener : OStim::ThreadEventListener
    {
        void listen(OStim::Thread* a_thread) override { QueueThread(a_thread, SceneKind::kStart); }
    } startListener;
    struct NodeListener : OStim::ThreadEventListener
    {
        void listen(OStim::Thread* a_thread) override { QueueThread(a_thread, SceneKind::kNode); }
    } nodeListener;
    struct SpeedListener : OStim::ThreadEventListener
    {
        void listen(OStim::Thread* a_thread) override { QueueThread(a_thread, SceneKind::kSpeed); }
    } speedListener;
    struct StopListener : OStim::ThreadEventListener
    {
        void listen(OStim::Thread* a_thread) override { QueueThread(a_thread, SceneKind::kStop); }
    } stopListener;

    // SKSE's own messaging functions (set in SKSEPluginLoad): its Dispatch takes the sender's plugin handle
    const SKSE::detail::SKSEMessagingInterface* g_rawMessaging = nullptr;

    // OStim answers the interface message on the listener it registers for every plugin while it loads. SE's SKSE
    // (1.5.97) adds that listener only to the plugin lists that exist at that moment (the plugins loaded before OStim,
    // plus a few spare slots), so for this plugin, loaded well after it, the message finds no OStim listener. Plugin
    // 1's list holds it, so the message is sent again as plugin 1 (or 2, when OStim is plugin 1 and so not on that
    // list; on handle 0, SKSE's own list, OStim has only its listener for SKSE's messages, which ignores this one).
    // With the receiver named, SKSE calls only OStim's listener, once.
    void AskOStimAsAnEarlierPlugin(OStim::InterfaceExchangeMessage& a_msg)
    {
        if (!g_rawMessaging || !g_rawMessaging->Dispatch || !GetModuleHandleW(L"OStim.dll")) return;
        const SKSE::PluginHandle self = SKSE::GetPluginHandle();
        for (SKSE::PluginHandle h = 1; h <= 2 && h < self && !a_msg.interfaceMap; ++h) {
            g_rawMessaging->Dispatch(h, OStim::InterfaceExchangeMessage::MESSAGE_TYPE, &a_msg, sizeof(a_msg), "OStim");
            if (a_msg.interfaceMap)
                SKSE::log::info("OStim's plugin interface: reached through plugin {}'s message list (this plugin loads after OStim)", h);
        }
    }

    void ConnectOStim()
    {
        OStim::InterfaceExchangeMessage msg;
        auto*                           messaging = SKSE::GetMessagingInterface();
        messaging->Dispatch(OStim::InterfaceExchangeMessage::MESSAGE_TYPE, &msg, sizeof(msg), "OStim");
        if (!msg.interfaceMap) messaging->Dispatch(OStim::InterfaceExchangeMessage::MESSAGE_TYPE, &msg, sizeof(msg), nullptr);
        if (!msg.interfaceMap) AskOStimAsAnEarlierPlugin(msg);
        if (!msg.interfaceMap) {
            SKSE::log::info("OStim's plugin interface not found (OStim Standalone 7.5+) - impacts count as outside OStim scenes");
            return;
        }
        oThreads = static_cast<OStim::ThreadInterface*>(msg.interfaceMap->queryInterface(OStim::ThreadInterface::NAME));
        if (!oThreads) {
            SKSE::log::error("OStim has no '{}' interface - impacts count as outside OStim scenes", OStim::ThreadInterface::NAME);
            return;
        }
        const auto v = oThreads->getVersion();
        SKSE::log::info("OStim thread interface v{}.{}.{}.{}", (v >> 24) & 0xFF, (v >> 16) & 0xFF, (v >> 4) & 0xFFF, v & 0xF);
        oThreads->registerThreadStartListener(&startListener);
        oThreads->registerNodeChangedListener(&nodeListener);
        oThreads->registerSpeedChangedListener(&speedListener);
        oThreads->registerThreadStopListener(&stopListener);
    }

    // OThread.GetSpeed's answers (they may come back on a Papyrus thread)
    struct SpeedAnswer
    {
        std::int32_t  thread = -1;
        std::uint32_t serial = 0;
        int           speed = -1;
    };
    std::mutex               g_answerLock;
    std::vector<SpeedAnswer> g_speedAnswers;
    // About one question per scene a second, drained every frame: this many means the main thread is not running, and
    // later answers are dropped (the next question a second later replaces them).
    constexpr std::size_t kMaxAnswers = 256;
    // Numbers every speed question, across all threads, and never restarts: an answer is used only when it is newer
    // than the last change of its thread (OStim reuses thread ids, so a late answer may be about an earlier scene).
    std::uint32_t g_askSerial = 0;

    class SpeedReply : public RE::BSScript::IStackCallbackFunctor
    {
    public:
        SpeedReply(std::int32_t a_thread, std::uint32_t a_serial) :
            _thread(a_thread), _serial(a_serial)
        {}
        void operator()(RE::BSScript::Variable a_result) override
        {
            const int speed = a_result.IsInt() ? a_result.GetSInt() : -1;
            std::scoped_lock l(g_answerLock);
            if (g_speedAnswers.size() < kMaxAnswers) g_speedAnswers.push_back({ _thread, _serial, speed });
        }
        void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}

    private:
        std::int32_t  _thread;
        std::uint32_t _serial;
    };

    // a running OStim thread as the main thread knows it
    struct SceneThread
    {
        std::string       scene;          // its scene id (lower case)
        int               speed = -1;     // its speed index, -1 = not known
        std::uint32_t     asked = 0;      // the serial (g_askSerial) of the last speed question
        std::uint32_t     answered = 0;   // the serial of the answer in use; answers up to it are not used again
        Clock::time_point lastAsk{};
    };
    std::unordered_map<std::int32_t, SceneThread> threads;   // OStim thread id -> its state
    std::unordered_map<RE::FormID, std::int32_t>  inThread;  // actor -> the OStim thread she is in

    void AskSpeed(std::int32_t a_id, SceneThread& a_thread, Clock::time_point a_now)
    {
        auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!vm) return;
        a_thread.lastAsk = a_now;
        a_thread.asked = ++g_askSerial;
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> cb{ new SpeedReply(a_id, a_thread.asked) };
        static const RE::BSFixedString                           cls("OThread"), fn("GetSpeed");
        // The VM copies the argument values while dispatching; the small argument object is not freed afterwards
        // (a few bytes, no assumption about who owns it).
        if (!vm->DispatchStaticCall(cls, fn, RE::MakeFunctionArguments(static_cast<std::int32_t>(a_id)), cb)) {
            static bool once = false;
            if (!once) {
                once = true;
                SKSE::log::warn("OThread.GetSpeed could not be called - scene speeds stay unknown (speed-based scenes don't ripple)");
            }
        }
    }

    void ClearScenes()
    {
        {
            std::scoped_lock l(g_sceneLock);
            g_sceneEvents.clear();
        }
        {
            std::scoped_lock l(g_answerLock);
            g_speedAnswers.clear();
        }
        threads.clear();
        inThread.clear();
    }

    // ------------------------------------------------------------------------------------------------ SexLab scenes
    // Classic SexLab (1.6x) and SexLab P+ (2.x) run each scene on a thread quest (SexLab.esm's SexLabThread00 .. 14,
    // script sslThreadController). Each step of a scene goes out as SendModEvent(<step>, <thread number>) (SexLab.h),
    // which comes to us as SKSE's mod event, sent from the thread's own script while it runs - so the thread's variables
    // are read right there:
    //   classic  ::Positions_var (who is in the scene) and ::Stage_var (1, 2 ...), both set before the step goes out
    //   P+       _Positions. Its stage (its Stage property: the length of its stage history) is set only after its
    //            StageStart went out, so it is asked for with a call of our own (GetStageHistoryLength) from the main
    //            thread a moment after each step and every 2 s while the scene runs (SexLab.h PlusStagePoll).
    // Whether someone is still in a SexLab scene is SexLab's own test (its animating faction, rank 1 or more - SexLab
    // sets 0 as it lets them go at the end, -1 as it clears them): checked every second, for a missed end.
    // The steps come on Papyrus threads: they are only queued there (g_slLock, no game call while it is held) and the
    // main thread takes them in.
    RE::TESFaction*   g_slFaction = nullptr;   // SexLab.esm 00E50F SexLabAnimatingFaction (the same id in classic and P+)
    std::atomic<bool> g_slOn{ false };         // SexLab is here, and nothing went wrong reading it

    struct SexLabEvent
    {
        int                     thread = -1;
        SexLabStep              step = SexLabStep::kOther;
        bool                    plus = false;   // SexLab P+
        int                     stage = 0;      // classic: its stage (0 = not read); P+: 0 (asked for later)
        int                     before = 0;     // P+, a new stage's step: the stage before (its stage history's length then)
        RE::FormID              quest = 0;      // the thread quest
        std::vector<RE::FormID> actors;
        bool                    tagsRead = false;   // classic: its animation's tags were read at the step
        std::vector<std::string> tags;
    };
    // P+'s answers: its stage number (GetStageHistoryLength), its active scene and stage ids, a stage's tags
    enum class SexLabAsk
    {
        kStage,
        kScene,
        kStageId,
        kTags
    };
    struct SexLabAnswer
    {
        int                      thread = -1;
        std::uint32_t            serial = 0;
        int                      stage = -1;
        SexLabAsk                kind = SexLabAsk::kStage;
        std::string              text;   // kScene / kStageId: the id; kTags: the "<scene>|<stage>" key asked about
        std::vector<std::string> tags;
        bool                     validTags = false;
    };
    std::mutex                g_slLock;
    std::vector<SexLabEvent>  g_slEvents;
    std::vector<SexLabAnswer> g_slAnswers;

    // a running SexLab thread as the main thread knows it
    struct SexLabThread
    {
        RE::FormID              quest = 0;
        bool                    plus = false;
        int                     stage = 0;   // 0 = not known yet
        std::vector<RE::FormID> actors;
        PlusStagePoll           poll;        // P+: when its stage is asked for
        int                     stageBefore = 0;  // P+: the stage before its last StageStart
        bool                    checked = false, canAsk = false, canAskIds = false;
        Clock::time_point       lastStep{};
        std::string             away;             // its tags keep his hips away from hers: that tag (SexLabAwayTag), else ""
        PlusStageSample         sample;
        std::string             publishedKey;     // P+: the scene and stage whose tags accompany the published stage
    };
    std::unordered_map<std::string, std::string> plusAway;   // P+: "<scene>|<stage>" -> its SexLabAwayTag (tags asked once)
    std::optional<bool>                          plusTagsSupported;   // main thread: the registry exists with/without GetStageTags
    std::unordered_map<int, SexLabThread> slThreads;   // thread number -> its state
    std::unordered_map<RE::FormID, int>   inSexLab;    // actor -> the SexLab thread she is in
    std::uint32_t                         g_slSerial = 0;
    Clock::time_point                     lastSexLabCheck{};

    bool SexLabActive(RE::Actor* a_actor)
    {
        return g_slFaction && a_actor && a_actor->GetFactionRank(g_slFaction, a_actor->IsPlayerRef()) >= 1;
    }

    // a thread quest's script (none: not a SexLab thread)
    RE::BSTSmartPointer<RE::BSScript::Object> ThreadScript(RE::TESForm* a_form)
    {
        RE::BSTSmartPointer<RE::BSScript::Object> obj;
        auto* quest = a_form ? a_form->As<RE::TESQuest>() : nullptr;
        auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
        if (!quest || !policy) return obj;
        const auto handle = policy->GetHandleForObject(RE::TESQuest::FORMTYPE, quest);
        if (!handle || !vm->FindBoundObject(handle, "sslThreadController", obj)) obj.reset();
        return obj;
    }

    // the script has this function (its own or one of the scripts it extends)
    bool HasFunction(RE::BSScript::Object* a_obj, std::string_view a_name)
    {
        for (auto* t = a_obj ? a_obj->GetTypeInfo() : nullptr; t; t = t->GetParent()) {
            const auto* f = t->GetMemberFuncIter();
            for (std::uint32_t i = 0; f && i < t->GetNumMemberFuncs(); ++i) {
                const char* n = f[i].func ? f[i].func->GetName().c_str() : nullptr;
                if (n && detail::SameName(n, a_name)) return true;
            }
        }
        return false;
    }

    // who an Actor[] holds (empty places left out)
    std::vector<RE::FormID> ScriptActors(const RE::BSScript::Variable* a_var)
    {
        std::vector<RE::FormID> out;
        if (!a_var || !a_var->IsArray()) return out;
        const auto arr = a_var->GetArray();
        if (!arr) return out;
        for (std::uint32_t i = 0; i < arr->size() && i < 16; ++i)
            if (auto* a = (*arr)[i].Unpack<RE::Actor*>()) out.push_back(a->GetFormID());
        return out;
    }

    // what a string[] holds (empty entries left out)
    std::vector<std::string> ScriptStrings(const RE::BSScript::Variable* a_var)
    {
        std::vector<std::string> out;
        if (!a_var || !a_var->IsArray()) return out;
        const auto arr = a_var->GetArray();
        if (!arr) return out;
        for (std::uint32_t i = 0; i < arr->size() && i < 128; ++i)
            if ((*arr)[i].IsString())
                if (const auto s = (*arr)[i].GetString(); !s.empty()) out.emplace_back(s);
        return out;
    }

    // a SexLab thread's step (on the Papyrus thread its script runs on, inside its SendModEvent): read and queued
    void SexLabStepCpp(const SKSE::ModCallbackEvent& a_event)
    {
        const char* name = a_event.eventName.c_str();
        const auto  step = ClassifySexLabStep(name ? name : "");
        if (step == SexLabStep::kOther) return;
        const char* arg = a_event.strArg.c_str();
        const int   thread = SexLabThreadNumber(arg ? arg : "");
        if (thread < 0 || !a_event.sender) return;
        auto obj = ThreadScript(a_event.sender);
        if (!obj) return;   // another mod's event of the same name
        SexLabEvent e;
        e.thread = thread;
        e.step = step;
        e.quest = a_event.sender->GetFormID();
        if (const auto* pos = obj->GetVariable("_Positions")) {   // SexLab P+: its stage is asked for later
            e.plus = true;
            e.actors = ScriptActors(pos);
            // at a new stage's step its stage history still holds the stages before (the new one is added after the
            // step): its length is the stage before
            if (step == SexLabStep::kNewStage)
                if (const auto* h = obj->GetVariable("_StageHistory"); h && h->IsArray())
                    if (const auto arr = h->GetArray()) e.before = static_cast<int>(arr->size());
        } else {   // classic SexLab: its stage at every step (moving the scene or changing its actors restarts it at stage 1
                   // with no StageStart - only ActorChangeEnd / ActorsRelocated)
            e.actors = ScriptActors(obj->GetVariable("::Positions_var"));
            if (step != SexLabStep::kEnd) {
                if (const auto* st = obj->GetVariable("::Stage_var"); st && st->IsInt()) e.stage = st->GetSInt();
                // the animation playing (sslBaseAnimation, set before the step goes out) and its tags
                if (const auto* an = obj->GetVariable("::Animation_var"); an && an->IsObject())
                    if (const auto anim = an->GetObject()) {
                        e.tags = ScriptStrings(anim->GetVariable("Tags"));
                        e.tagsRead = true;
                    }
            }
        }
        if (g_logSteps.load(std::memory_order_relaxed))
            SKSE::log::info("SexLab{} thread {}: {} - {} in the scene{}", e.plus ? " P+" : "", thread, name, e.actors.size(),
                e.stage > 0 ? std::format(", stage {}", e.stage) : std::string());
        std::scoped_lock l(g_slLock);
        if (g_slEvents.size() < 1024) g_slEvents.push_back(std::move(e));
    }

    // ---- a fault reading a step must not take the game down: SexLab scenes switch off for the session instead
    DWORD          g_slFaultCode = 0;
    std::uintptr_t g_slFaultAt = 0;
    bool           SexLabStepTry(const SKSE::ModCallbackEvent& a_event)
    {
        try {
            SexLabStepCpp(a_event);
            return true;
        } catch (const std::exception& e) {
            SKSE::log::error("SexLab: {} - SexLab scenes are not followed for the rest of this session", e.what());
        } catch (...) {
            SKSE::log::error("SexLab: an unknown exception - SexLab scenes are not followed for the rest of this session");
        }
        return false;
    }
    int SexLabFaultFilter(EXCEPTION_POINTERS* a_ep)
    {
        g_slFaultCode = a_ep->ExceptionRecord->ExceptionCode;
        g_slFaultAt = reinterpret_cast<std::uintptr_t>(a_ep->ExceptionRecord->ExceptionAddress);
        return EXCEPTION_EXECUTE_HANDLER;
    }
    int SexLabStepSafe(const SKSE::ModCallbackEvent& a_event)
    {
        __try {
            return SexLabStepTry(a_event) ? 1 : 0;
        } __except (SexLabFaultFilter(GetExceptionInformation())) {
            return -1;
        }
    }
    struct SexLabSink : RE::BSTEventSink<SKSE::ModCallbackEvent>
    {
        RE::BSEventNotifyControl ProcessEvent(const SKSE::ModCallbackEvent* a_event, RE::BSTEventSource<SKSE::ModCallbackEvent>*) override
        {
            // (SexLab = 0: nothing of SexLab's is read at all)
            if (!a_event || !g_slOn.load(std::memory_order_relaxed) || !g_slFollow.load(std::memory_order_relaxed))
                return RE::BSEventNotifyControl::kContinue;
            if (const int r = SexLabStepSafe(*a_event); r != 1) {
                g_slOn = false;
                if (r < 0)
                    SKSE::log::error("SexLab: fault {:08X} at {:X} reading a scene step - SexLab scenes are not followed for the rest of this session",
                        g_slFaultCode, g_slFaultAt);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    } sexLabSink;

    // at the data load: SexLab.esm and its animating faction there = its scenes are followed
    void ConnectSexLab()
    {
        auto* dh = RE::TESDataHandler::GetSingleton();
        if (!dh || !dh->LookupModByName("SexLab.esm")) {
            SKSE::log::info("SexLab.esm isn't loaded - no SexLab scenes");
            return;
        }
        g_slFaction = dh->LookupForm<RE::TESFaction>(0x00E50F, "SexLab.esm");
        auto* src = SKSE::GetModCallbackEventSource();
        if (!g_slFaction || !src) {
            SKSE::log::error("SexLab.esm is loaded, but {} - no SexLab scenes", !g_slFaction ? "its animating faction (00E50F) isn't there" : "SKSE's mod events aren't");
            return;
        }
        src->AddEventSink(&sexLabSink);
        g_slOn = true;
        SKSE::log::info("SexLab found - classic SexLab or SexLab P+ (its animating faction {:08X}); whether its scenes are followed: the "
                        "\"SexLab scenes\" line above",
            g_slFaction->GetFormID());
    }

    // a P+ stage question's answer (on a Papyrus thread)
    class SexLabReply : public RE::BSScript::IStackCallbackFunctor
    {
    public:
        SexLabReply(int a_thread, std::uint32_t a_serial) : _thread(a_thread), _serial(a_serial) {}
        void operator()(RE::BSScript::Variable a_result) override
        {
            const int stage = a_result.IsInt() ? a_result.GetSInt() : -1;
            std::scoped_lock l(g_slLock);
            if (g_slAnswers.size() < kMaxAnswers) g_slAnswers.push_back({ _thread, _serial, stage });
        }
        void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}

    private:
        int           _thread;
        std::uint32_t _serial;
    };

    // P+'s answer naming its active scene or stage (kScene / kStageId), or a stage's tags (kTags, a_key "<scene>|<stage>")
    // (on a Papyrus thread)
    class SexLabIdReply : public RE::BSScript::IStackCallbackFunctor
    {
    public:
        SexLabIdReply(SexLabAsk a_kind, int a_thread, std::uint32_t a_serial, std::string a_key = {}) :
            _kind(a_kind), _thread(a_thread), _serial(a_serial), _key(std::move(a_key))
        {}
        void operator()(RE::BSScript::Variable a_result) override
        {
            SexLabAnswer a;
            a.thread = _thread;
            a.serial = _serial;
            a.kind = _kind;
            if (_kind == SexLabAsk::kTags) {
                a.text = _key;
                a.validTags = a_result.GetType().GetRawType() == RE::BSScript::TypeInfo::RawType::kStringArray;
                if (a.validTags) a.tags = ScriptStrings(&a_result);
            } else if (a_result.IsString()) {
                a.text = std::string(a_result.GetString());
            }
            std::scoped_lock l(g_slLock);
            if (g_slAnswers.size() < kMaxAnswers) g_slAnswers.push_back(std::move(a));
        }
        void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}

    private:
        SexLabAsk     _kind;
        int           _thread;
        std::uint32_t _serial;
        std::string   _key;
    };

    void ClearSexLab()
    {
        {
            std::scoped_lock l(g_slLock);
            g_slEvents.clear();
            g_slAnswers.clear();
        }
        slThreads.clear();
        inSexLab.clear();
        plusAway.clear();
        plusTagsSupported.reset();
    }

    // ------------------------------------------------------------------------------------------------ device access
    // The renderer data holds the device at +0x38 and the immediate context at +0x40 on every build the plugin starts on
    // (1.5.97, 1.6.640, 1.6.1170, 1.7.104: the renderer's own state flush reads them there).
    ID3D11Device* Device()
    {
        auto* rd = reinterpret_cast<std::uint8_t*>(RE::BSGraphics::Renderer::GetRendererData());
        return rd ? *reinterpret_cast<ID3D11Device**>(rd + 0x38) : nullptr;
    }
    ID3D11DeviceContext* Context()
    {
        auto* rd = reinterpret_cast<std::uint8_t*>(RE::BSGraphics::Renderer::GetRendererData());
        return rd ? *reinterpret_cast<ID3D11DeviceContext**>(rd + 0x40) : nullptr;
    }

    // ------------------------------------------------------------------------------------------------ the library's names
    // a geometry's shader property (its effect slot) and, when it is one, its lighting shader; a skin's bone count and one
    // bone's skin-to-bone transform
    RE::BSShaderProperty* ShaderProp(const RE::BSGeometry* a_g)
    {
        auto* p = a_g ? a_g->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kEffect].get() : nullptr;
        return p ? netimmerse_cast<RE::BSShaderProperty*>(p) : nullptr;
    }
    RE::BSLightingShaderProperty* LightingProp(const RE::BSGeometry* a_g)
    {
        auto* sp = ShaderProp(a_g);
        return sp ? netimmerse_cast<RE::BSLightingShaderProperty*>(sp) : nullptr;
    }
    std::uint32_t          BoneCount(const RE::NiSkinData* a_d) { return a_d ? a_d->bones : 0u; }
    const RE::NiTransform& SkinToBone(const RE::NiSkinData* a_d, std::uint32_t a_i) { return a_d->boneData[a_i].skinToBone; }
    ID3D11Buffer*     AsD3D(RE::ID3D11Buffer* a_b) { return reinterpret_cast<ID3D11Buffer*>(a_b); }
    RE::ID3D11Buffer* AsRE(ID3D11Buffer* a_b) { return reinterpret_cast<RE::ID3D11Buffer*>(a_b); }

    // ------------------------------------------------------------------------------------------------ vertex data access
    std::uint64_t DescBits(const RE::BSGraphics::VertexDesc& a_desc)
    {
        std::uint64_t v;
        std::memcpy(&v, &a_desc, sizeof(v));
        return v;
    }
    void SetDescBits(RE::BSGraphics::VertexDesc& a_desc, std::uint64_t a_bits) { std::memcpy(&a_desc, &a_bits, sizeof(a_bits)); }

    V3 ReadPos(const std::uint8_t* a_v, bool a_full)
    {
        if (a_full) {
            const float* f = reinterpret_cast<const float*>(a_v);
            return { f[0], f[1], f[2] };
        }
        const auto* h = reinterpret_cast<const DirectX::PackedVector::HALF*>(a_v);
        return { DirectX::PackedVector::XMConvertHalfToFloat(h[0]), DirectX::PackedVector::XMConvertHalfToFloat(h[1]),
            DirectX::PackedVector::XMConvertHalfToFloat(h[2]) };
    }

    void WritePos(std::uint8_t* a_v, bool a_full, const V3& a_p)
    {
        if (a_full) {
            float* f = reinterpret_cast<float*>(a_v);
            f[0] = a_p.x;
            f[1] = a_p.y;
            f[2] = a_p.z;
            return;
        }
        auto* h = reinterpret_cast<DirectX::PackedVector::HALF*>(a_v);
        h[0] = DirectX::PackedVector::XMConvertFloatToHalf(a_p.x);
        h[1] = DirectX::PackedVector::XMConvertFloatToHalf(a_p.y);
        h[2] = DirectX::PackedVector::XMConvertFloatToHalf(a_p.z);
    }

    V3 ReadNormal(const std::uint8_t* a_b) { return { a_b[0] / 127.5f - 1.0f, a_b[1] / 127.5f - 1.0f, a_b[2] / 127.5f - 1.0f }; }
    void WriteNormal(std::uint8_t* a_b, const V3& a_n)
    {
        auto q = [](float x) { return static_cast<std::uint8_t>(std::clamp(std::lround((x + 1.0f) * 127.5f), 0L, 255L)); };
        a_b[0] = q(a_n.x);
        a_b[1] = q(a_n.y);
        a_b[2] = q(a_n.z);
    }

    // ------------------------------------------------------------------------------------------------ a rippling shape
    // One impact on one shape: when, how strong, and the wave centre of each lobe (Regions.h) - lobes says which are set
    // (the regions the shape had when it fired: a wave carried over to a shape set up with other regions skips the rest).
    struct Event
    {
        float                  t0{ 0 }, s{ 1 };
        std::array<V3, kLobes> c{};
        std::uint8_t           lobes{ 0 };
    };

    // how a shape shows the shading bands
    enum class Colour
    {
        kNone,    // no shading (outline / tilted normals only)
        kOwn,     // its own vertex colours, the shader already uses them
        kFlag,    // its own white vertex colours: the shader's vertex colour flag is set while it ripples
        kLayer    // no vertex colours: colours in the position's unused w, in the drawn copy only, while it ripples
    };

    using VertexBufferRef = Microsoft::WRL::ComPtr<ID3D11Buffer>;

    struct SwappedBlock
    {
        Tri*                tri;
        const std::uint8_t* raw;
        VertexBufferRef     original;
    };

    struct ObservedColour
    {
        RE::NiPointer<RE::BSGeometry>       geometry;
        RE::NiPointer<RE::BSShaderProperty> shader;
    };

    struct RShape
    {
        RE::NiPointer<RE::BSGeometry>      geom;
        RE::NiPointer<RE::NiSkinPartition> part;
        std::string                        name, who;   // the shape's name, the woman's name (for the log)
        RE::FormID                         owner{ 0 };
        // the mesh as it was set up (partition 0's data block)
        const std::uint8_t* raw{ nullptr };
        std::uint64_t       desc{ 0 };
        ID3D11Buffer*       vb{ nullptr };
        std::uint32_t       vcount{ 0 }, stride{ 0 }, bytes{ 0 };
        bool                fullPrec{ false }, writeN{ false }, msn{ false };
        int                 nOff{ -1 }, cOff{ -1 };
        Colour              colour{ Colour::kNone };
        Colour              built{ Colour::kNone };   // what the setup chose: a shape that lost its bands since is set up anew
        ColourLayout        layout;    // kLayer: the same layout with the colour in the position's w (AliasColour)
        bool                shared{ false };   // another woman draws from the same mesh: never rippled
        // while it ripples
        bool                                swapped{ false };
        bool                                layered{ false };  // kLayer: the data blocks carry the colour layout now
        ID3D11Buffer*                       orig{ nullptr };   // the buffer the game drew from
        VertexBufferRef                     mine;             // our copy, the one drawn (video memory)
        VertexBufferRef                     upload;           // where each frame's data is written, copied into mine on the GPU
        std::vector<SwappedBlock>           blocks;
        RE::NiPointer<RE::NiAVObject>       top;               // her 3D's root (the scan's): copies of her meshes live under it
        // other geometries under her 3D that draw our blocks with a vertex colour flag on (a RaceMenu overlay built while
        // she rippled copies her shader's flags): BeforeRender takes their flag off should their blocks lose the colours
        std::vector<ObservedColour>          flagged;
        RE::NiPointer<RE::BSShaderProperty> flagProp;          // the shader whose vertex colour flag we set
        RE::NiPointer<RE::BSShaderProperty> passProp;          // Debug: the shader whose rebuilt render passes are logged
        int                                 passLog{ 0 };      //   in this many frames
        const std::uint8_t*                 curRaw{ nullptr }; // the data / layout drawn from now
        std::uint32_t                       curStride{ 0 }, curBytes{ 0 };
        int                                 curCOff{ -1 };
        // ripple data: per ripple vertex its first lobe (cheek = 0 / 1 for the butt) and weight, a second lobe and weight
        // where two regions overlap (kNoLobe: none), whether it may take an impact's wave centre for its lobe
        std::vector<std::uint32_t> idx;
        std::vector<float>         w, w2;
        std::vector<std::uint8_t>  cheek, lobe2, hit;
        std::vector<V3>            P, N, Nst;   // rest position, welded normal, stored normal
        std::array<V3, kLobes>     fallback{};  // each lobe's wave centre when no impact point is near it
        std::array<float, kLobes>  lobeR{};     // each lobe's radius: an impact further than this starts at the fallback
        std::uint8_t               lobes{ 0 };  // the lobes this shape has (bit per lobe)
        V3                         mid{};
        float                      sep{ 0 }, R{ 0 };
        float                      scale{ 1.0f };       // her butt's size against 3BA's, measured on this mesh (BuildShape)
        bool                       skin{ false };       // drawn with the skin-tint shader (her body, not clothing)
        float                      waveScale{ 1.0f };   // the butt's and thighs' wave size: her biggest mesh's scale (ScanShapes)
        std::uint32_t              pelvisIdx{ 0 };
        RE::NiPointer<RE::NiAVObject> pelvis;   // her skeleton's pelvis node this shape is drawn with (ResolveBone)
        RE::NiTransform            pelvisS2B;
        std::vector<Event>         events;
        std::vector<float>         radialSamples;
        std::shared_ptr<const MeshTopology> topology;
    };

    // the skin partitions of her skinned geometries and the vertex buffers they draw from (sorted, distinct)
    struct MeshUse
    {
        std::vector<const void*> parts, buffers;
        // RaceMenu / NiOverride overlay geometries among them ("[Ovl" / "[SOvl"): name, vertex count (0: not skinned)
        std::vector<std::pair<std::string, std::uint32_t>> overlays;
    };

    struct Tracked
    {
        RE::ActorHandle                      handle;
        RE::FormID                           id{ 0 };
        std::string                          name;
        RE::NiAVObject*                      root{ nullptr };
        std::vector<std::unique_ptr<RShape>> shapes;
        std::vector<const void*>             skinned;   // partitions at the last scan (outfit change check)
        MeshUse                              use;       // what her 3D draws from now (shared mesh check)
        bool                                 seen{ false }, rescan{ false }, sharedLogged{ false };
        std::string                          overlayLine;   // her RaceMenu / NiOverride overlays as last logged
        std::string                          ruleLine;  // the last decision logged for her
        // detection
        RE::FormID     partner{ 0 };
        std::string    partnerName;
        float          partnerSince{ 0.0f };
        StrokeDetector strokes;       // the distance to that partner and his thrusts
        ContactGate    landings;      // motion detection: where his recent thrusts landed
        ImpactTiming   timing;        // which of his thrusts / impact sounds ripple
        V3             landContact;   // where his last thrust landed (world) and how: for a sound right after it
        Stroke         landStroke;
        float          lastImpact{ -100.0f };
        SettleTimer    settle;        // the soft wobble once his thrusts stop
        // calibration log
        float statT{ 0 }, statMin{ 1e9f }, statMax{ 0 }, statPeak{ 0 };
        int   statImpacts{ 0 }, statStrokes{ 0 }, statSkipped{ 0 };
    };

    struct Partner
    {
        RE::FormID                    id{ 0 };
        std::string                   name;
        RE::NiPointer<RE::NiAVObject> contact, pelvis;
    };

    std::vector<std::unique_ptr<Tracked>>                tracked;
    std::vector<Partner>                                 partners;
    std::vector<std::pair<VertexBufferRef, std::uint64_t>> graveyard;   // released a few frames after use
    std::unordered_set<std::string>                      layerLogged; // shapes whose colour layer was announced
    std::unordered_set<std::string>                      brokenLogged; // shapes whose broken vertex data was announced
    std::uint64_t                                        frameNo{ 0 };
    Clock::time_point                                    startTime = Clock::now(), lastRefresh{}, lastFrame{};
    std::atomic<bool>                                    testRequested{ false };

    float Now() { return std::chrono::duration<float>(Clock::now() - startTime).count(); }

    std::size_t ExecutableBytes(std::uintptr_t a_address, std::uintptr_t a_imageBase = 0)
    {
        MEMORY_BASIC_INFORMATION info{};
        constexpr DWORD execute = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (!a_address || !VirtualQuery(reinterpret_cast<const void*>(a_address), &info, sizeof(info)) || info.State != MEM_COMMIT ||
            (info.Protect & PAGE_GUARD) || !(info.Protect & execute) ||
            (a_imageBase && reinterpret_cast<std::uintptr_t>(info.AllocationBase) != a_imageBase)) return 0;
        const auto end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
        return end > a_address ? end - a_address : 0;
    }

    // Reject both an absent ID and an address outside the expected image region before a hook uses it.
    std::uintptr_t GameAddress(std::uint64_t a_id, REL::Segment::Name a_section, std::size_t a_bytes)
    {
        const auto offset = REL::IDDatabase::get().find_offset(a_id);
        if (!offset || !*offset) return 0;
        const auto& module = REL::Module::get();
        if (a_section == REL::Segment::textx) {
            // Some executables have more than one section named .text. Check the mapped page instead of the name.
            const auto address = module.base() + *offset;
            return address >= module.base() && ExecutableBytes(address, module.base()) >= a_bytes ? address : 0;
        }
        const auto section = module.segment(a_section);
        if (!section.address() || *offset < section.offset() || a_bytes > section.size() ||
            *offset - section.offset() > section.size() - a_bytes) return 0;
        return section.address() + (*offset - section.offset());
    }

    const char* NameOf(RE::Actor* a_actor)
    {
        const char* nm = a_actor ? a_actor->GetDisplayFullName() : nullptr;
        return nm && *nm ? nm : "?";
    }

    // ------------------------------------------------------------------------------------------------ buffer swap
    // The data blocks (TriShapes) of a partition as they are now: its partitions' blocks, distinct.
    void AddTris(const RE::NiSkinPartition* a_part, std::vector<Tri*>& a_out)
    {
        if (!a_part) return;
        for (std::uint32_t i = 0; i < a_part->numPartitions; ++i)
            if (auto* t = a_part->partitions[i].buffData; t && std::find(a_out.begin(), a_out.end(), t) == a_out.end()) a_out.push_back(t);
    }

    // every data block this shape's geometry and partition hold now: the partition's, the geometry's renderer data
    std::vector<Tri*> CurrentTris(const RShape& a_s)
    {
        std::vector<Tri*> out;
        AddTris(a_s.part.get(), out);
        if (a_s.geom)
            if (auto* rd = a_s.geom->GetGeometryRuntimeData().rendererData; rd && std::find(out.begin(), out.end(), rd) == out.end())
                out.push_back(rd);
        return out;
    }

    Tri* FirstTri(const RShape& a_s)
    {
        auto* part = a_s.part.get();
        return part && part->numPartitions ? part->partitions[0].buffData : nullptr;
    }

    bool Holds(const std::vector<Tri*>& a_list, const Tri* a_t) { return std::find(a_list.begin(), a_list.end(), a_t) != a_list.end(); }

    // A skinned decal (blood splatter on her body): its skin data is not laid out as a mesh's - its bone list and blocks
    // must never be read (reading its bones' names crashed the game). It never ripples and is never looked into.
    bool IsDecal(RE::BSGeometry* a_g) { return a_g && a_g->AsSkinnedDecalTriShape() != nullptr; }

    // Every geometry under her 3D root a_top but a_skip (and skinned decals), with its partition and data blocks (RaceMenu /
    // NiOverride overlays share the body's blocks; effect shader membranes and refits copy the geometry):
    // a_fn(geometry, partition, blocks).
    template <class F>
    void ForOtherDrawers(RE::NiAVObject* a_top, const RE::BSGeometry* a_skip, bool a_collectTris, F&& a_fn)
    {
        if (!a_top) return;
        RE::BSVisit::TraverseScenegraphGeometries(a_top, [&](RE::BSGeometry* g) {
            if (g == a_skip || IsDecal(g)) return RE::BSVisit::BSVisitControl::kContinue;
            auto&             grd = g->GetGeometryRuntimeData();
            auto*             skin = grd.skinInstance.get();
            auto*             part = skin ? skin->skinPartition.get() : nullptr;
            std::vector<Tri*> ts;
            if (a_collectTris) {
                AddTris(part, ts);
                if (auto* rd = grd.rendererData; rd && !Holds(ts, rd)) ts.push_back(rd);
            }
            a_fn(g, part, ts);
            return RE::BSVisit::BSVisitControl::kContinue;
        });
    }

    // The vertex colour flag sits on the geometry's shader, which every partition of it is drawn with. So the colour
    // layer (and setting the flag) needs the whole geometry to be one mesh: every partition's data block the same
    // vertex buffer, vertex data and layout as partition 0's, and the renderer data too when it draws from that buffer.
    // Partitions with their own copies or buffers would be drawn with the flag and a layout without colours.
    bool OneDataBlock(RE::BSGeometry* a_geom, const RE::NiSkinPartition* a_part)
    {
        const Tri* bd0 = a_part && a_part->numPartitions ? a_part->partitions[0].buffData : nullptr;
        if (!bd0) return false;
        const auto twin = [&](const Tri* a_t) {
            return a_t->vertexBuffer == bd0->vertexBuffer && a_t->rawVertexData == bd0->rawVertexData && DescBits(a_t->vertexDesc) == DescBits(bd0->vertexDesc);
        };
        for (std::uint32_t i = 1; i < a_part->numPartitions; ++i) {
            const Tri* t = a_part->partitions[i].buffData;
            if (!t || !twin(t)) return false;
        }
        if (a_geom)
            if (const Tri* rd = a_geom->GetGeometryRuntimeData().rendererData; rd && rd->vertexBuffer == bd0->vertexBuffer && !twin(rd)) return false;
        return true;
    }

    // What makes a geometry fail OneDataBlock, for the log (softbody bodies split into many partitions): how many of its
    // partitions' blocks draw another vertex buffer, other vertex data or another layout than partition 0's, and the
    // renderer data's own block
    std::string BlocksDiffer(RE::BSGeometry* a_geom, const RE::NiSkinPartition* a_part)
    {
        const Tri* bd0 = a_part && a_part->numPartitions ? a_part->partitions[0].buffData : nullptr;
        if (!bd0) return "no data block";
        std::uint32_t none = 0, vb = 0, raw = 0, desc = 0;
        for (std::uint32_t i = 1; i < a_part->numPartitions; ++i) {
            const Tri* t = a_part->partitions[i].buffData;
            if (!t) {
                ++none;
                continue;
            }
            vb += t->vertexBuffer != bd0->vertexBuffer;
            raw += t->rawVertexData != bd0->rawVertexData;
            desc += DescBits(t->vertexDesc) != DescBits(bd0->vertexDesc);
        }
        std::string rdText = "none";
        if (const Tri* rd = a_geom ? a_geom->GetGeometryRuntimeData().rendererData : nullptr)
            rdText = std::format("{}{}{}", rd->vertexBuffer == bd0->vertexBuffer ? "same buffer" : "other buffer",
                rd->rawVertexData == bd0->rawVertexData ? ", same data" : ", other data",
                DescBits(rd->vertexDesc) == DescBits(bd0->vertexDesc) ? ", same layout" : ", other layout");
        return std::format("{} partitions - other buffer {}, other data {}, other layout {}, no block {}; renderer data: {}", a_part->numPartitions, vb,
            raw, desc, none, rdText);
    }

    // The vertex colour flag of a live shader. The property keeps the render passes it built - the lighting technique,
    // vertex colours included, is fixed in them - until its lastRenderPassState stops matching. The game's own
    // BSShaderProperty::SetFlags marks them stale (INT_MAX) whenever a bit changes; a plain bit write would leave the
    // old passes drawing. Tick runs after the frame's render, so the next render builds the passes anew before it draws.
    void SetVertexColours(RE::BSShaderProperty* a_sp, bool a_on)
    {
        if (a_on)
            a_sp->flags.set(RE::BSShaderProperty::EShaderPropertyFlag::kVertexColors);
        else
            a_sp->flags.reset(RE::BSShaderProperty::EShaderPropertyFlag::kVertexColors);
        a_sp->lastRenderPassState = (std::numeric_limits<std::int32_t>::max)();
    }

    // Debug: log the shader's render passes a couple of frames from now (after the render has rebuilt them)
    void WatchPasses(RShape& a_s, RE::BSShaderProperty* a_sp)
    {
        if (!cfg.debug || !a_sp) return;
        a_s.passProp.reset(a_sp);
        a_s.passLog = 2;
    }

    // The colour layer's colours, white (no darkening, opaque: the shaders read the alpha too), on a_count vertices.
    void PaintWhite(std::uint8_t* a_data, std::uint32_t a_count, std::uint32_t a_stride, std::uint32_t a_colourOffset)
    {
        for (std::uint32_t v = 0; v < a_count; ++v) std::memset(a_data + static_cast<std::size_t>(v) * a_stride + a_colourOffset, 0xFF, kColourSize);
    }

    // Every block of a partition carries vertex colours in its layout: a shader with the vertex colour flag may draw it.
    bool HasColours(const RE::NiSkinPartition* a_part)
    {
        if (!a_part || !a_part->numPartitions) return false;
        for (std::uint32_t i = 0; i < a_part->numPartitions; ++i)
            if (const Tri* t = a_part->partitions[i].buffData; !t || !HasAttribute(DescBits(t->vertexDesc), Attribute::kColour)) return false;
        return true;
    }

    RE::NiSkinPartition* PartitionOf(const RE::BSGeometry* a_g)
    {
        auto* skin = a_g ? a_g->GetGeometryRuntimeData().skinInstance.get() : nullptr;
        return skin ? skin->skinPartition.get() : nullptr;
    }

    // A copy of her body (a geometry under her 3D drawing her body's partition - ours, or the one her geometry draws
    // now): its vertex colour flag, if a copy of hers, goes off when the blocks it draws have no colours, and with
    // a_layerGoing also when it draws our partition (its colours go with the layer). Our own flag is flagProp's.
    void DropCopiedFlag(RE::BSGeometry* a_g, const RE::NiSkinPartition* a_part)
    {
        auto* sp = a_g ? ShaderProp(a_g) : nullptr;
        if (!sp || !sp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexColors)) return;
        if (!HasColours(a_part)) SetVertexColours(sp, false);
    }

    // Put the shape back the way the game set it up, in this order: the vertex colour flags first - ours, and any that
    // a copy of her mesh took over from her shader while she rippled (a RaceMenu overlay built meanwhile copies its
    // flags) - so no shader ever reads colours from a block without them (a vertex shader that reads colours meeting a
    // layout without them gets no input layout, and the game keeps that failure for the session); then the original
    // buffer and layout on every block that still draws from our buffer; then our buffer goes. Her vertex data, her skin
    // partition's layouts and her geometry's layout were never changed (AliasColour): nothing else goes back.
    // What someone else put in since is left alone, and what may have changed hands is kept rather than freed: a leak
    // is safe, a double free is not.
    void Restore(RShape& a_s)
    {
        if (!a_s.swapped) return;
        const bool layer = a_s.layered;
        const auto layout = a_s.layout;
        const auto current = CurrentTris(a_s);
        const auto ours = [&](const SwappedBlock& a_b) {
            return Holds(current, a_b.tri) && AsD3D(a_b.tri->vertexBuffer) == a_s.mine.Get() && a_b.tri->rawVertexData == a_b.raw;
        };
        const auto losingColour = [&](const SwappedBlock& a_b) {
            return layer && ours(a_b) && DescBits(a_b.tri->vertexDesc) == layout.desc;
        };
        const bool layerGoing = std::any_of(a_s.blocks.begin(), a_s.blocks.end(), losingColour);
        if (a_s.flagProp) {
            SetVertexColours(a_s.flagProp.get(), false);
            WatchPasses(a_s, a_s.flagProp.get());
            a_s.flagProp.reset();
        }

        bool heldMine = false;
        ForOtherDrawers(a_s.top.get(), nullptr, true, [&](RE::BSGeometry* g, auto*, const auto& ts) {
            bool losesLayer = false;
            for (const Tri* t : ts) {
                if (AsD3D(t->vertexBuffer) != a_s.mine.Get()) continue;
                const auto block = std::find_if(a_s.blocks.begin(), a_s.blocks.end(), [t](const auto& a_b) { return a_b.tri == t; });
                if (block == a_s.blocks.end()) {
                    heldMine = true;
                } else if (losingColour(*block)) {
                    losesLayer = true;
                }
            }
            if (losesLayer)
                if (auto* sp = ShaderProp(g); sp && sp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexColors))
                    SetVertexColours(sp, false);
        });
        for (auto& observed : a_s.flagged) {
            auto* g = observed.geometry.get();
            auto* sp = g ? ShaderProp(g) : nullptr;
            if (!sp || sp != observed.shader.get()) continue;
            const auto* part = PartitionOf(g);
            if (layerGoing && part == a_s.part.get()) {
                if (sp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexColors)) SetVertexColours(sp, false);
            } else {
                DropCopiedFlag(g, part);
            }
        }
        a_s.flagged.clear();

        const bool intact = std::all_of(a_s.blocks.begin(), a_s.blocks.end(), [&](const auto& a_b) {
            return ours(a_b) && (!layer || DescBits(a_b.tri->vertexDesc) == layout.desc);
        });
        for (auto& block : a_s.blocks) {
            if (!ours(block)) continue;
            if (losingColour(block)) SetDescBits(block.tri->vertexDesc, a_s.desc);
            block.tri->vertexBuffer = AsRE(block.original.Detach());
            a_s.mine->Release();   // this slot no longer owns a reference to the ripple buffer
        }

        // Copies that still own the ripple buffer should show the rest shape when its source is still valid.
        if (heldMine && intact && a_s.mine && a_s.upload && a_s.raw && FirstTri(a_s) && FirstTri(a_s)->rawVertexData == a_s.raw)
            if (auto* ctx = Context()) {
                D3D11_MAPPED_SUBRESOURCE m{};
                if (SUCCEEDED(ctx->Map(a_s.upload.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) {
                    std::memcpy(m.pData, a_s.raw, a_s.bytes);
                    if (layer) PaintWhite(static_cast<std::uint8_t*>(m.pData), a_s.vcount, a_s.stride, layout.colourOffset);
                    ctx->Unmap(a_s.upload.Get(), 0);
                    ctx->CopyResource(a_s.mine.Get(), a_s.upload.Get());
                }
            }
        a_s.upload.Reset();
        a_s.orig = nullptr;
        a_s.blocks.clear();   // release the parked original references that could not go back to a slot
        a_s.curRaw = nullptr;
        a_s.swapped = false;
        a_s.layered = false;
        // Only our CreateBuffer reference is retired. Each renderer block owns any reference it still uses.
        graveyard.emplace_back(std::move(a_s.mine), frameNo);
    }

    // Swap in the private drawing buffer without releasing the original references parked for restoration.
    bool SwapIn(RShape& a_s)
    {
        if (a_s.swapped) return true;
        auto* dev = Device();
        auto* bd0 = FirstTri(a_s);
        if (!dev || !bd0 || !bd0->vertexBuffer || bd0->rawVertexData != a_s.raw || DescBits(bd0->vertexDesc) != a_s.desc) return false;
        // the colour layer and the flag need the whole geometry to be one mesh (OneDataBlock): a partition split up
        // since the scan (another plugin gave its partitions their own data) ripples without the shading bands
        if ((a_s.colour == Colour::kLayer || a_s.colour == Colour::kFlag) && !OneDataBlock(a_s.geom.get(), a_s.part.get())) {
            SKSE::log::info("'{}' of {}: its partitions no longer share one data block - it ripples without shading bands", a_s.name, a_s.who);
            a_s.colour = Colour::kNone;
        }
        ID3D11Buffer* origVB = AsD3D(bd0->vertexBuffer);
        const auto&   L = a_s.layout;
        // every block that still draws from the original
        std::vector<Tri*> tris;
        for (auto* t : CurrentTris(a_s))
            if (AsD3D(t->vertexBuffer) == origVB) tris.push_back(t);
        if (tris.empty()) return false;   // cannot happen (block 0 matched)
        // the colour layout goes on every one of them or on none: each still the game's (her data, her layout), and
        // every partition drawing one of them - a block left without it would be drawn by a shader reading colours
        bool layered = a_s.colour == Colour::kLayer;
        if (layered) {
            for (const auto* t : tris)
                if (t->rawVertexData != a_s.raw || DescBits(t->vertexDesc) != a_s.desc) layered = false;
            for (std::uint32_t i = 0; i < a_s.part->numPartitions; ++i)
                if (!Holds(tris, a_s.part->partitions[i].buffData)) layered = false;
            if (!layered) {
                SKSE::log::info("'{}' of {}: not every data block can take the colour layer - it ripples without shading bands", a_s.name, a_s.who);
                a_s.colour = Colour::kNone;
            }
        }
        // the first frame's data: hers, with white colours in the layer
        std::vector<std::uint8_t> first;
        const std::uint8_t*       data = a_s.raw;
        if (layered) {
            first.assign(a_s.raw, a_s.raw + a_s.bytes);
            PaintWhite(first.data(), a_s.vcount, a_s.stride, L.colourOffset);
            data = first.data();
        }
        // Two buffers: the one drawn lives in video memory (DEFAULT), so every draw of her body - and of each copy of it,
        // RaceMenu overlays, in every render pass - reads it there; each frame's data is written to the upload buffer
        // (DYNAMIC) and copied into it once on the GPU. (A DYNAMIC buffer drawn directly is read across the bus by
        // every one of those draws: frames several ms slower with many overlays.)
        const std::uint32_t bytes = a_s.bytes;
        D3D11_BUFFER_DESC   bd{};
        bd.ByteWidth = bytes;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA sd{ data, 0, 0 };
        VertexBufferRef        mine;
        if (FAILED(dev->CreateBuffer(&bd, &sd, mine.GetAddressOf())) || !mine) {
            SKSE::log::error("'{}' of {}: could not create a vertex buffer ({} bytes)", a_s.name, a_s.who, bytes);
            return false;
        }
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        VertexBufferRef upload;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, upload.GetAddressOf())) || !upload) {
            SKSE::log::error("'{}' of {}: could not create an upload buffer ({} bytes)", a_s.name, a_s.who, bytes);
            return false;
        }

        // our buffer on every block, the colour layout with it (the flag is still off and nothing draws now: Tick runs
        // after the frame's render, on the main thread). Each block holds its own reference, as the game's own blocks
        // do: a block the engine destroys or rebuilds releases its reference, never the others'. Ours (for Draw) is the
        // one CreateBuffer gave.
        a_s.blocks.reserve(tris.size());
        for (auto* t : tris) {
            auto& block = a_s.blocks.emplace_back(SwappedBlock{ t, t->rawVertexData, {} });
            block.original.Attach(AsD3D(t->vertexBuffer));   // transfer the slot's reference to the restoration record
            mine->AddRef();
            t->vertexBuffer = AsRE(mine.Get());
            if (layered) SetDescBits(t->vertexDesc, L.desc);
        }
        a_s.orig = origVB;
        a_s.mine = std::move(mine);
        a_s.upload = std::move(upload);
        a_s.layered = layered;
        a_s.curRaw = a_s.raw;
        a_s.curStride = a_s.stride;
        a_s.curCOff = layered ? static_cast<int>(L.colourOffset) : a_s.cOff;
        a_s.curBytes = bytes;
        a_s.swapped = true;
        // LAST: the shader reads vertex colours only once every block holds them (its passes are rebuilt with them by
        // the next render, SetVertexColours)
        if (layered || a_s.colour == Colour::kFlag) {
            auto* sp = LightingProp(a_s.geom.get());
            if (sp && !sp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexColors)) {
                SetVertexColours(sp, true);
                a_s.flagProp.reset(sp);
                WatchPasses(a_s, sp);
            }
        }
        if (layered && layerLogged.insert(std::format("{:08X}/{}", a_s.owner, a_s.name)).second)
            SKSE::log::info("'{}' of {}: colour layer added for the ripple (in the copy the game draws, layout size unchanged: stride {})", a_s.name, a_s.who,
                a_s.stride);
        if (cfg.debug)
            SKSE::log::info("  '{}': rippling - vertex buffer swapped on {} data block(s){}", a_s.name, a_s.blocks.size(),
                a_s.flagProp ? ", vertex colour flag set" : "");
        return true;
    }

    void FlushGraveyard(bool a_all)
    {
        std::erase_if(graveyard, [&](const auto& g) { return a_all || frameNo - g.second > 3; });
    }

    // the shape is still the one the game draws, from the same skin partition and data we set up
    bool StillValid(const RShape& a_s)
    {
        auto* g = a_s.geom.get();
        if (!g || !g->parent) return false;
        auto* skin = g->GetGeometryRuntimeData().skinInstance.get();
        if (!skin || skin->skinPartition.get() != a_s.part.get()) return false;
        auto* bd0 = FirstTri(a_s);
        if (!bd0) return false;
        if (!a_s.swapped) return bd0->vertexBuffer && bd0->rawVertexData == a_s.raw && DescBits(bd0->vertexDesc) == a_s.desc;
        // swapped: block 0 still draws our buffer from the data we copy every frame (Draw reads it), in our layout
        const std::uint64_t desc = a_s.layered ? a_s.layout.desc : a_s.desc;
        const auto          ours = [&](const Tri* a_t) {
            return a_t && AsD3D(a_t->vertexBuffer) == a_s.mine.Get() && a_t->rawVertexData == a_s.curRaw && DescBits(a_t->vertexDesc) == desc;
        };
        if (!ours(bd0)) return false;
        // with the colour layer or our vertex colour flag: every partition still draws that mesh (none was rebuilt
        // without colours)
        if (a_s.layered || a_s.flagProp)
            for (std::uint32_t i = 1; i < a_s.part->numPartitions; ++i)
                if (!ours(a_s.part->partitions[i].buffData)) return false;
        return true;
    }

    // ------------------------------------------------------------------------------------------------ shape setup
    // A skinned shape with fewer vertices is an accessory (a strap, a buckle), not a body or a garment worth rippling.
    constexpr std::uint32_t kMinShapeVertices = 300;
    // A shape with fewer vertices inside the rippling area covers too little of the buttocks to show a wave.
    constexpr std::size_t kMinRippleVertices = 40;

    // Her 3D as it is now (ScanShapes): every object a walk of it reaches plus the bones the ripple wants as the game's
    // own search finds them (on setups without RaceMenu the walk misses some of her skeleton's nodes), and each one's
    // world transform's address
    struct Her3D
    {
        std::unordered_set<const RE::NiAVObject*>                       live;
        std::unordered_map<const RE::NiTransform*, RE::NiAVObject*>     byWorld;
    };

    // Which node of her 3D a skin bone is, and its name. A skin instance holds two lists per bone: the bone (bones) and
    // the world transform the game draws the bone's vertices with (boneWorldTransforms). Where RaceMenu runs, both are
    // her skeleton's node. Without it a bone's entry can be a node that is gone (its name cleared) while the game still
    // draws with her skeleton's node's transform - seen for 3BA's butt bones and even vanilla glove fingers. So:
    //   kList   - the bone entry is a node of her 3D: read as usual;
    //   kRender - else the transform entry is the world transform of a node of her 3D (found by its ADDRESS: the
    //             entry is never followed) - that node is the bone;
    //   kNamed  - else only the bone entry's name, copied by Safe::NameAt (committed memory, SEH): it tells which bone
    //             INDEX this is (the bind pose comes from the skin data); the node is never kept or read again;
    //   kNone   - none of these.
    enum class BoneVia : std::uint8_t { kNone, kList, kRender, kNamed };
    struct BoneRef
    {
        const char*     name = nullptr;   // a_buf or the live node's name
        RE::NiAVObject* node = nullptr;   // the node of her 3D (kList / kRender), else nullptr
        BoneVia         via = BoneVia::kNone;
    };
    BoneRef ResolveBone(const RE::NiSkinInstance* a_skin, std::uint32_t a_i, const Her3D& a_her, char (&a_buf)[64])
    {
        BoneRef     r;
        auto* const bone = a_skin->bones ? a_skin->bones[a_i] : nullptr;
        if (bone && a_her.live.contains(bone)) {
            r.node = bone;
            r.via = BoneVia::kList;
        } else if (const auto* w = a_skin->boneWorldTransforms ? a_skin->boneWorldTransforms[a_i] : nullptr; w) {
            if (const auto it = a_her.byWorld.find(w); it != a_her.byWorld.end()) {
                r.node = it->second;
                r.via = BoneVia::kRender;
            }
        }
        if (r.node) {
            r.name = r.node->name.c_str();
            return r;
        }
        if (bone && Safe::NameAt(bone, 0x10, a_buf)) {   // (NiObjectNET::name: the string pool's characters, no entry followed)
            r.name = a_buf;
            r.via = BoneVia::kNamed;
        }
        return r;
    }

    // a_her: her 3D as it is now (ScanShapes) - every bone is found through ResolveBone; the pelvis (read every frame)
    // must be a node of her 3D
    std::unique_ptr<RShape> BuildShape(RE::BSGeometry* a_geom, const Tracked& a_t, const Her3D& a_her,
        std::span<const std::shared_ptr<const MeshTopology>> a_previousTopologies)
    {
        if (a_geom->GetFlags().any(RE::NiAVObject::Flag::kHidden)) return nullptr;   // SMP collision helpers etc.
        if (IsDecal(a_geom)) return nullptr;   // a blood splatter on her body: never a mesh to ripple (its bones can't be read)
        // RaceMenu / NiOverride overlay slots ('Body [Ovl0]', '[SOvl0]' ...: copies of her body for paint and the like) are
        // never the shape, whatever they show: the ripple and its shading go on her body itself, and an overlay drawing
        // from the body's own data blocks moves with it. (An overlay as the shape left her skin without the shading bands.)
        if (const char* nm = a_geom->name.c_str(); nm && *nm) {
            const std::string n = Lowered(nm);
            if (n.find("[ovl") != std::string::npos || n.find("[sovl") != std::string::npos) return nullptr;
        }
        auto& grd = a_geom->GetGeometryRuntimeData();
        auto* skin = grd.skinInstance.get();
        if (!skin || !skin->skinData || !skin->skinPartition || !skin->bones) return nullptr;
        auto* part = skin->skinPartition.get();
        if (part->numPartitions == 0 || part->vertexCount < kMinShapeVertices) return nullptr;
        auto* bd0 = part->partitions[0].buffData;
        if (!bd0 || !bd0->rawVertexData || !bd0->vertexBuffer) return nullptr;

        int  iL = -1, iR = -1, iP = -1;
        auto nb = BoneCount(skin->skinData.get());
        // the optional regions' bones (3BA / BHUNP / UBE physics bones): back of the thighs, belly, breasts (the deepest
        // breast bone the body has)
        static constexpr std::array<const char*, 5> brL{ "L Breast03", "L Breast02", "L Breast01", "NPC L Breast01", "NPC L Breast" },
            brR{ "R Breast03", "R Breast02", "R Breast01", "NPC R Breast01", "NPC R Breast" };
        struct BreastBones
        {
            int tip = -1, root = -1;
            int tipRank = 99, rootRank = -1;
        };
        std::array<BreastBones, 2> breastBones;
        int             iThL = -1, iThR = -1, iBelly = -1;
        int             viaRender = 0, viaNamed = 0;   // bones found other than through the bone list (ResolveBone)
        RE::NiAVObject* pelvisNode = nullptr;
        char            buf[64];
        for (std::uint32_t i = 0; i < nb; ++i) {
            const BoneRef b = ResolveBone(skin, i, a_her, buf);
            if (!b.name) continue;
            const char* nm = b.name;
            const auto  is = [nm](const char* a_name) { return _stricmp(nm, a_name) == 0; };
            bool        used = false;
            const auto  set = [&](int& a_idx) {
                a_idx = static_cast<int>(i);
                used = true;
            };
            if (is("NPC L Butt")) set(iL);
            else if (is("NPC R Butt")) set(iR);
            else if (is("NPC Pelvis [Pelv]")) {
                if (b.node) {   // (read every frame: only a node of her 3D)
                    set(iP);
                    pelvisNode = b.node;
                }
            } else if (is("NPC L RearThigh")) set(iThL);
            else if (is("NPC R RearThigh")) set(iThR);
            else if (is("NPC Belly")) set(iBelly);
            else {
                const auto breast = [&](BreastBones& a_bones, int a_rank) {
                    if (a_rank < a_bones.tipRank) {
                        set(a_bones.tip);
                        a_bones.tipRank = a_rank;
                    }
                    if (a_rank > a_bones.rootRank) {
                        set(a_bones.root);
                        a_bones.rootRank = a_rank;
                    }
                };
                for (int k = 0; k < static_cast<int>(brL.size()); ++k) {
                    if (is(brL[k])) breast(breastBones[0], k);
                    if (is(brR[k])) breast(breastBones[1], k);
                }
            }
            if (used && b.via == BoneVia::kRender) ++viaRender;
            if (used && b.via == BoneVia::kNamed) ++viaNamed;
        }
        if (iL < 0 || iR < 0 || iP < 0 || !pelvisNode) return nullptr;
        if (viaRender || viaNamed)
            SKSE::log::info("  shape '{}': its bone list doesn't hold her skeleton's nodes (no RaceMenu?) - {} of the bones it needs found by "
                            "the transforms the game draws with, {} by name",
                a_geom->name.c_str(), viaRender, viaNamed);

        auto s = std::make_unique<RShape>();
        s->pelvis.reset(pelvisNode);
        s->name = a_geom->name.c_str();
        s->who = a_t.name;
        s->owner = a_t.id;
        s->top.reset(a_t.root);
        s->geom.reset(a_geom);
        s->part.reset(part);
        s->raw = bd0->rawVertexData;
        s->vb = AsD3D(bd0->vertexBuffer);
        s->vcount = part->vertexCount;
        // her layout as the game set it up. A data block in our colour layout belongs to another woman's ripple right
        // now (the two share one mesh): that mesh is never rippled anyway (MarkShared), and its buffer is not the game's
        if (const auto pd = DescBits(part->partitions[0].vertexDesc); DescBits(bd0->vertexDesc) != pd)
            if (const auto a = AliasColour(pd); a && a->desc == DescBits(bd0->vertexDesc)) return nullptr;
        auto desc = bd0->vertexDesc;
        s->desc = DescBits(desc);
        s->stride = StrideOf(s->desc);
        if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || s->stride == 0) return nullptr;
        D3D11_BUFFER_DESC bufferDesc{};
        s->vb->GetDesc(&bufferDesc);
        if (s->vcount > bufferDesc.ByteWidth / s->stride) return nullptr;
        s->bytes = s->vcount * s->stride;
        if (!Safe::Readable(s->raw, s->bytes)) return nullptr;
        // Position format from the layout itself: GetSize() counts a 16-byte (full precision) position, so the stride
        // equals it for full precision and is 8 less for half. (Skinned SSE meshes store full precision positions
        // without setting the full-precision flag.)
        if (desc.GetSize() == s->stride) {
            s->fullPrec = true;
        } else if (desc.GetSize() == s->stride + 8) {
            s->fullPrec = false;
        } else {
            SKSE::log::info("  shape '{}': unexpected vertex layout (stride {}, layout size {}) - skipped", s->name, s->stride, desc.GetSize());
            return nullptr;
        }
        if (s->stride < (s->fullPrec ? 12u : 6u)) return nullptr;
        if (desc.HasFlag(RE::BSGraphics::Vertex::VF_NORMAL)) s->nOff = static_cast<int>(OffsetOf(s->desc, Attribute::kNormal));
        if (desc.HasFlag(RE::BSGraphics::Vertex::VF_COLORS)) s->cOff = static_cast<int>(OffsetOf(s->desc, Attribute::kColour));
        // an attribute that would reach past the vertex: a layout we don't trust, that attribute is left alone
        if (s->nOff >= 0 && static_cast<std::uint32_t>(s->nOff) + 3 > s->stride) s->nOff = -1;
        if (s->cOff >= 0 && static_cast<std::uint32_t>(s->cOff) + kColourSize > s->stride) s->cOff = -1;
        bool vcFlag = false;
        if (auto* sp = ShaderProp(a_geom)) {
            s->msn = sp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kModelSpaceNormals);
            vcFlag = sp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexColors);
        }
        s->writeN = cfg.tiltNormals && s->nOff >= 0 && !s->msn;
        // skin: the game's skin-tint shader, the one bodies are drawn with
        bool skinTint = false;
        if (auto* light = LightingProp(a_geom); light && light->material)
            skinTint = static_cast<RE::BSLightingShaderMaterialBase*>(light->material)->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGenRGBTint;
        s->skin = skinTint;

        // How the shading bands are shown. A colour layer or the vertex colour flag is added only where the outline
        // would otherwise be the only cue - skin and model-space normal maps; clothing with ordinary normal maps shows
        // the wave in its tilted normals - and only when every partition draws one mesh (OneDataBlock).
        std::string colourText;
        const bool  bands = s->msn || skinTint;
        if (!cfg.shading) {
            colourText = "off (Shading = 0)";
        } else if (s->cOff >= 0 && vcFlag) {
            s->colour = Colour::kOwn;
            colourText = "shading bands";
        } else if (!bands) {
            colourText = s->writeN ? "none (tangent-space normals: tilted normals instead)" : "none (tangent-space normal map)";
        } else if (!OneDataBlock(a_geom, part)) {
            colourText = std::format("none (several data blocks: {})", BlocksDiffer(a_geom, part));
        } else if (s->cOff >= 0) {
            // the shader ignores them: switching it on while she ripples must not show, so they must be white
            bool white = true;
            for (std::uint32_t v = 0; v < s->vcount && white; ++v) {
                const auto* c = s->raw + static_cast<std::size_t>(v) * s->stride + s->cOff;
                white = c[0] == 0xFF && c[1] == 0xFF && c[2] == 0xFF && c[3] == 0xFF;
            }
            if (!cfg.addColourLayer) {
                colourText = "present, shader flag off (AddColourLayer = 0)";
            } else if (!white) {
                colourText = "present but not white, shader flag off - no shading";
            } else {
                s->colour = Colour::kFlag;
                colourText = "shading bands (vertex colour flag set while rippling)";
            }
        } else if (!cfg.addColourLayer) {
            colourText = "none (AddColourLayer = 0)";
        } else if (!s->msn) {
            // the colour layer sits in the position's w, which only the model-space-normal shaders leave unread
            colourText = "none (tangent-space normals: no room for a colour layer)";
        } else if (auto L = AliasColour(s->desc); !L || !s->fullPrec) {
            colourText = "none (layout not supported for a colour layer)";
        } else if (!g_renderHooked) {
            colourText = "none (the check before each render is not in - see the render hook line)";
        } else {
            s->colour = Colour::kLayer;
            s->layout = *L;
            colourText = std::format("shading bands (colour layer while rippling, stride {} kept)", s->stride);
        }
        s->built = s->colour;

        // rest positions and welded normals from the engine's own vertex data and triangles
        std::vector<V3> pos(s->vcount);
        for (std::uint32_t v = 0; v < s->vcount; ++v) pos[v] = ReadPos(s->raw + static_cast<std::size_t>(v) * s->stride, s->fullPrec);
        // vertex data that can't be a mesh (another mod's copy of it went wrong): never rippled, never uploaded again
        constexpr float kFar = 10000.0f;
        if (auto bad = std::find_if(pos.begin(), pos.end(), [](const V3& p) {
                return !(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) || std::fabs(p.x) > kFar || std::fabs(p.y) > kFar ||
                       std::fabs(p.z) > kFar;
            });
            bad != pos.end()) {
            if (brokenLogged.insert(std::format("{:08X}/{}", s->owner, s->name)).second)
                SKSE::log::warn("  shape '{}': its vertex data looks broken (vertex {} at {}, {}, {}) - skipped", s->name, bad - pos.begin(), bad->x,
                    bad->y, bad->z);
            return nullptr;
        }
        std::unordered_map<std::uint64_t, std::uint32_t> weld;
        weld.reserve(s->vcount);
        std::vector<std::uint32_t>                       wid(s->vcount);
        for (std::uint32_t v = 0; v < s->vcount; ++v) {
            auto          q = [](float x) { return static_cast<std::uint64_t>(std::llround(x * 1000.0) + (1LL << 20)) & 0x1FFFFF; };
            std::uint64_t key = q(pos[v].x) | (q(pos[v].y) << 21) | (q(pos[v].z) << 42);
            wid[v] = weld.try_emplace(key, static_cast<std::uint32_t>(weld.size())).first->second;
        }
        std::vector<V3> acc(weld.size(), V3{ 0, 0, 0 });
        std::size_t     tris = 0;
        // Keep temporary views of the index buffers only while setting up this shape.
        const bool fadeEdges = cfg.allAround && skinTint;
        std::vector<MeshTopology::IndexBuffer> indices;
        if (fadeEdges) indices.reserve(part->numPartitions);
        for (std::uint32_t i = 0; i < part->numPartitions; ++i) {
            const auto& pt = part->partitions[i];
            // the index data the game draws with (global indices into the shared vertex buffer)
            const std::uint16_t* tl = pt.buffData && pt.buffData->rawIndexData ? pt.buffData->rawIndexData : pt.triList;
            if (!tl) continue;
            if (fadeEdges && pt.triangles) indices.emplace_back(tl, static_cast<std::size_t>(pt.triangles) * 3);
            for (std::uint32_t t = 0; t < pt.triangles; ++t) {
                std::uint32_t a = tl[3 * t], b = tl[3 * t + 1], c = tl[3 * t + 2];
                if (a >= s->vcount || b >= s->vcount || c >= s->vcount) return nullptr;   // not global indices: unsupported
                V3 fn = (pos[b] - pos[a]).Cross(pos[c] - pos[a]);
                acc[wid[a]] += fn;
                acc[wid[b]] += fn;
                acc[wid[c]] += fn;
                ++tris;
            }
        }
        if (tris == 0) return nullptr;

        auto origin = [&](int bi) { return SkinToBone(skin->skinData.get(), static_cast<std::uint32_t>(bi)).Invert().translate; };
        V3   bL = origin(iL), bR = origin(iR), bP = origin(iP);
        s->pelvisIdx = static_cast<std::uint32_t>(iP);
        s->pelvisS2B = SkinToBone(skin->skinData.get(), static_cast<std::uint32_t>(iP));
        s->mid = Mul(bL + bR, 0.5f);
        s->sep = (bL - bR).Length();
        s->R = cfg.regionScale * s->sep;
        if (s->sep < 1.0f || s->mid.y > bP.y) {
            SKSE::log::info("  shape '{}': butt bones not where expected (sep {:.2f}, butt y {:.2f} vs pelvis y {:.2f}) - skipped", s->name, s->sep,
                s->mid.y, bP.y);
            return nullptr;
        }
        // A deep butt: body morphs push her buttocks far out while their bones stay where they are, so an area measured from
        // the bones alone ends inside her and the wave sinks out of sight on its way across. The butt's area grows by as much
        // as her buttocks reach further behind their bones than 3BA's (0.27 bone distances, measured on its mesh: from 0.28
        // on) - at most 2 bone distances. (Her skin as drawn now: the vertex data holds her morphs.)
        const auto behind = [&](const V3& a_b) {
            float d = 0.0f;
            for (const auto& p : pos)
                if (p.y < a_b.y && std::fabs(p.x - a_b.x) < 0.5f * s->sep && p.z > a_b.z - s->sep && p.z < a_b.z + 0.5f * s->sep)
                    d = std::max(d, a_b.y - p.y);
            return d;
        };
        const float deep = std::clamp(0.5f * (behind(bL) + behind(bR)) - 0.28f * s->sep, 0.0f, 2.0f * s->sep);
        // Her butt's size against 3BA's: deeper (3BA's cheek is about 0.65 bone distances deep, deep adds to it) or wider
        // (3BA's skin behind the bones reaches 1.30 bone distances to each side), at most 2.5 times. The area grows with it
        // too, and the wave (Draw) grows with her biggest mesh's - so it still crosses all of her buttocks.
        float half = 0.0f;
        for (const auto& p : pos)
            if (p.y < s->mid.y && p.z > s->mid.z - 1.25f * s->sep && p.z < s->mid.z + 0.6f * s->sep && std::fabs(p.x - s->mid.x) < 1.6f * s->sep)
                half = std::max(half, std::fabs(p.x - s->mid.x));
        s->scale = std::clamp(std::max(1.0f + deep / (0.65f * s->sep), half / (1.30f * s->sep)), 1.0f, 2.5f);
        // The optional regions on this mesh: switched on, their bones in its skin. Centres in skin space, from the bone
        // heads (offsets measured on 3BA, where the butt bones are 8 units apart, scaled with this body's distance).
        const auto& rg = cfg.regions;
        const float u = s->sep / 8.0f;
        const bool  thighs = rg[kThighs].enabled && iThL >= 0 && iThR >= 0;
        const bool  bellyOn = rg[kBelly].enabled && iBelly >= 0;
        const bool  breasts = rg[kBreasts].enabled && breastBones[0].tip >= 0 && breastBones[1].tip >= 0;
        std::array<V3, kLobes> centre{};
        float                  deepTh = 0.0f;   // as deep for the thighs: their skin behind the bones beyond 3BA's (0.15 bone distances)
        if (thighs) {
            centre[2] = origin(iThL) + V3(0.0f, -3.0f * u, -0.5f * u);   // the back of each thigh, below the gluteal fold
            centre[3] = origin(iThR) + V3(0.0f, -3.0f * u, -0.5f * u);
            const auto thighBehind = [&](const V3& a_b) {
                float d = 0.0f;
                for (const auto& p : pos)
                    if (p.y < a_b.y && std::fabs(p.x - a_b.x) < 0.5f * s->sep && std::fabs(p.z - (a_b.z - 0.5f * u)) < 0.5f * s->sep)
                        d = std::max(d, a_b.y - p.y);
                return d;
            };
            deepTh = std::clamp(0.5f * (thighBehind(origin(iThL)) + thighBehind(origin(iThR))) - 0.16f * s->sep, 0.0f, 2.0f * s->sep);
        }
        if (bellyOn) centre[4] = origin(iBelly) + V3(0.0f, 4.0f * u, -3.0f * u);   // the lower belly, in front of the bone
        const float rTh = rg[kThighs].size * s->sep, rBe = rg[kBelly].size * s->sep, rBr = rg[kBreasts].size * s->sep;
        std::array<std::optional<V3>, 2> breastTips;
        if (breasts) {
            const std::array<V3, 2> guides{ origin(breastBones[0].tip), origin(breastBones[1].tip) };
            std::array<V3, 2> axes;
            for (std::size_t side = 0; side < breastBones.size(); ++side) {
                const V3 axis = Normalized(guides[side] - origin(breastBones[side].root));
                axes[side] = axis.y > 0.25f ? axis : V3{ 0.0f, 1.0f, 0.0f };
            }
            breastTips = BreastTips<V3>(pos, guides, axes, s->mid.x, 0.65f * s->sep);
            for (std::size_t side = 0; side < breastTips.size(); ++side) {
                auto& c = centre[5 + side];
                c = guides[side] + V3(0.0f, -2.0f * u, -1.0f * u);   // the region's volume centre
                if (breastTips[side]) {
                    const V3 toTip = *breastTips[side] - c;
                    const float depth = toTip.Length();
                    // On a protruding morph, move the existing region just far enough to give the tip full weight.
                    if (depth > 0.6f * rBr) c += Mul(toTip, 1.0f - 0.6f * rBr / depth);
                }
            }
        }
        const auto  sphere = [](float a_d, float a_r) { return 1.0f - Smooth((a_d - 0.6f * a_r) / (0.4f * a_r)); };
        // All around, on skin: the wave fades out towards the mesh's open edges, where meshes of their own that never ripple
        // join it - over 1.5 butt-bone distances at her neck, wrists and ankles (her head, hands, feet), over half of one
        // at the openings close to her butt (3BA's separate anus and vagina) - so it never ends in a step or a crack there.
        // (Distances along the mesh. On 3BA: neck, wrists and ankles 3.6 to 7.9 butt-bone distances from the butt, the two
        // openings 1.1 and 1.7.)
        std::vector<float> edgeFade;
        if (fadeEdges) {
            // Morphs can replace buffers without changing connectivity. Check the exact indices and weld IDs;
            // the distances, normals and region weights still use the current positions.
            const auto cached = std::find_if(a_previousTopologies.begin(), a_previousTopologies.end(), [&](const auto& previous) {
                return previous->Matches(wid, indices);
            });
            s->topology = cached != a_previousTopologies.end() ? *cached : std::make_shared<MeshTopology>(weld.size(), wid, indices);
            std::vector<V3> wpos(weld.size());
            for (std::uint32_t v = 0; v < s->vcount; ++v) wpos[wid[v]] = pos[v];
            // distance along the mesh (up to a_len) from the open points far from her butt (a_far) or close to it
            const auto from = [&](bool a_far, float a_len, std::size_t& a_seeds) {
                std::vector<float> dist(weld.size(), a_len);
                using Item = std::pair<float, std::uint32_t>;
                std::priority_queue<Item, std::vector<Item>, std::greater<Item>> q;
                for (std::uint32_t z = 0; z < static_cast<std::uint32_t>(weld.size()); ++z)
                    if (s->topology->IsOpen(z) && ((wpos[z] - s->mid).Length() > 2.5f * s->sep) == a_far) {
                        dist[z] = 0.0f;
                        q.emplace(0.0f, z);
                        ++a_seeds;
                    }
                while (!q.empty()) {
                    const auto [dz, z] = q.top();
                    q.pop();
                    if (dz > dist[z]) continue;
                    for (const auto y : s->topology->Neighbors(z))
                        if (const float dy = dz + (wpos[y] - wpos[z]).Length(); dy < dist[y]) {
                            dist[y] = dy;
                            q.emplace(dy, y);
                        }
                }
                return dist;
            };
            std::size_t farSeeds = 0, nearSeeds = 0;
            const float lenFar = 1.5f * s->sep, lenNear = 0.5f * s->sep;
            const auto  dFar = from(true, lenFar, farSeeds), dNear = from(false, lenNear, nearSeeds);
            edgeFade.resize(s->vcount);
            for (std::uint32_t v = 0; v < s->vcount; ++v) edgeFade[v] = Smooth(dFar[wid[v]] / lenFar) * Smooth(dNear[wid[v]] / lenNear);
            SKSE::log::info("  shape '{}': all around - the wave fades out at {} open-edge points far from the butt (neck, wrists, ankles) and {} "
                            "close to it (openings)",
                s->name, farSeeds, nearSeeds);
        }
        std::array<std::size_t, kRegionCount> count{};
        for (std::uint32_t v = 0; v < s->vcount; ++v) {
            const V3& p = pos[v];
            V3        n = Normalized(acc[wid[v]]);
            float     dL = (p - bL).Length(), dR = (p - bR).Length(), dm = std::max(0.0f, std::min(dL, dR) - deep) / s->scale;   // (see above)
            // all around: the plain sphere; otherwise only behind her, facing back, and not into the cleft
            const bool aa = cfg.allAround;
            float      w = aa ? sphere(dm, s->R) :
                                (1.0f - Smooth((dm - 0.6f * s->R) / (0.4f * s->R))) * Smooth((s->mid.y + 0.35f * s->sep - p.y) / (0.35f * s->sep)) *
                               Smooth((0.45f - n.y) / 0.5f) * Smooth((std::fabs(p.x - s->mid.x) - 0.15f * s->sep) / (0.2f * s->sep));
            // the regions in priority order (butt, thighs, belly, breasts): each takes its weight of what the earlier
            // ones left, up to two per vertex. With the butt alone this is the butt's weight as it always was. (All around
            // on skin, every region's weight fades out towards the open edges: the share they take starts at the fade.)
            std::uint8_t l1 = kNoLobe, l2 = kNoLobe;
            float        w1 = 0.0f, w2 = 0.0f, rem = edgeFade.empty() ? 1.0f : edgeFade[v];
            bool         hit = false;
            const auto   take = [&](std::uint8_t a_lobe, float a_w, bool a_hit) {
                const float wl = a_w * rem;
                if (wl <= 1e-3f || l2 != kNoLobe) return;
                rem -= wl;
                if (l1 == kNoLobe) {
                    l1 = a_lobe;
                    w1 = wl;
                    hit = a_hit;
                } else {
                    l2 = a_lobe;
                    w2 = wl;
                }
            };
            take(dL <= dR ? 0 : 1, w, n.y < -0.45f && std::fabs(p.x - s->mid.x) > 0.3f * s->sep);
            if (thighs) {
                const std::uint8_t k = p.x < s->mid.x ? 2 : 3;
                const float        wt = sphere(std::max(0.0f, (p - centre[k]).Length() - deepTh), rTh) * (aa ? 1.0f : Smooth((0.1f - n.y) / 0.3f));
                take(k, wt, wt > 0.3f);
            }
            if (bellyOn) {
                const float wb = sphere((p - centre[4]).Length(), rBe) * (aa ? 1.0f : Smooth((n.y - 0.1f) / 0.3f));
                take(4, wb, wb > 0.3f);
            }
            if (breasts) {
                const std::uint8_t k = p.x < s->mid.x ? 5 : 6;
                const float        wb = sphere((p - centre[k]).Length(), rBr) * (aa ? 1.0f : Smooth((n.y + 0.3f) / 0.3f));
                take(k, wb, false);   // impacts use the computed surface origin for this lobe
            }
            if (l1 == kNoLobe) continue;
            s->idx.push_back(v);
            s->w.push_back(w1);
            s->cheek.push_back(l1);
            s->w2.push_back(w2);
            s->lobe2.push_back(l2);
            s->P.push_back(p);
            s->N.push_back(n);
            s->Nst.push_back(s->nOff >= 0 ? ReadNormal(s->raw + static_cast<std::size_t>(v) * s->stride + s->nOff) : n);
            s->hit.push_back(hit);
            ++count[kRegionOf[l1]];
            if (l2 != kNoLobe && kRegionOf[l2] != kRegionOf[l1]) ++count[kRegionOf[l2]];
        }
        if (count[kButt] < kMinRippleVertices) return nullptr;
        for (std::uint8_t k = 0; k < 2; ++k) {
            float best = -1e9f;
            bool  any = false;
            for (std::size_t i = 0; i < s->idx.size(); ++i) {
                if (s->cheek[i] != k || !s->hit[i]) continue;
                float score = -s->P[i].z - 0.5f * std::fabs(s->P[i].x - s->mid.x);
                if (score > best) {
                    best = score;
                    s->fallback[k] = s->P[i];
                    any = true;
                }
            }
            if (!any) return nullptr;
        }
        s->lobes = 0b11;
        s->lobeR[0] = s->lobeR[1] = s->R * s->scale + deep;
        // Use the closest participating vertex to the lobe's origin. For breasts, this is the surface tip.
        std::string extra = (deep > 0.05f ? std::format(" + {:.1f} for a deep butt", deep) : std::string()) +
                            (s->scale > 1.02f ? std::format(", size x{:.2f}", s->scale) : std::string());
        const std::array<bool, kRegionCount> on{ true, thighs, bellyOn, breasts };
        const std::array<float, kRegionCount> rad{ s->R, rTh + deepTh, rBe, -1.0f };   // -1: always from the fallback (breasts)
        for (int r = kThighs; r < kRegionCount; ++r) {
            if (!on[r]) continue;
            if (count[r] < kMinRippleVertices) {
                extra += std::format(", {} too few ({})", kRegionNames[r], count[r]);
                continue;
            }
            for (std::uint8_t l = 2; l < kLobes; ++l) {
                if (kRegionOf[l] != r) continue;
                const auto target = r == kBreasts ? breastTips[l - 5].value_or(centre[l]) : centre[l];
                float bd = 1e9f;
                for (std::size_t i = 0; i < s->idx.size(); ++i) {
                    if (s->cheek[i] != l && s->lobe2[i] != l) continue;
                    const float d = (s->P[i] - target).Length();
                    if (d < bd) {
                        bd = d;
                        s->fallback[l] = s->P[i];
                    }
                }
                if (bd < 1e9f) {
                    s->lobes |= static_cast<std::uint8_t>(1u << l);
                    s->lobeR[l] = rad[r];
                }
            }
            extra += std::format(", {} {}{}", kRegionNames[r], count[r], r == kThighs && deepTh > 0.05f ? std::format(" (+{:.1f} deep)", deepTh) : std::string());
        }
        SKSE::log::info("  shape '{}': {} verts, stride {}, {} precision, {} ripple verts (radius {:.1f}{}), normals {}, colours {}", s->name, s->vcount,
            s->stride, s->fullPrec ? "full" : "half", s->idx.size(), s->R, extra, s->writeN ? "tilted" : (s->msn ? "model-space map (outline only)" : "none"),
            colourText);
        return s;
    }

    // what her 3D draws from now (cheap: no vertex work) - to notice outfit changes and meshes shared between women
    MeshUse MeshUseOf(RE::NiAVObject* a_root)
    {
        MeshUse out;
        if (!a_root) return out;
        RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* g) {
            // (blood splatters coming and going are no change to her meshes - and their skin data is never read)
            if (IsDecal(g)) return RE::BSVisit::BSVisitControl::kContinue;
            auto* skin = g->GetGeometryRuntimeData().skinInstance.get();
            auto* part = skin ? skin->skinPartition.get() : nullptr;
            if (const char* nm = g->name.c_str(); nm && *nm) {
                const std::string n = Lowered(nm);
                if (n.find("[ovl") != std::string::npos || n.find("[sovl") != std::string::npos)
                    out.overlays.emplace_back(nm, part ? part->vertexCount : 0u);
            }
            if (part) {
                out.parts.push_back(part);
                for (std::uint32_t i = 0; i < part->numPartitions; ++i)
                    if (auto* b = part->partitions[i].buffData; b && b->vertexBuffer) out.buffers.push_back(b->vertexBuffer);
            }
            return RE::BSVisit::BSVisitControl::kContinue;
        });
        for (auto* v : { &out.parts, &out.buffers }) {
            std::sort(v->begin(), v->end());
            v->erase(std::unique(v->begin(), v->end()), v->end());
        }
        return out;
    }

    // Her meshes, looked at again. With the same 3D and no settings reload, a shape whose geometry is still hers and
    // still draws what it was set up from (StillValid) stays as it is - its waves running, its buffer swapped in - so
    // meshes coming and going around it (outfit pieces, SMP collision objects, RaceMenu overlays) don't cut its ripples
    // off. Every other shape goes back to how the game set it up; one set up anew with the same name and vertex count
    // (the same mesh, rebuilt) takes over its waves.
    void ScanShapes(Tracked& a_t, RE::NiAVObject* a_root, std::vector<const void*> a_skinned, std::string_view a_why)
    {
        std::vector<std::shared_ptr<const MeshTopology>> previousTopologies;
        for (const auto& s : a_t.shapes)
            if (s->topology) previousTopologies.push_back(s->topology);
        std::vector<std::unique_ptr<RShape>> keep;
        if (a_root && a_root == a_t.root && !a_t.rescan) {
            std::vector<const RE::BSGeometry*> present;
            RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* g) {
                present.push_back(g);
                return RE::BSVisit::BSVisitControl::kContinue;
            });
            // (one that lost its shading bands since its setup is set up anew: they may be possible again)
            for (auto& s : a_t.shapes)
                if (std::find(present.begin(), present.end(), s->geom.get()) != present.end() && s->colour == s->built && StillValid(*s))
                    keep.push_back(std::move(s));
        }
        // a kept shape not back in her list when this returns - or throws - goes back to how the game set it up
        struct PutBack
        {
            std::vector<std::unique_ptr<RShape>>& shapes;
            ~PutBack()
            {
                for (auto& s : shapes)
                    if (s) Restore(*s);
            }
        } putBack{ keep };
        std::vector<std::pair<std::pair<std::string, std::uint32_t>, std::vector<Event>>> waves;   // (name, vertices) -> waves
        for (auto& s : a_t.shapes) {
            if (!s) continue;
            Restore(*s);
            if (!s->events.empty()) waves.push_back({ { s->name, s->vcount }, std::move(s->events) });
        }
        a_t.shapes.clear();
        a_t.root = a_root;
        a_t.skinned = std::move(a_skinned);
        a_t.rescan = false;
        if (!a_root) return;
        if (keep.empty())
            SKSE::log::info("{} ({:08X}): scanning her meshes ({})", a_t.name, a_t.id, a_why);
        else
            SKSE::log::info("{} ({:08X}): her meshes changed ({}) - {} kept as they are", a_t.name, a_t.id, a_why, keep.size());
        // one entry per skin partition: RaceMenu overlay copies can share the body's vertex buffer (a kept shape's
        // buffer may be our copy now)
        const auto drawsFrom = [](const RE::NiSkinPartition* a_part, const std::unique_ptr<RShape>& a_s) {
            if (!a_s) return false;
            if (a_s->part.get() == a_part) return true;
            const Tri* bd = a_part->numPartitions ? a_part->partitions[0].buffData : nullptr;
            if (!bd) return false;
            const auto* vb = AsD3D(bd->vertexBuffer);
            return (vb && (vb == a_s->vb || (a_s->swapped && vb == a_s->mine.Get()))) || bd->rawVertexData == a_s->raw;
        };
        std::unordered_map<const RE::BSShaderProperty*, int> shaderUse;   // geometries per shader
        // every object of her 3D as it is now, and where each one's world transform is: a mesh's bones are found
        // among them (ResolveBone)
        Her3D her;
        for (std::vector<RE::NiAVObject*> todo{ a_root }; !todo.empty();) {
            auto* o = todo.back();
            todo.pop_back();
            if (!o || !her.live.insert(o).second) continue;
            her.byWorld.emplace(&o->world, o);
            if (auto* n = o->AsNode())
                for (auto& c : n->GetChildren())
                    if (c) todo.push_back(c.get());
        }
        // ... and the bones the ripple looks for, as the game's own search of her 3D finds them (in case a node of hers is
        // somewhere the walk above doesn't reach)
        static const std::array<RE::BSFixedString, 16> kWanted{ "NPC L Butt", "NPC R Butt", "NPC Pelvis [Pelv]", "NPC L RearThigh", "NPC R RearThigh",
            "NPC Belly", "L Breast03", "L Breast02", "L Breast01", "NPC L Breast01", "NPC L Breast", "R Breast03", "R Breast02", "R Breast01",
            "NPC R Breast01", "NPC R Breast" };
        for (const auto& w : kWanted)
            if (auto* o = a_root->GetObjectByName(w); o && her.live.insert(o).second) her.byWorld.emplace(&o->world, o);
        RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* g) {
            if (IsDecal(g)) return RE::BSVisit::BSVisitControl::kContinue;   // blood splatters: never looked into
            if (const auto* sp = ShaderProp(g)) ++shaderUse[sp];
            if (auto k = std::find_if(keep.begin(), keep.end(), [&](auto& s) { return s && s->geom.get() == g; }); k != keep.end()) {
                a_t.shapes.push_back(std::move(*k));
                return RE::BSVisit::BSVisitControl::kContinue;
            }
            auto* skin = g->GetGeometryRuntimeData().skinInstance.get();
            auto* part = skin ? skin->skinPartition.get() : nullptr;
            const auto dup = [&](const std::unique_ptr<RShape>& s) { return drawsFrom(part, s); };
            if (part && (std::any_of(a_t.shapes.begin(), a_t.shapes.end(), dup) || std::any_of(keep.begin(), keep.end(), dup)))
                return RE::BSVisit::BSVisitControl::kContinue;
            if (auto s = BuildShape(g, a_t, her, previousTopologies)) {
                const auto w = std::find_if(waves.begin(), waves.end(), [&](auto& e) { return e.first.first == s->name && e.first.second == s->vcount; });
                if (w != waves.end()) {
                    s->events = std::move(w->second);
                    for (auto& event : s->events)
                        for (int l = 5; l < kLobes; ++l)
                            if (s->lobes & (1u << l)) event.c[l] = s->fallback[l];
                    waves.erase(w);
                }
                a_t.shapes.push_back(std::move(s));
            }
            return RE::BSVisit::BSVisitControl::kContinue;
        });
        // the vertex colour flag is per shader: one that another of her meshes draws with too (a mesh without the
        // colours) would turn that mesh black while she ripples - such a shape ripples without shading bands
        for (auto& s : a_t.shapes)
            if (s->colour == Colour::kLayer || s->colour == Colour::kFlag)
                if (const auto* sp = ShaderProp(s->geom.get()); sp && shaderUse[sp] > 1) {
                    Restore(*s);   // a kept shape may be drawing with the layer / flag now
                    s->colour = Colour::kNone;
                    SKSE::log::info("  '{}': its shader is shared with another of her meshes - no shading bands", s->name);
                }
        if (a_t.shapes.empty()) {
            SKSE::log::info("{}: no mesh with butt bones found", a_t.name);
            // what was looked at, once per woman a game session (or every time with Debug): a report's most useful line
            static std::unordered_set<RE::FormID> told;
            if (told.insert(a_t.id).second || cfg.debug) {
                SKSE::log::info("  her 3D: {} objects; her skeleton has an 'NPC L Butt' bone: {}", her.live.size(),
                    a_root->GetObjectByName(kWanted[0]) ? "yes" : "no (a skeleton without the body's physics bones: XPMSSE missing or overwritten?)");
                int n = 0;
                RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* g) {
                    auto* skin = IsDecal(g) ? nullptr : g->GetGeometryRuntimeData().skinInstance.get();
                    if (!skin) return RE::BSVisit::BSVisitControl::kContinue;
                    if (++n > 12) return RE::BSVisit::BSVisitControl::kStop;
                    const auto*         part = skin->skinPartition.get();
                    const std::uint32_t nb = skin->bones ? BoneCount(skin->skinData.get()) : 0u;
                    std::uint32_t       via[4]{};
                    bool                l = false, r = false, p = false;
                    char                buf[64];
                    for (std::uint32_t i = 0; i < nb; ++i) {
                        const BoneRef b = ResolveBone(skin, i, her, buf);
                        ++via[static_cast<int>(b.via)];
                        if (!b.name) continue;
                        l = l || _stricmp(b.name, "NPC L Butt") == 0;
                        r = r || _stricmp(b.name, "NPC R Butt") == 0;
                        p = p || (b.node && _stricmp(b.name, "NPC Pelvis [Pelv]") == 0);
                    }
                    const char* nm = g->name.c_str();
                    SKSE::log::info("  looked at '{}': {} verts, {} bones (of her 3D: {} by the bone list, {} by the transforms the game draws with; "
                                    "{} more named only; {} not found), butt L {} / R {} / pelvis {}{}",
                        nm ? nm : "", part ? part->vertexCount : 0u, nb, via[static_cast<int>(BoneVia::kList)], via[static_cast<int>(BoneVia::kRender)],
                        via[static_cast<int>(BoneVia::kNamed)], via[static_cast<int>(BoneVia::kNone)], l ? "yes" : "no", r ? "yes" : "no", p ? "yes" : "no",
                        g->GetFlags().any(RE::NiAVObject::Flag::kHidden) ? " (hidden)" : "");
                    return RE::BSVisit::BSVisitControl::kContinue;
                });
                if (n == 0) SKSE::log::info("  (no skinned mesh on her at all)");
            }
        }
        // the butt's and thighs' wave: one size on all her meshes - her biggest skin mesh's (her body, not a loose
        // outfit around it; any biggest mesh when none is skin) - so it runs on across their seams
        const RShape* big = nullptr;
        for (auto& s : a_t.shapes)
            if (!big || (s->skin && !big->skin) || (s->skin == big->skin && s->idx.size() > big->idx.size())) big = s.get();
        if (big) {
            for (auto& s : a_t.shapes) s->waveScale = big->scale;
            if (big->scale > 1.02f) SKSE::log::info("{}: her wave x{:.2f} for her body's size ('{}')", a_t.name, big->scale, big->name);
        }
    }

    // ------------------------------------------------------------------------------------------------ actors
    bool IsFemale(RE::Actor* a_actor)
    {
        auto* npc = a_actor ? a_actor->GetActorBase() : nullptr;
        return npc && npc->GetSex() == RE::SEX::kFemale;
    }

    // Without per-actor body morphs (RaceMenu / OBody) several women can draw from one skin partition: a ripple on one
    // would show on all of them. A shape whose partition or vertex buffer another scanned woman also draws from is
    // never rippled.
    void MarkShared()
    {
        std::unordered_map<const void*, std::vector<Tracked*>> users;
        for (auto& t : tracked) {
            for (auto* p : t->use.parts) users[p].push_back(t.get());
            for (auto* b : t->use.buffers) users[b].push_back(t.get());
        }
        for (auto& t : tracked) {
            for (auto& s : t->shapes) {
                const Tracked* other = nullptr;
                for (const void* key : { static_cast<const void*>(s->part.get()), static_cast<const void*>(s->swapped ? s->orig : s->vb) }) {
                    if (auto it = users.find(key); it != users.end())
                        for (auto* u : it->second)
                            if (u != t.get()) other = u;
                }
                const bool shared = other != nullptr;
                if (shared && !s->shared) {
                    Restore(*s);
                    s->events.clear();
                    if (!t->sharedLogged) {
                        t->sharedLogged = true;
                        SKSE::log::info("{}: her body mesh is shared with {} (no per-actor body morphs) - no ripples on it", t->name, other->name);
                    }
                }
                s->shared = shared;
            }
        }
    }

    void Refresh()
    {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;
        static const RE::BSFixedString genBase("NPC GenitalsBase [GenBase]"), pelvis("NPC Pelvis [Pelv]");
        V3                             pp = player->GetPosition();
        std::vector<RE::Actor*>        nearby;
        auto                           consider = [&](RE::Actor* a) {
            if (a && a->Is3DLoaded() && !a->IsDead() && (a->GetPosition() - pp).Length() < cfg.scanDistance) nearby.push_back(a);
        };
        consider(player);
        if (auto* pl = RE::ProcessLists::GetSingleton()) {
            pl->ForEachHighActor([&](RE::Actor* a) {
                consider(a);
                return RE::BSContainer::ForEachResult::kContinue;
            });
        }
        partners.clear();
        for (auto& t : tracked) t->seen = false;
        for (auto* a : nearby) {
            auto* root = a->Get3D(false);
            if (!root) continue;
            Partner p;
            p.id = a->GetFormID();
            p.name = NameOf(a);
            p.pelvis.reset(root->GetObjectByName(pelvis));
            p.contact.reset(root->GetObjectByName(genBase));
            if (!p.contact) p.contact = p.pelvis;
            if (p.contact) partners.push_back(std::move(p));
            if (!IsFemale(a)) continue;
            auto     it = std::find_if(tracked.begin(), tracked.end(), [&](auto& t) { return t->id == a->GetFormID(); });
            Tracked* t;
            if (it == tracked.end()) {
                tracked.push_back(std::make_unique<Tracked>());
                t = tracked.back().get();
                t->id = a->GetFormID();
                t->name = NameOf(a);
                t->handle = a->GetHandle();
            } else {
                t = it->get();
            }
            t->seen = true;
            // rescan on a new 3D, a replaced mesh (RaceMenu / OBody morph update), an outfit change or an ini reload
            auto use = MeshUseOf(root);
            // her RaceMenu / NiOverride overlays, whenever they change (what a report's log needs)
            {
                std::string ovl;
                for (std::size_t i = 0; i < use.overlays.size() && i < 12; ++i)
                    ovl += std::format("{}'{}' ({} verts)", ovl.empty() ? "" : ", ", use.overlays[i].first, use.overlays[i].second);
                if (use.overlays.size() > 12) ovl += std::format(" and {} more", use.overlays.size() - 12);
                if (ovl != t->overlayLine) {
                    if (!ovl.empty()) SKSE::log::info("{} ({:08X}): RaceMenu overlays on her: {}", t->name, t->id, ovl);
                    t->overlayLine = std::move(ovl);
                }
            }
            std::string why = t->rescan ? "settings reloaded" : t->root != root ? (t->root ? "new 3D" : "first look") :
                              use.parts != t->skinned ? "her skinned meshes changed" : "";
            if (why.empty())
                if (auto s = std::find_if(t->shapes.begin(), t->shapes.end(), [](auto& s) { return !StillValid(*s); }); s != t->shapes.end())
                    why = std::format("'{}' changed", (*s)->name);
            if (!why.empty()) ScanShapes(*t, root, use.parts, why);
            t->use = std::move(use);
        }
        std::erase_if(tracked, [](auto& t) {
            if (t->seen) return false;
            for (auto& s : t->shapes) Restore(*s);
            return true;
        });
        MarkShared();
    }

    // ------------------------------------------------------------------------------------------------ rules
    // Whether an impact on her ripples now (Rules.h Decide); one log line whenever the outcome's text changes.
    Decision RuleFor(Tracked& a_t)
    {
        bool             inScene = false;
        std::string_view scene;
        int              speed = -1;
        const SceneMeta* meta = nullptr;
        if (auto it = inThread.find(a_t.id); it != inThread.end())
            if (auto th = threads.find(it->second); th != threads.end()) {
                inScene = true;
                scene = th->second.scene;
                speed = th->second.speed;
                meta = sceneTable ? sceneTable->Find(scene) : nullptr;
            }
        const SexLabThread* sl = nullptr;   // her SexLab scene (none while she is in an OStim one)
        int                 slThread = -1;
        if (!inScene && cfg.sexLab && g_slOn.load())
            if (auto it = inSexLab.find(a_t.id); it != inSexLab.end())
                if (auto th = slThreads.find(it->second); th != slThreads.end()) sl = &th->second, slThread = it->second;
        Decision d = sl ? DecideSexLab(cfg.rules, sl->stage, sl->away) : Decide(cfg.rules, inScene, scene, meta, speed);
        if (!sl && !inScene && cfg.rules.enabled && g_slOn.load() && cfg.sexLab) d.why = "not in an OStim or SexLab scene";
        std::string line = inScene ? std::format("{}: scene '{}' - {} ({})", a_t.name, scene, d.on ? "ripples on" : "no ripples", d.why) :
                           sl      ? std::format("{}: SexLab{} scene (thread {}) - {} ({})", a_t.name, sl->plus ? " P+" : "", slThread,
                                         d.on ? "ripples on" : "no ripples", d.why) :
                                     std::format("{}: {} ({})", a_t.name, d.on ? "ripples on" : "no ripples", d.why);
        if (line != a_t.ruleLine) {
            SKSE::log::info("{}", line);
            a_t.ruleLine = std::move(line);
        }
        return d;
    }

    // a decision may have changed for the women of this thread
    void RecheckThread(std::int32_t a_thread)
    {
        for (auto& t : tracked)
            if (!t->shapes.empty())
                if (auto it = inThread.find(t->id); it != inThread.end() && it->second == a_thread) RuleFor(*t);
    }

    // the queued OStim events and speed answers, then the speed questions that are due (every second for a thread
    // that holds one of the women we follow)
    void UpdateScenes(Clock::time_point a_now)
    {
        std::vector<SceneEvent> events;
        {
            std::scoped_lock l(g_sceneLock);
            events.swap(g_sceneEvents);
        }
        for (auto& e : events) {
            if (e.kind == SceneKind::kStop) {
                threads.erase(e.thread);
                std::erase_if(inThread, [&](const auto& p) { return p.second == e.thread; });
                continue;
            }
            auto& th = threads[e.thread];
            if (e.kind == SceneKind::kStart) th = SceneThread{};
            if (!e.node.empty()) th.scene = e.node;
            // A new scene, node or speed: the speed index known so far no longer holds. It is unknown until the question
            // asked below is answered; answers to earlier questions are not used (they may carry the old speed, or be
            // about an earlier scene on this thread id).
            th.speed = -1;
            th.answered = g_askSerial;
            th.lastAsk = {};   // coalesce this thread's events before deciding whether it needs a speed query
            std::erase_if(inThread, [&](const auto& p) {
                return p.second == e.thread && std::find(e.actors.begin(), e.actors.end(), p.first) == e.actors.end();
            });
            for (auto id : e.actors) inThread[id] = e.thread;
            // a speed-based scene is judged (and logged) once its speed is known: its answer rechecks the thread
            if (e.kind == SceneKind::kNode) {
                const SceneMeta* meta = sceneTable ? sceneTable->Find(th.scene) : nullptr;
                if (!meta || !IsMultiSpeed(*meta)) RecheckThread(e.thread);
            }
        }
        std::vector<SpeedAnswer> answers;
        {
            std::scoped_lock l(g_answerLock);
            answers.swap(g_speedAnswers);
        }
        for (auto& a : answers) {
            auto it = threads.find(a.thread);
            if (it == threads.end() || a.serial <= it->second.answered) continue;
            it->second.answered = a.serial;
            // -1: the thread is still starting - asked again a quarter second later rather than a second
            if (a.speed < 0) it->second.lastAsk = a_now - std::chrono::milliseconds(750);
            if (it->second.speed != a.speed) {
                it->second.speed = a.speed;
                RecheckThread(a.thread);
            }
        }
        if (!cfg.enabled || !cfg.rules.enabled || !sceneTable) return;
        for (auto& [id, th] : threads) {
            if (a_now - th.lastAsk < std::chrono::seconds(1)) continue;
            const auto* meta = sceneTable->Find(th.scene);
            if (!meta || !IsMultiSpeed(*meta)) continue;
            const bool holds = std::any_of(tracked.begin(), tracked.end(), [&](auto& t) {
                auto it = inThread.find(t->id);
                return !t->shapes.empty() && it != inThread.end() && it->second == id;
            });
            if (holds) AskSpeed(id, th, a_now);
        }
    }

    // a decision may have changed for the women of this SexLab thread
    void RecheckSexLab(int a_thread)
    {
        for (auto& t : tracked)
            if (!t->shapes.empty())
                if (auto it = inSexLab.find(t->id); it != inSexLab.end() && it->second == a_thread) RuleFor(*t);
    }

    // P+'s stage question for one thread (the main thread). The VM copies the argument values while dispatching; the
    // small argument object is not freed afterwards (a few bytes, no assumption about who owns it).
    bool ResolvePlusTagSupport(RE::BSScript::Internal::VirtualMachine* a_vm)
    {
        if (plusTagsSupported.has_value()) return true;
        static const RE::BSFixedString cls("SexLabRegistry");
        RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> type;
        if (!a_vm->GetScriptObjectType(cls, type) || !type) return false;   // retry once the type can be resolved
        for (auto* t = type.get(); t; t = t->GetParent()) {
            const auto* funcs = t->GetGlobalFuncIter();
            for (std::uint32_t i = 0; funcs && i < t->GetNumGlobalFuncs(); ++i) {
                const auto* name = funcs[i].func ? funcs[i].func->GetName().c_str() : nullptr;
                if (name && detail::SameName(name, "GetStageTags")) {
                    plusTagsSupported = true;
                    return true;
                }
            }
        }
        plusTagsSupported = false;
        SKSE::log::warn("SexLab P+: its registry has no GetStageTags - stages decide alone");
        return true;
    }

    bool AskSexLabStage(int a_thread, SexLabThread& a_th, std::uint32_t a_serial)
    {
        auto  obj = ThreadScript(RE::TESForm::LookupByID(a_th.quest));
        auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!obj || !vm) return false;
        if (!a_th.checked) {
            a_th.checked = true;
            a_th.canAsk = HasFunction(obj.get(), "GetStageHistoryLength");
            if (!a_th.canAsk)
                SKSE::log::warn("SexLab P+ thread {}: its script has no GetStageHistoryLength - its stage stays unknown (no ripples in it)", a_thread);
            a_th.canAskIds = HasFunction(obj.get(), "GetActiveScene") && HasFunction(obj.get(), "GetActiveStage");
            if (!a_th.canAskIds)
                SKSE::log::warn("SexLab P+ thread {}: its script has no GetActiveScene / GetActiveStage - its tags aren't read", a_thread);
        }
        if (!a_th.canAsk || (a_th.canAskIds && !ResolvePlusTagSupport(vm))) return false;
        a_th.sample = {};
        a_th.sample.serial = a_serial;
        a_th.sample.needsTags = a_th.canAskIds && plusTagsSupported.value_or(false);
        if (a_th.sample.needsTags) {
            static const RE::BSFixedString sceneFn("GetActiveScene"), stageFn("GetActiveStage");
            RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> c1{ new SexLabIdReply(SexLabAsk::kScene, a_thread, a_serial) };
            RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> c2{ new SexLabIdReply(SexLabAsk::kStageId, a_thread, a_serial) };
            if (!vm->DispatchMethodCall(obj, sceneFn, RE::MakeFunctionArguments(), c1) ||
                !vm->DispatchMethodCall(obj, stageFn, RE::MakeFunctionArguments(), c2)) return false;
        }
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> cb{ new SexLabReply(a_thread, a_serial) };
        static const RE::BSFixedString                           fn("GetStageHistoryLength");
        return vm->DispatchMethodCall(obj, fn, RE::MakeFunctionArguments(), cb);
    }

    bool AskPlusTags(int a_thread, const PlusStageSample& a_sample, const std::string& a_key)
    {
        auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!vm) return false;
        static const RE::BSFixedString cls("SexLabRegistry"), fn("GetStageTags");
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> cb{ new SexLabIdReply(SexLabAsk::kTags, a_thread, a_sample.serial, a_key) };
        return vm->DispatchStaticCall(cls, fn,
            RE::MakeFunctionArguments(RE::BSFixedString(a_sample.sceneId), RE::BSFixedString(a_sample.stageId)), cb);
    }

    void CompletePlusSample(int a_thread, SexLabThread& a_th)
    {
        auto& sample = a_th.sample;
        const bool hasIds = sample.needsTags && !sample.sceneId.empty() && !sample.stageId.empty();
        const auto key = hasIds ? sample.Key() : std::string{};
        if (a_th.stage > 0 && ((sample.stage >= 0 && sample.stage != a_th.stage) || (hasIds && key != a_th.publishedKey))) {
            a_th.stage = 0;
            a_th.away.clear();
            a_th.publishedKey.clear();
            RecheckSexLab(a_thread);
        }
        if (!sample.Ready()) return;

        std::string away;
        if (sample.needsTags) {
            const auto cached = plusAway.find(key);
            if (cached == plusAway.end()) {
                if (!sample.askedTags) {
                    sample.askedTags = AskPlusTags(a_thread, sample, key);
                    if (!sample.askedTags) {
                        sample = {};
                        a_th.poll.Answered();
                    }
                }
                // A lost tag callback times out with this poll, so the next poll can ask again.
                return;
            }
            away = cached->second;
        }
        const bool changed = a_th.stage != sample.stage || a_th.away != away || a_th.publishedKey != key;
        a_th.stage = sample.stage;
        a_th.away = std::move(away);
        a_th.publishedKey = key;
        sample = {};
        a_th.poll.Answered();
        if (changed) {
            if (cfg.debug) SKSE::log::info("SexLab P+ thread {}: stage {}", a_thread, a_th.stage);
            RecheckSexLab(a_thread);
        }
    }

    // The main thread, every frame: SexLab's queued steps, P+'s stage answers, the P+ questions that are due, and every
    // second whether everyone we know in a SexLab scene still is in one (for a missed end). The game's own code runs with
    // none of our locks held.
    void UpdateSexLab(Clock::time_point a_now)
    {
        std::vector<SexLabEvent>  events;
        std::vector<SexLabAnswer> answers;
        {
            std::scoped_lock l(g_slLock);
            events.swap(g_slEvents);
            answers.swap(g_slAnswers);
        }
        if (!g_slOn.load() || !cfg.sexLab) {   // not followed (any more): everyone counts as outside a SexLab scene
            if (!slThreads.empty() || !inSexLab.empty()) {
                slThreads.clear();
                inSexLab.clear();
                for (auto& t : tracked)
                    if (!t->shapes.empty()) RuleFor(*t);
            }
            return;
        }
        const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(a_now.time_since_epoch()).count();
        for (auto& e : events) {
            if (e.step == SexLabStep::kEnd) {
                slThreads.erase(e.thread);
                std::erase_if(inSexLab, [&](const auto& p) { return p.second == e.thread; });
                for (auto& t : tracked)
                    if (!t->shapes.empty() && std::find(e.actors.begin(), e.actors.end(), t->id) != e.actors.end()) RuleFor(*t);
                continue;
            }
            const bool created = !slThreads.contains(e.thread);
            auto&      th = slThreads[e.thread];
            // classic SexLab's scene starts with AnimationStart; P+'s with its first stage's StageStart - its AnimationStart
            // comes once that stage plays (P+'s scene is new on its thread once the one before ended: erased above)
            if (e.step == SexLabStep::kStart && !e.plus) th = SexLabThread{};
            if (created || (e.step == SexLabStep::kStart && !e.plus)) {
                // answers to questions about an earlier scene on this thread don't count; a P+ scene first met on a
                // later step (ActorChangeEnd re-creating it - P+'s stage history still holds the scene before until the
                // new one's first stage starts) is asked for only from its next StageStart / AnimationStart on
                th.poll.askAt = (std::numeric_limits<std::int64_t>::max)();
            }
            th.quest = e.quest;
            th.plus = e.plus;
            th.lastStep = a_now;
            if (!e.actors.empty()) {
                std::erase_if(inSexLab, [&](const auto& p) {
                    return p.second == e.thread && std::find(e.actors.begin(), e.actors.end(), p.first) == e.actors.end();
                });
                th.actors = e.actors;
                for (auto id : e.actors) inSexLab[id] = e.thread;
            }
            if (!e.plus) {
                if (e.stage > 0) th.stage = e.stage;   // classic: read at the step itself
                if (e.tagsRead) th.away = SexLabAwayTag(e.tags);   // classic: its animation's tags, read at the step too
            } else if (e.step == SexLabStep::kNewStage) {
                // P+: its new stage is asked for in a moment (SexLab.h PlusStagePoll) - until then it is not known (no
                // ripples), and answers to questions asked before this step don't count
                th.stageBefore = e.before;   // (read at the step: an answer taken in since may already name the new one)
                th.poll.Step(now);
                th.stage = 0;
                th.away.clear();
                th.publishedKey.clear();
                th.sample = {};
            } else if (e.step == SexLabStep::kStart && th.stage == 0) {
                th.sample = {};
                th.poll.Step(now);   // P+'s AnimationStart: its first stage plays (and is set) - asked for
            }
            RecheckSexLab(e.thread);
        }
        for (auto& a : answers) {
            auto it = slThreads.find(a.thread);
            if (it == slThreads.end() || !it->second.plus || !it->second.sample.Matches(a.serial)) continue;
            auto& th = it->second;
            auto& sample = th.sample;
            sample.changed = true;
            switch (a.kind) {
            case SexLabAsk::kTags:
                if (sample.askedTags && a.validTags && a.text == sample.Key())
                    plusAway.insert_or_assign(a.text, SexLabAwayTag(a.tags));
                break;
            case SexLabAsk::kScene:
                sample.sceneId = std::move(a.text);
                break;
            case SexLabAsk::kStageId:
                sample.stageId = std::move(a.text);
                break;
            case SexLabAsk::kStage:
                // An early reply can still name the stage played before StageStart.
                if (th.stageBefore > 0 && a.stage == th.stageBefore && now - th.poll.stepAt < PlusStagePoll::kAfterStep[1]) {
                    sample = {};
                    th.poll.Answered();
                } else {
                    sample.stage = a.stage;
                }
                break;
            }
        }
        for (auto& [id, th] : slThreads) {
            if (!th.plus) continue;
            if (std::exchange(th.sample.changed, false)) CompletePlusSample(id, th);
            if (cfg.enabled && th.poll.Due(now)) {
                th.poll.Asked(now);
                th.sample = {};
                if (!AskSexLabStage(id, th, ++g_slSerial)) {
                    th.sample = {};
                    th.poll.Answered();
                }
            }
        }
        // a missed end: whoever SexLab no longer has in a scene (not checked for 2 s after a step: SexLab marks its actors
        // as it starts them)
        if (a_now - lastSexLabCheck >= std::chrono::seconds(1)) {
            lastSexLabCheck = a_now;
            std::vector<RE::FormID> gone;
            for (const auto& [actor, thread] : inSexLab) {
                const auto th = slThreads.find(thread);
                if (th != slThreads.end() && a_now - th->second.lastStep < std::chrono::seconds(2)) continue;
                if (!SexLabActive(RE::TESForm::LookupByID<RE::Actor>(actor))) gone.push_back(actor);
            }
            for (const auto actor : gone) {
                inSexLab.erase(actor);
                for (auto& t : tracked)
                    if (t->id == actor && !t->shapes.empty()) RuleFor(*t);
            }
            std::erase_if(slThreads, [&](const auto& p) {
                return std::none_of(inSexLab.begin(), inSexLab.end(), [&](const auto& q) { return q.second == p.first; });
            });
        }
    }

    // ------------------------------------------------------------------------------------------------ impacts
    // Her pelvis bone, the node of her skeleton this shape is drawn with (found when the shape was built, held by the
    // shape - never read through the skin's bone list, which can hold nodes that are gone: ResolveBone). Callers check
    // Alive first, and a shape taken off her (no parent) gives none.
    RE::NiAVObject* PelvisNode(RShape& a_s)
    {
        auto* g = a_s.geom.get();
        return g && g->parent ? a_s.pelvis.get() : nullptr;
    }

    // Her 3D is still the one her shapes were scanned from, so her bones are alive. After a disable, a teleport or a
    // 3D reset the old skeleton may be gone before Refresh (every half second) rescans her; this is checked every frame.
    bool Alive(const Tracked& a_t)
    {
        if (!a_t.root || a_t.shapes.empty()) return false;
        const auto a = a_t.handle.get();
        if (!a || !a->Is3DLoaded() || a->Get3D(false) != a_t.root) return false;
        const auto* g = a_t.shapes[0]->geom.get();
        return g && g->parent;
    }

    // skin space of this shape <- world, through her pelvis bone
    std::optional<RE::NiTransform> WorldToSkin(RShape& a_s)
    {
        auto* pel = PelvisNode(a_s);
        if (!pel) return std::nullopt;
        return (pel->world * a_s.pelvisS2B).Invert();
    }

    enum class Fired
    {
        kRipple,    // a ripple started
        kRules,     // the rules said no
        kNothing    // none of her meshes can ripple (shared with another woman, or her 3D is being replaced)
    };

    // An impact on her. a_rules: false for the test key (it ignores the rules).
    Fired Fire(Tracked& a_t, const V3* a_contactW, float a_strength, std::string_view a_why, bool a_rules)
    {
        if (!Alive(a_t)) return Fired::kNothing;   // her 3D is being replaced: Refresh rescans her
        if (a_rules && !RuleFor(a_t).on) {
            ++a_t.statSkipped;
            return Fired::kRules;
        }
        const float now = Now();
        int         fired = 0;
        // each lobe's wave starts at its vertex nearest the contact - or, further than the lobe's radius from it (or a
        // breast: always), at the lobe's fallback centre (a_pc: the contact in the shape's skin space, null: none)
        const auto centres = [](const RShape& a_s, const V3* a_pc) {
            std::array<V3, kLobes> c = a_s.fallback;
            if (!a_pc) return c;
            for (std::uint8_t l = 0; l < kLobes; ++l) {
                if (!(a_s.lobes & (1u << l)) || a_s.lobeR[l] < 0.0f) continue;
                float bd = 1e9f;
                for (std::size_t i = 0; i < a_s.idx.size(); ++i) {
                    if (a_s.cheek[i] != l || !a_s.hit[i]) continue;
                    float d = (a_s.P[i] - *a_pc).Length();
                    if (d < bd) {
                        bd = d;
                        c[l] = a_s.P[i];
                    }
                }
                if (bd > a_s.lobeR[l]) c[l] = a_s.fallback[l];
            }
            return c;
        };
        // all around: every mesh of hers takes the wave centres of her biggest one (in the world), so the waves run on
        // across the seams between her body's pieces (and her clothes) as one
        std::optional<std::array<V3, kLobes>> sharedW;
        std::uint8_t                          sharedLobes = 0;
        RShape*                              breastSkin = nullptr;
        if (cfg.allAround) {
            RShape* big = nullptr;
            constexpr unsigned breastLobes = (1u << 5) | (1u << 6);
            for (auto& sp : a_t.shapes) {
                if (sp->shared) continue;
                if (!big || sp->idx.size() > big->idx.size()) big = sp.get();
                if (sp->skin && (sp->lobes & breastLobes) && (!breastSkin || sp->idx.size() > breastSkin->idx.size()))
                    breastSkin = sp.get();
            }
            if (big)
                if (auto inv = WorldToSkin(*big)) {
                    std::optional<V3> pc;
                    if (a_contactW) pc = *inv * *a_contactW;
                    const auto c = centres(*big, pc ? &*pc : nullptr);
                    const auto toWorld = inv->Invert();
                    std::array<V3, kLobes> w{};
                    for (int l = 0; l < kLobes; ++l) w[l] = toWorld * c[l];
                    sharedW = w;
                    sharedLobes = big->lobes;
                }
            // The body's surface tips define the breast waves on clothes even when an outfit has more vertices.
            if (breastSkin && breastSkin != big)
                if (const auto inv = WorldToSkin(*breastSkin)) {
                    if (!sharedW) sharedW.emplace();
                    const auto toWorld = inv->Invert();
                    for (int l = 5; l < kLobes; ++l)
                        if (breastSkin->lobes & (1u << l)) (*sharedW)[l] = toWorld * breastSkin->fallback[l];
                    sharedLobes |= static_cast<std::uint8_t>(breastSkin->lobes & breastLobes);
                }
        }
        for (auto& sp : a_t.shapes) {
            auto& s = *sp;
            if (s.shared) continue;
            Event e;
            e.t0 = now;
            e.s = a_strength;
            e.lobes = s.lobes;
            std::optional<RE::NiTransform> inv;
            if (a_contactW || sharedW) {
                inv = WorldToSkin(s);
                if (!inv && a_contactW) continue;   // (no contact: its own fallback centres, as without all around)
            }
            std::optional<V3> pc;
            if (a_contactW) pc = *inv * *a_contactW;
            e.c = centres(s, pc ? &*pc : nullptr);
            if (sharedW && inv)
                for (int l = 0; l < kLobes; ++l)
                    if ((sharedLobes & s.lobes & (1u << l)) && (&s != breastSkin || kRegionOf[l] != kBreasts))
                        e.c[l] = *inv * (*sharedW)[l];
            s.events.push_back(e);
            if (static_cast<int>(s.events.size()) > cfg.maxEvents) s.events.erase(s.events.begin());
            ++fired;
        }
        if (!fired) return Fired::kNothing;
        a_t.lastImpact = now;
        if (a_rules) a_t.settle.Ripple(now);   // (a thrust's ripple: the settle wobble follows a run of them)
        ++a_t.statImpacts;
        if (cfg.debug) SKSE::log::info("{}: ripple ({}) strength {:.2f}", a_t.name, a_why, a_strength);
        return Fired::kRipple;
    }

    // a thrust's ripple strength: Strength, scaled by how hard it landed (ThrustForce)
    float ThrustStrength(float a_peak) { return cfg.soundStrength * (cfg.thrustForce ? ThrustScale(a_peak, cfg.minApproach) : 1.0f); }

    // ------------------------------------------------------------------------------------------------ PPA impact sounds
    // PPA plays its impact sounds as loose .wav files through BSAudioManager::GetSoundHandleByFile. We hook that
    // function's entry, remember the file behind each recent handle, and count plays of handles matching ClapSounds.
    // Tick hands each to ImpactTiming (ConsumeClaps) to confirm contact.
    using SoundFileKey = std::array<std::uint32_t, 3>;   // directory hash, file hash, extension
    struct SoundHandle
    {
        std::uint32_t id;
        SoundFileKey  file;
    };
    std::mutex               clapLock;   // protects the file IDs and both handle queues
    std::vector<SoundFileKey> clapIDs;
    std::deque<SoundHandle>   clapHandles, recentSoundHandles;
    constexpr std::size_t     kMaxClapHandles = 256, kMaxRecentSoundHandles = 1024;
    std::size_t              clapFiles{ 0 };
    bool                     soundHooks{ false };   // both sound hooks are in
    std::atomic<std::uint64_t> clapCapture{ 0 };   // odd while capturing, advances on capture or file-list changes
    std::optional<float>    pendingClap;   // newest matching playback time, protected by clapLock

    // sound impacts work: Trigger asks for them, the hooks are in and PPA's impact files were found
    bool SoundActive() { return cfg.soundTrigger && soundHooks && clapFiles > 0; }
    // motion detection: asked for, or standing in for sound impacts that don't work
    bool MotionActive() { return cfg.motionTrigger || (cfg.soundTrigger && !SoundActive()); }

    void CaptureClaps(bool a_enabled)
    {
        if (static_cast<bool>(clapCapture.load(std::memory_order_relaxed) & 1) == a_enabled) return;
        {
            std::scoped_lock l(clapLock);
            pendingClap.reset();
            clapCapture.fetch_add(1, std::memory_order_relaxed);
        }
        if (!a_enabled)
            for (auto& t : tracked) t->timing = {};
    }

    bool GlobMatch(const std::string& a_name, const std::string& a_pat)
    {
        auto star = a_pat.find('*');
        if (star == std::string::npos) return a_name == a_pat;
        auto pre = a_pat.substr(0, star), post = a_pat.substr(star + 1);
        return a_name.size() >= pre.size() + post.size() && a_name.compare(0, pre.size(), pre) == 0 &&
               a_name.compare(a_name.size() - post.size(), post.size(), post) == 0;
    }

    SoundFileKey SoundKey(const RE::BSResource::ID& a_id)
    {
        std::uint32_t extension;
        std::memcpy(&extension, a_id.ext, sizeof(extension));
        return { a_id.dir, a_id.file, extension };
    }

    // The caller holds clapLock. Keep known impact handles separately so unrelated sounds cannot evict them.
    void RememberClapHandle(const SoundHandle& a_handle)
    {
        clapHandles.push_back(a_handle);
        if (clapHandles.size() > kMaxClapHandles) clapHandles.pop_front();
    }

    void ReplaceClapIDs(std::vector<SoundFileKey> a_ids)
    {
        std::scoped_lock l(clapLock);
        clapIDs = std::move(a_ids);
        // PPA can reuse a handle loaded before its file matched the list.
        std::erase_if(recentSoundHandles, [](const SoundHandle& a_handle) {
            if (!std::binary_search(clapIDs.begin(), clapIDs.end(), a_handle.file)) return false;
            RememberClapHandle(a_handle);
            return true;
        });
        pendingClap.reset();
        clapCapture.fetch_add(2, std::memory_order_relaxed);
    }

    void BuildClapIDs()
    {
        std::vector<SoundFileKey> ids;
        std::size_t              files = 0;
        for (auto& g : cfg.soundTrigger ? cfg.clapGlobs : std::vector<std::string>{}) {   // Trigger = motion: no sound is looked for
            try {
                std::filesystem::path rel(g);
                auto                  dir = std::filesystem::path("Data") / rel.parent_path();
                auto                  pat = Lowered(rel.filename().string());
                std::error_code       ec;
                for (auto& e : std::filesystem::directory_iterator(dir, ec)) {
                    std::error_code fe;
                    if (!e.is_regular_file(fe)) continue;
                    if (!GlobMatch(Lowered(e.path().filename().string()), pat)) continue;
                    for (auto& variant : { (rel.parent_path() / e.path().filename()).string(),
                             (std::filesystem::path("Data") / rel.parent_path() / e.path().filename()).string() }) {
                        RE::BSResource::ID id;
                        id.GenerateFromPath(variant.c_str());
                        ids.push_back(SoundKey(id));
                    }
                    ++files;
                }
            } catch (const std::exception& e) {
                SKSE::log::warn("impact sounds: '{}' could not be searched ({})", g, e.what());
            }
        }
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        ReplaceClapIDs(std::move(ids));
        clapFiles = files;
        if (!cfg.soundTrigger) return;
        SKSE::log::info("impact sounds: {} PPA sound file(s) recognised", files);
        if (files == 0)
            SKSE::log::warn("impact sounds: no PPA impact sound file found (ClapSounds) - motion detection is used instead");
    }

    // length of the simple prologue instructions we are willing to relocate (no branches, no RIP-relative)
    int InstrLen(const std::uint8_t* a_p)
    {
        int n = 0;
        if ((a_p[0] & 0xF0) == 0x40) ++n;   // REX
        std::uint8_t op = a_p[n++];
        if (op >= 0x50 && op <= 0x5F) return n;   // push / pop reg
        auto modrm = [&](int imm) -> int {
            std::uint8_t m = a_p[n++];
            int          mod = m >> 6, rm = m & 7;
            if (mod == 0 && rm == 5) return -1;   // RIP-relative
            if (mod != 3 && rm == 4) {
                std::uint8_t sib = a_p[n++];
                if (mod == 0 && (sib & 7) == 5) n += 4;
            }
            if (mod == 1) n += 1;
            else if (mod == 2) n += 4;
            return n + imm;
        };
        switch (op) {
        case 0x89:
        case 0x8B:
        case 0x8D:
        case 0x31:
        case 0x33:
        case 0x85:
        case 0x3B:
        case 0x39:
        case 0x2B:
        case 0x03:
        case 0x01:
        case 0x29:
        case 0x0B:
        case 0x09:
        case 0x23:
        case 0x21:
            return modrm(0);
        case 0x83:
            return modrm(1);
        case 0x81:
        case 0xC7:
            return modrm(4);
        default:
            return -1;
        }
    }

    // Detour a function entry: relocate its first whole instructions (only simple ones, see InstrLen) into a stub
    // that jumps back, and put a 5-byte jump to a_thunk in their place. a_setOriginal gets the stub (the original)
    // BEFORE the jump goes in: the thunk may run the moment it is there. False when the entry can't be hooked.
    struct EntryPatch
    {
        std::uint8_t* address;
        std::array<std::uint8_t, 16> original, replacement;
        std::size_t size;
        std::uintptr_t trampoline;
    };

    std::optional<EntryPatch> PrepareEntryPatch(std::uintptr_t a_addr, std::uintptr_t a_thunk, const char* a_what)
    {
        auto* p = reinterpret_cast<std::uint8_t*>(a_addr);
        if (!Safe::Readable(p, 16)) {
            SKSE::log::warn("impact sounds: no readable address for {}", a_what);
            return std::nullopt;
        }
        EntryPatch patch{ p, {}, {}, 0, 0 };
        std::memcpy(patch.original.data(), p, patch.original.size());
        int len = 0;
        while (len < 5) {
            const int l = InstrLen(patch.original.data() + len);
            if (l <= 0 || len + l > 16) {
                SKSE::log::warn("impact sounds: could not relocate the {} prologue", a_what);
                return std::nullopt;
            }
            len += l;
        }
        constexpr std::size_t kJump = 14;
        auto* stub = static_cast<std::uint8_t*>(SKSE::GetTrampoline().allocate(static_cast<std::size_t>(len) + 2 * kJump));
        auto* relay = stub + len + kJump;
        const auto displacement = reinterpret_cast<std::intptr_t>(relay) - static_cast<std::intptr_t>(a_addr + 5);
        if (displacement < INT32_MIN || displacement > INT32_MAX) {
            SKSE::log::warn("impact sounds: trampoline for {} is out of range", a_what);
            return std::nullopt;
        }
        const auto jump = [](std::uint8_t* a_at, std::uintptr_t a_target) {
            constexpr std::uint8_t op[6]{ 0xFF, 0x25, 0, 0, 0, 0 };
            std::memcpy(a_at, op, sizeof(op));
            std::memcpy(a_at + sizeof(op), &a_target, sizeof(a_target));
        };
        patch.size = static_cast<std::size_t>(len);
        patch.trampoline = reinterpret_cast<std::uintptr_t>(stub);
        std::memcpy(stub, patch.original.data(), patch.size);
        jump(stub + len, a_addr + patch.size);
        jump(relay, a_thunk);
        if (!FlushInstructionCache(GetCurrentProcess(), stub, patch.size + 2 * kJump)) return std::nullopt;
        patch.replacement.fill(0x90);
        patch.replacement[0] = 0xE9;
        const auto rel32 = static_cast<std::int32_t>(displacement);
        std::memcpy(patch.replacement.data() + 1, &rel32, sizeof(rel32));
        return patch;
    }

    std::atomic<int> statLoads{ 0 }, statClapLoads{ 0 }, statClapPlays{ 0 }, statSoundSkipped{ 0 };

    bool RememberSoundHandle(const SoundHandle& a_handle)
    {
        std::scoped_lock l(clapLock);
        const auto sameID = [&](const SoundHandle& a_entry) { return a_entry.id == a_handle.id; };
        std::erase_if(clapHandles, sameID);
        std::erase_if(recentSoundHandles, sameID);
        if (std::binary_search(clapIDs.begin(), clapIDs.end(), a_handle.file)) {
            RememberClapHandle(a_handle);
            return true;
        }
        recentSoundHandles.push_back(a_handle);
        if (recentSoundHandles.size() > kMaxRecentSoundHandles) recentSoundHandles.pop_front();
        return false;
    }

    bool QueueClap(std::uint32_t a_id, std::uint64_t a_capture, float a_playedAt)
    {
        if ((a_capture & 1) == 0 || clapCapture.load(std::memory_order_relaxed) != a_capture) return false;
        std::scoped_lock l(clapLock);
        if (clapCapture.load(std::memory_order_relaxed) != a_capture) return false;
        const auto handle = std::find_if(clapHandles.begin(), clapHandles.end(), [a_id](const SoundHandle& a_entry) { return a_entry.id == a_id; });
        if (handle == clapHandles.end() || !std::binary_search(clapIDs.begin(), clapIDs.end(), handle->file)) return false;
        if (!pendingClap || a_playedAt > *pendingClap) pendingClap = a_playedAt;
        return true;
    }

    struct SoundLoadHook
    {
        using Fn = void (*)(RE::BSAudioManager*, RE::BSSoundHandle&, const RE::BSResource::ID&, std::uint32_t, std::uint32_t);
        static inline Fn original{ nullptr };
        static void      thunk(RE::BSAudioManager* a_mgr, RE::BSSoundHandle& a_handle, const RE::BSResource::ID& a_id, std::uint32_t a_flags,
                 std::uint32_t a_priority)
        {
            original(a_mgr, a_handle, a_id, a_flags, a_priority);
            ++statLoads;
            if (a_handle.soundID != RE::BSSoundHandle::kInvalidID && RememberSoundHandle({ a_handle.soundID, SoundKey(a_id) }))
                ++statClapLoads;
        }
    };

    struct SoundPlayHook
    {
        using Fn = bool (*)(RE::BSSoundHandle*);
        static inline Fn original{ nullptr };
        static bool      thunk(RE::BSSoundHandle* a_handle)
        {
            const auto capture = clapCapture.load(std::memory_order_relaxed);
            bool r = original(a_handle);
            if (r && (capture & 1) != 0 && a_handle && a_handle->soundID != RE::BSSoundHandle::kInvalidID &&
                QueueClap(a_handle->soundID, capture, Now()))
                ++statClapPlays;
            return r;
        }
    };

    bool InstallSoundHooks()
    {
        const auto load = PrepareEntryPatch(GameAddress(REL::RelocationID(66402, 67664).id(), REL::Segment::textx, 16),
            reinterpret_cast<std::uintptr_t>(&SoundLoadHook::thunk), "sound loader");
        const auto play = PrepareEntryPatch(GameAddress(REL::RelocationID(66355, 67616).id(), REL::Segment::textx, 16),
            reinterpret_cast<std::uintptr_t>(&SoundPlayHook::thunk), "sound player");
        if (!load || !play) return false;
        const auto lp = reinterpret_cast<std::uintptr_t>(load->address), pp = reinterpret_cast<std::uintptr_t>(play->address);
        if (lp < pp + play->size && pp < lp + load->size) return false;

        // Hold both write permissions before touching either site. Restore the protections in reverse order if a page is shared.
        struct Writable
        {
            const EntryPatch& patch;
            DWORD previous = 0;
            bool granted = false;
            explicit Writable(const EntryPatch& a_patch) : patch(a_patch)
            {
                // One original protection value per region is sufficient only when the write stays in that region.
                if (Safe::ReadableBytes(reinterpret_cast<std::uintptr_t>(patch.address)) >= patch.size)
                    granted = VirtualProtect(patch.address, patch.size, PAGE_EXECUTE_READWRITE, &previous) != 0;
            }
            ~Writable()
            {
                DWORD unused;
                if (granted) VirtualProtect(patch.address, patch.size, previous, &unused);
            }
        } loader(*load), player(*play);
        if (!loader.granted || !player.granted || std::memcmp(load->address, load->original.data(), load->size) != 0 ||
            std::memcmp(play->address, play->original.data(), play->size) != 0) return false;

        SoundLoadHook::original = reinterpret_cast<SoundLoadHook::Fn>(load->trampoline);
        SoundPlayHook::original = reinterpret_cast<SoundPlayHook::Fn>(play->trampoline);
        std::memcpy(load->address, load->replacement.data(), load->size);
        std::memcpy(play->address, play->replacement.data(), play->size);
        if (!FlushInstructionCache(GetCurrentProcess(), load->address, load->size) ||
            !FlushInstructionCache(GetCurrentProcess(), play->address, play->size)) {
            std::memcpy(load->address, load->original.data(), load->size);
            std::memcpy(play->address, play->original.data(), play->size);
            FlushInstructionCache(GetCurrentProcess(), load->address, load->size);
            FlushInstructionCache(GetCurrentProcess(), play->address, play->size);
            return false;
        }
        SKSE::log::info("impact sounds: loader and player hooked");
        return true;
    }

    void SoundStats()
    {
        static Clock::time_point last{};
        static int               lastLoads = 0;
        if (!cfg.debug || Clock::now() - last < std::chrono::seconds(5)) return;
        last = Clock::now();
        int loads = statLoads.load(), cl = statClapLoads.exchange(0), cp = statClapPlays.exchange(0), sk = statSoundSkipped.exchange(0);
        if (cl || cp)
            SKSE::log::info("impact sounds (last 5 s): {} sound loads ({} PPA impact files), {} PPA impact plays, {} skipped by the rules",
                loads - lastLoads, cl, cp, sk);
        lastLoads = loads;
    }

    // A PPA impact sound just started: it belongs to the woman whose partner is closest to her. It says the two collide:
    // the thrust that landed just before it, or the next one, ripples (Detect); it starts a ripple itself only while no
    // thrust can be seen.
    void ConsumeClaps()
    {
        if (!SoundActive()) return;
        std::optional<float> playedAt;
        {
            std::scoped_lock l(clapLock);
            playedAt = std::exchange(pendingClap, std::nullopt);
        }
        if (!playedAt || Now() - *playedAt > ImpactTiming::kSoundWindow) return;
        Tracked* best = nullptr;
        float    bd = cfg.partnerDistance;
        for (auto& t : tracked)
            if (t->strokes.Have() && t->partner && *playedAt >= t->partnerSince && !t->shapes.empty() && t->strokes.Distance() < bd) {
                bd = t->strokes.Distance();
                best = t.get();
            }
        if (!best) return;
        const auto act = best->timing.OnSound(*playedAt, best->lastImpact);
        if (!RuleFor(*best).on) {
            ++statSoundSkipped;
            return;
        }
        if (act == ImpactTiming::Sound::kThrust) {
            // the thrust's own sound came just after it landed: the ripple starts where it landed
            Fire(*best, &best->landContact, ThrustStrength(best->landStroke.peak),
                std::format("thrust landed, {} at {:.1f}, approach {:.0f}/s, its sound right after", best->partnerName, best->landStroke.dmin,
                    best->landStroke.peak),
                true);
            return;
        }
        if (act != ImpactTiming::Sound::kOwn) return;
        const Partner* p = nullptr;
        for (auto& q : partners)
            if (q.id == best->partner) p = &q;
        if (p && p->contact) {
            V3 contact = p->contact->world.translate;
            Fire(*best, &contact, cfg.soundStrength, std::format("impact sound, no thrust seen, {} at {:.1f}", p->name, bd), true);
        } else {
            Fire(*best, nullptr, cfg.soundStrength, "impact sound, no thrust seen", true);
        }
    }

    // ------------------------------------------------------------------------------------------------ thrusts
    // The distance from her nearest partner's genital base to the middle of her buttocks, every frame; a thrust that
    // lands ripples (at Strength) when an impact sound played lately or plays right after it (ConsumeClaps), or, with
    // motion detection, when it is fast enough and lands where they meet (ContactGate).
    void ResetPartner(Tracked& a_t)
    {
        a_t.partner = 0;
        a_t.strokes.Reset();
        a_t.landings.Reset();
        a_t.timing = {};
        a_t.landContact = {};
        a_t.landStroke = {};
    }

    void Detect(Tracked& a_t, float a_dt)
    {
        if (!Alive(a_t)) {   // no body to watch now (or her 3D is being replaced): nobody is close to her
            if (a_t.partner) ResetPartner(a_t);
            return;
        }
        auto& s0 = *a_t.shapes[0];
        auto* pel = PelvisNode(s0);
        if (!pel) {
            if (a_t.partner) ResetPartner(a_t);
            return;
        }
        V3             buttW = pel->world * (s0.pelvisS2B * s0.mid);   // middle of her buttocks: skin -> pelvis bone -> world
        const Partner* best = nullptr;
        float          bestDistanceSquared = cfg.partnerDistance * cfg.partnerDistance;
        for (auto& p : partners) {
            if (p.id == a_t.id || !p.contact) continue;
            const V3 delta = p.contact->world.translate - buttW;
            const float squared = Dot(delta, delta);
            if (squared < bestDistanceSquared) {
                bestDistanceSquared = squared;
                best = &p;
            }
        }
        if (!best) {
            if (a_t.partner) ResetPartner(a_t);
            return;
        }
        if (best->id != a_t.partner) {
            ResetPartner(a_t);
            a_t.partner = best->id;
            a_t.partnerSince = Now();
            a_t.partnerName = best->name;
        }
        const float D = std::sqrt(bestDistanceSquared);
        const auto  thrust = a_t.strokes.Update(D, a_dt, cfg.minApproach);

        // calibration statistics while someone is close to her
        if (cfg.debug && D < 40.0f) {
            a_t.statT += a_dt;
            a_t.statMin = std::min(a_t.statMin, D);
            a_t.statMax = std::max(a_t.statMax, D);
            a_t.statPeak = std::max(a_t.statPeak, -a_t.strokes.Speed());
            if (a_t.statT >= 3.0f) {
                SKSE::log::info("{}: {} - distance {:.1f}..{:.1f}, fastest approach {:.0f}/s, strokes {}, ripples {}, skipped by the rules {} (last 3 s)",
                    a_t.name, a_t.partnerName, a_t.statMin, a_t.statMax, a_t.statPeak, a_t.statStrokes, a_t.statImpacts, a_t.statSkipped);
                a_t.statT = 0.0f;
                a_t.statMin = 1e9f;
                a_t.statMax = 0.0f;
                a_t.statPeak = 0.0f;
                a_t.statImpacts = a_t.statStrokes = a_t.statSkipped = 0;
            }
        }

        if (!thrust) return;
        ++a_t.statStrokes;
        const float now = Now();
        V3          contact = best->contact->world.translate;
        if (SoundActive()) {
            // with the impact sounds every thrust that lands counts: a sound is the proof that the two collide
            a_t.landContact = contact;
            a_t.landStroke = *thrust;
            const auto act = a_t.timing.OnThrust(now, a_t.lastImpact);
            if (act == ImpactTiming::Thrust::kRipple) {
                Fire(a_t, &contact, ThrustStrength(thrust->peak), std::format("thrust landed, {} at {:.1f}, approach {:.0f}/s", best->name, thrust->dmin, thrust->peak),
                    true);
                return;
            }
            if (act == ImpactTiming::Thrust::kSkip) return;   // a sound confirmed it, but the last wave is still crossing
        }
        // motion detection: a thrust that lands about as close to her as his other recent thrusts, within
        // ContactDistance (ContactGate: wherever her body, his and the pose put the point where they meet), fast enough,
        // and MinInterval after her last ripple; the same strength as a thrust the sounds confirm, whatever the pose
        if (!MotionActive()) return;
        const bool met = a_t.landings.Lands(now, thrust->dmin, cfg.contactDistance);
        if (!met || thrust->peak < cfg.minApproach || now - a_t.lastImpact < cfg.minInterval) return;
        Fire(a_t, &contact, ThrustStrength(thrust->peak), std::format("thrust landed, {} at {:.1f}, approach {:.0f}/s (motion)", best->name, thrust->dmin, thrust->peak),
            true);
    }

    // ------------------------------------------------------------------------------------------------ drawing
    // The shape's buffer for this frame: the current data (in the swapped-in layout) with the rest positions of the
    // ripple's vertices moved along their normals; normals tilted on meshes with ordinary normal maps; colours = rest
    // colour * Shade().
    // a_alive: her 3D is the one her shapes were scanned from (Alive) - her skeleton may be read
    void Draw(RShape& a_s, float a_now, bool a_alive)
    {
        // Debug: the render passes the shader drew with after its vertex colour flag changed - the lighting technique
        // with vertex colours has bit 0 set (vc 1); "none" = she was not drawn in those frames
        if (a_s.passLog && --a_s.passLog == 0 && a_s.passProp) {
            std::string list;
            int         n = 0;
            for (auto* p = a_s.passProp->renderPassList.head; p && n < 8; p = p->next, ++n)
                list += std::format(" {:08X} (vc {})", p->passEnum, (p->passEnum - 0x4800002Du) & 1u);
            SKSE::log::info("  '{}': render passes{}, state {:#x}, vertex colour flag {}", a_s.name, list.empty() ? " none" : list,
                static_cast<std::uint32_t>(a_s.passProp->lastRenderPassState),
                a_s.passProp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexColors) ? "on" : "off");
            a_s.passProp.reset();
        }
        // an impact's waves are kept until the latest region's (its delay later) has run MaxAge
        // (the regions this shape has: one switched off in the tab keeps rippling until her meshes are set up again)
        float maxDelay = 0.0f;
        for (std::uint8_t l = 0; l < kLobes; ++l)
            if (a_s.lobes & (1u << l)) maxDelay = std::max(maxDelay, cfg.regions[kRegionOf[l]].delay);
        std::erase_if(a_s.events, [&](const Event& e) { return a_now - e.t0 > cfg.maxAge + maxDelay; });
        if (a_s.events.empty() || a_s.shared) {
            a_s.events.clear();
            Restore(a_s);
            return;
        }
        if (!StillValid(a_s)) {   // changed under us: what is still ours goes back now (and the flag off); Refresh rescans her
            Restore(a_s);
            return;
        }
        if (!SwapIn(a_s)) {
            a_s.events.clear();
            return;
        }
        // copies of her body under her 3D with a vertex colour flag on (a RaceMenu overlay built while she ripples copies
        // her shader's flags): BeforeRender and Restore watch them. One stays watched until its flag is off, wherever
        // it draws from by then.
        if (a_s.layered) {
            const auto* herNow = PartitionOf(a_s.geom.get());
            std::erase_if(a_s.flagged, [](const ObservedColour& a_item) {
                auto* sp = ShaderProp(a_item.geometry.get());
                return sp != a_item.shader.get() || !sp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexColors);
            });
            ForOtherDrawers(a_s.top.get(), a_s.geom.get(), false, [&](RE::BSGeometry* g, auto* p, const auto&) {
                if (!p || (p != a_s.part.get() && p != herNow)) return;
                auto* sp = ShaderProp(g);
                if (sp && sp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexColors) &&
                    std::none_of(a_s.flagged.begin(), a_s.flagged.end(), [&](const auto& f) { return f.geometry.get() == g; }))
                    a_s.flagged.push_back({ RE::NiPointer<RE::BSGeometry>(g), RE::NiPointer<RE::BSShaderProperty>(sp) });
            });
        }
        auto* ctx = Context();
        if (!ctx) return;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (HRESULT hr = ctx->Map(a_s.upload.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m); FAILED(hr) || !m.pData) {
            static bool once = false;
            if (!once) {
                once = true;
                SKSE::log::error("'{}': could not map the vertex buffer (hr {:#x})", a_s.name, static_cast<std::uint32_t>(hr));
            }
            return;
        }
        auto* out = static_cast<std::uint8_t*>(m.pData);
        std::memcpy(out, a_s.curRaw, a_s.curBytes);
        // the colour layer: white everywhere (her data holds the position's w there), the bands below on top
        if (a_s.layered) PaintWhite(out, a_s.vcount, a_s.curStride, static_cast<std::uint32_t>(a_s.curCOff));
        const bool writeC = a_s.colour != Colour::kNone && a_s.curCOff >= 0;
        const bool needsGradient = a_s.writeN || writeC;
        // shading light: above and behind her (butt, thighs) - above and in front of her for the belly and breasts. Or (Band
        // light = camera) above the viewer's side of her, as high as the fixed light, for every region: from behind her
        // that is the fixed light itself. (Her skeleton is read only while it is alive; otherwise the fixed light.)
        const V3 lBack = Normalized({ 0.0f, -0.45f, 0.89f }), lFront = Normalized({ 0.0f, 0.45f, 0.89f });
        const bool aa = cfg.allAround;
        bool       camLight = false;
        V3         lCam{};
        if (cfg.bandLight == 1 && a_alive)
            if (auto* pcam = RE::PlayerCamera::GetSingleton(); pcam && pcam->cameraRoot)
                if (auto inv = WorldToSkin(a_s)) {
                    V3 toCam = *inv * pcam->cameraRoot->world.translate - a_s.mid;
                    toCam.z = 0.0f;   // only the side she is seen from: the light's height stays the fixed light's
                    if (toCam.Length() > 1e-3f) {
                        lCam = Normalized(Mul(Normalized(toCam), 0.45f) + V3(0.0f, 0.0f, 0.89f));
                        camLight = true;
                    }
                }
        // each region's wave this frame: the [Ripple] wave with its multipliers, its strength and delay (Regions.h)
        struct Run
        {
            WaveConfig wave;
            float      strength, delay;
        };
        std::array<Run, kRegionCount> run{};
        for (int r = 0; r < kRegionCount; ++r) {
            run[r] = { WaveFor(cfg.wave, cfg.regions[r]), cfg.regions[r].strength, cfg.regions[r].delay };
            if (r == kButt || r == kThighs) run[r].wave = Scaled(run[r].wave, a_s.waveScale);   // (her body's size: BuildShape)
        }
        struct FrameEvent
        {
            const Event* event;
            std::array<PreparedWave, kRegionCount> sample{};
            std::array<std::span<const float>, kRegionCount> profile{};
            unsigned active = 0;
        };
        // Bound the work and keep exact sampling for small meshes or waves with very sharp features.
        constexpr std::size_t kProfileBudget = 8192;
        auto& radial = a_s.radialSamples;
        radial.clear();
        std::vector<FrameEvent> frame;
        frame.reserve(a_s.events.size());
        for (const auto& event : a_s.events) {
            FrameEvent entry{ &event };
            unsigned regions = 0;
            for (int l = 0; l < kLobes; ++l)
                if (event.lobes & (1u << l)) regions |= 1u << kRegionOf[l];
            for (int r = 0; r < kRegionCount; ++r) {
                if (!(regions & (1u << r))) continue;
                const auto& rn = run[r];
                const float tau = a_now - event.t0 - rn.delay;
                if (tau < 0.0f || tau > cfg.maxAge) continue;
                entry.active |= 1u << r;
                const auto& w = rn.wave;
                const float strength = event.s * rn.strength;
                const auto prepared = PrepareWave(w, tau, strength, r == kBreasts);
                entry.sample[r] = prepared;
                if (!CanSampleWave(w, strength, cfg.motionScale, writeC ? cfg.shade.gain : 0.0f)) continue;
                const auto maxRadius = std::max(prepared.travel + 4.0f * w.packetWidth, 4.0f * w.dentRadius);
                const float required = std::ceil((maxRadius + 0.05f) * kRadialSamplesPerUnit) + 3.0f;
                const auto available = std::min(kProfileBudget - radial.size(), a_s.idx.size() / 4);
                if (!(required >= 4.0f && required <= static_cast<float>(available))) continue;
                const auto count = static_cast<std::size_t>(required);
                const auto first = radial.size();
                if (radial.capacity() < kProfileBudget) radial.reserve(kProfileBudget);
                for (std::size_t i = 0; i < count; ++i)
                    radial.push_back(Field(w, static_cast<float>(i) / kRadialSamplesPerUnit, prepared));
                entry.profile[r] = { radial.data() + first, count };
            }
            if (entry.active) frame.push_back(entry);
        }
        for (std::size_t i = 0; i < a_s.idx.size(); ++i) {
            const V3& p = a_s.P[i];
            const V3& n = a_s.N[i];
            float     d = 0.0f;
            V3        grad{ 0, 0, 0 };
            bool      any = false;
            for (int slot = 0; slot < 2; ++slot) {
                const std::uint8_t lobe = slot ? a_s.lobe2[i] : a_s.cheek[i];
                if (lobe == kNoLobe) continue;
                const float  wv = slot ? a_s.w2[i] : a_s.w[i];
                const Region rgn = kRegionOf[lobe];
                const Run&   rn = run[rgn];
                // one wave centre's share a_k of this vertex's wave. (An optional region - all around, the butt too - skips
                // where its packet and dent have died out: < 1e-6 of the wave.)
                const auto add = [&](const V3& rel, float r, const PreparedWave& a_sample, std::span<const float> a_profile, float a_k) {
                    if (a_sample.frontWidth > 0.0f && a_sample.dent == 0.0f && r - 0.05f >= a_sample.travel) return;
                    if ((rgn != kButt || aa) && std::fabs(r - a_sample.travel) > 4.0f * rn.wave.packetWidth && r > 4.0f * rn.wave.dentRadius)
                        return;
                    const float f = SampleField(rn.wave, r, a_sample, a_profile);
                    const float k = wv * a_k;
                    any = true;
                    d += f * k;
                    if (needsGradient && r > 1e-5f) {
                        const float df = (SampleField(rn.wave, r + 0.05f, a_sample, a_profile) -
                            SampleField(rn.wave, std::max(0.0f, r - 0.05f), a_sample, a_profile)) / 0.1f;
                        V3 u = Mul(rel, 1.0f / r);
                        V3 ut = u - Mul(n, Dot(u, n));
                        grad += Mul(ut, df * k);
                    }
                };
                for (const auto& entry : frame) {
                    const auto& e = *entry.event;
                    if (!(entry.active & (1u << rgn)) || !(e.lobes & (1u << lobe))) continue;
                    const auto& sample = entry.sample[rgn];
                    const auto profile = entry.profile[rgn];
                    // all around: the twin centre on her other side blends in across the middle between the two (over two
                    // wavelengths), so both sides' waves are one field - no crease where the nearer centre changes
                    const int tw = aa ? kTwin[lobe] : -1;
                    const V3 rel = p - e.c[lobe];
                    const float r = rel.Length();
                    if (tw >= 0 && (e.lobes & (1u << tw))) {
                        const V3 twinRel = p - e.c[tw];
                        const float twinR = twinRel.Length();
                        const float own = Smooth((twinR - r) / (2.0f * rn.wave.wavelength) + 0.5f);
                        if (own > 0.0f) add(rel, r, sample, profile, own);
                        if (own < 1.0f) add(twinRel, twinR, sample, profile, 1.0f - own);
                    } else {
                        add(rel, r, sample, profile, 1.0f);
                    }
                }
            }
            if (!any) continue;   // at rest: the copied data already holds it
            const std::size_t at = static_cast<std::size_t>(a_s.idx[i]) * a_s.curStride;
            auto*             v = out + at;
            // MotionScale: the movement and the lighting tilt that goes with it; the bands below keep the wave's own slope
            WritePos(v, a_s.fullPrec, p + Mul(n, d * cfg.motionScale));
            if (a_s.writeN) WriteNormal(v + a_s.nOff, Normalized(a_s.Nst[i] - Mul(grad, cfg.motionScale)));
            if (writeC) {
                const V3&   L = camLight ? lCam : (kRegionOf[a_s.cheek[i]] == kBelly || kRegionOf[a_s.cheek[i]] == kBreasts ? lFront : lBack);
                const V3    n2 = Normalized(n - grad);
                const auto  shade = Shade(cfg.shade, Dot(n2, L) - Dot(n, L));
                auto*       c = v + a_s.curCOff;
                const auto* c0 = a_s.curRaw + at + a_s.curCOff;   // her own colours (kFlag / kOwn); the layer's are white
                for (std::size_t k = 0; k < 3; ++k) c[k] = static_cast<std::uint8_t>(std::lround((a_s.layered ? 255.0f : c0[k]) * shade[k]));
            }
        }
        ctx->Unmap(a_s.upload.Get(), 0);
        ctx->CopyResource(a_s.mine.Get(), a_s.upload.Get());   // into the buffer that is drawn, on the GPU
    }

    // ------------------------------------------------------------------------------------------------ per frame (main thread)
    std::filesystem::file_time_type g_iniTime{};
    std::atomic<bool>               g_dataLoaded{ false };
    bool                            g_failed = false;   // an exception in a frame: off for the session

    void ResetAll()
    {
        CaptureClaps(false);
        for (auto& t : tracked)
            for (auto& s : t->shapes) Restore(*s);
        tracked.clear();
        partners.clear();
        FlushGraveyard(true);
    }

    void UpdateConfig(Config a_c)
    {
        const bool globs = a_c.clapGlobs != cfg.clapGlobs;
        const bool trigger = a_c.soundTrigger != cfg.soundTrigger || a_c.motionTrigger != cfg.motionTrigger;
        const bool soundEnabled = a_c.soundTrigger && !cfg.soundTrigger;
        if (a_c.maxEvents < cfg.maxEvents) {
            const auto limit = static_cast<std::size_t>(a_c.maxEvents);
            for (auto& t : tracked)
                for (auto& s : t->shapes)
                    if (s->events.size() > limit)
                        s->events.erase(s->events.begin(), s->events.end() - static_cast<std::ptrdiff_t>(limit));
        }
        cfg = std::move(a_c);
        g_testKey = cfg.testKey;
        g_logSteps = cfg.debug;
        g_slFollow = cfg.sexLab;
        if ((globs || soundEnabled) && cfg.soundTrigger && g_dataLoaded.load()) BuildClapIDs();
        if (globs || trigger)
            for (auto& t : tracked) t->timing = {};
        if ((globs || trigger) && cfg.soundTrigger && !soundHooks)
            SKSE::log::warn("impact sounds: the sound hooks are installed only at game start (Trigger = sound / both then) - motion detection until a restart");
    }

    bool NeedsRescan(const Config& a_old, const Config& a_new);

    void ApplyConfig(Config a_c)
    {
        const bool rescan = NeedsRescan(cfg, a_c);
        UpdateConfig(std::move(a_c));
        ++g_cfgGen;
        LogConfig(cfg);
        if (sceneTable) LogSceneCounts(*sceneTable, cfg.rules);
        for (auto& t : tracked) {
            if (rescan) t->rescan = true;
            t->ruleLine.clear();
        }
    }

    void CheckIni(Clock::time_point a_now, bool a_force = false)
    {
        static Clock::time_point last{};
        if (!a_force && a_now - last < std::chrono::seconds(1)) return;
        last = a_now;
        std::error_code ec;
        const auto      t = std::filesystem::last_write_time(kIni, ec);
        if (ec || t == g_iniTime) return;
        auto config = ReadConfig();
        if (!config) return;   // a temporarily locked INI must not replace the running settings or be marked read
        g_iniTime = t;
        SKSE::log::info("ini changed - reloading");
        ApplyConfig(std::move(*config));
    }

    // ------------------------------------------------------------------------------------------------ the F11 settings tab
    // SKSE Menu Framework's window (SMF.h), when that framework is installed: every setting live. The tab edits a copy of
    // the settings; the frame (Tick) takes it over and saves to the ini once the controls rest. Mesh settings also
    // schedule a rescan. Changes made directly in the ini are picked up by CheckIni.

    // the settings that are fixed when her meshes are set up: a change needs them set up anew
    bool NeedsRescan(const Config& a_old, const Config& a_new)
    {
        if (a_old.regionScale != a_new.regionScale || a_old.shading != a_new.shading || a_old.addColourLayer != a_new.addColourLayer ||
            a_old.tiltNormals != a_new.tiltNormals || a_old.allAround != a_new.allAround)
            return true;
        for (int r = kThighs; r < kRegionCount; ++r)
            if (a_old.regions[r].enabled != a_new.regions[r].enabled || (a_new.regions[r].enabled && a_old.regions[r].size != a_new.regions[r].size))
                return true;
        return false;
    }

    std::string Num(float a_v) { return std::format("{}", a_v); }   // the shortest text that reads back as the same float

    // the ini's keys and their values now (the first name is the one written; the others are older names it may carry)
    std::vector<std::pair<std::vector<std::string>, std::string>> IniValues(const Config& a_c)
    {
        const auto b = [](bool a_v) { return std::string(a_v ? "1" : "0"); };
        const auto& w = a_c.wave;
        std::vector<std::pair<std::vector<std::string>, std::string>> v{
            { { "Enabled" }, b(a_c.enabled) },
            { { "Debug" }, b(a_c.debug) },
            { { "TestKey" }, std::format("0x{:02X}", a_c.testKey) },
            { { "Rules" }, b(a_c.rules.enabled) },
            { { "OutsideScenes", "OutsideOStim" }, b(a_c.rules.outsideOStim) },
            { { "SexLab" }, b(a_c.sexLab) },
            { { "ExcludeModpacks" }, ini::ListText(a_c.rules.excludeModpacks) },
            { { "ExcludeScenePrefixes" }, ini::ListText(a_c.rules.excludePrefixes) },
            { { "MinSpeed" }, Num(a_c.rules.minSpeed) },
            { { "MaxSpeed" }, Num(a_c.rules.maxSpeed) },
            { { "MinStage" }, std::to_string(a_c.rules.minStage) },
            { { "MaxStage" }, std::to_string(a_c.rules.maxStage) },
            { { "Amplitude" }, Num(w.amplitude) },
            { { "WaveSpeed" }, Num(w.waveSpeed) },
            { { "Wavelength" }, Num(w.wavelength) },
            { { "PacketWidth" }, Num(w.packetWidth) },
            { { "Decay" }, Num(w.decay) },
            { { "Spread" }, Num(w.spread) },
            { { "DentDepth" }, Num(w.dentDepth) },
            { { "DentRadius" }, Num(w.dentRadius) },
            { { "DentTime" }, Num(w.dentTime) },
            { { "MotionScale" }, Num(a_c.motionScale) },
            { { "RegionScale", "ButtSize" }, Num(a_c.regionScale) },
            { { "MaxAge" }, Num(a_c.maxAge) },
            { { "MaxEvents" }, std::to_string(a_c.maxEvents) },
            { { "Shading" }, b(a_c.shading) },
            { { "AddColourLayer" }, b(a_c.addColourLayer) },
            { { "ShadeGain" }, Num(a_c.shade.gain) },
            { { "ShadeDarkest" }, Num(a_c.shade.darkest) },
            { { "ShadeTint" }, std::format("{}, {}, {}", Num(a_c.shade.tint[0]), Num(a_c.shade.tint[1]), Num(a_c.shade.tint[2])) },
            { { "TiltNormals" }, b(a_c.tiltNormals) },
            { { "BandLight" }, a_c.bandLight == 1 ? "camera" : "fixed" },
            { { "AllAround" }, b(a_c.allAround) },
            { { "Trigger" }, a_c.soundTrigger && a_c.motionTrigger ? "both" : (a_c.soundTrigger ? "sound" : "motion") },
            { { "Strength", "SoundStrength" }, Num(a_c.soundStrength) },
            { { "ClapSounds" }, ini::ListText(a_c.clapGlobs) },
            { { "MinApproachSpeed" }, Num(a_c.minApproach) },
            { { "ContactDistance" }, Num(a_c.contactDistance) },
            { { "MinInterval" }, Num(a_c.minInterval) },
            { { "ScanDistance" }, Num(a_c.scanDistance) },
            { { "PartnerDistance" }, Num(a_c.partnerDistance) },
            { { "ThrustForce" }, b(a_c.thrustForce) },
            { { "SettleJiggle" }, b(a_c.settle) },
        };
        for (int r = 0; r < kRegionCount; ++r) {
            const std::string n(kRegionNames[r]);
            const auto&       rc = a_c.regions[r];
            if (r != kButt) {
                v.push_back({ { n + "Enabled" }, b(rc.enabled) });
                v.push_back({ { n + "Size" }, Num(rc.size) });
            }
            v.push_back({ { n + "Strength" }, Num(rc.strength) });
            v.push_back({ { n + "Delay" }, Num(rc.delay) });
            v.push_back({ { n + "Speed" }, Num(rc.speed) });
            v.push_back({ { n + "Wavelength" }, Num(rc.wavelength) });
            v.push_back({ { n + "Decay" }, Num(rc.decay) });
            v.push_back({ { n + "Dent" }, Num(rc.dent) });
        }
        return v;
    }

    // The ini with a_c's values: every "Key = value" line it has gets the value (its key's spelling and the comments around
    // it stay), a key it lacks is added at the end, under a note. Its new time is ours: CheckIni does not reload it.
    enum class SaveResult { kSaved, kChanged, kFailed };

    SaveResult WriteConfig(const Config& a_c)
    {
        const std::filesystem::path iniPath(kIni);
        std::error_code ec;
        const auto diskTime = std::filesystem::last_write_time(iniPath, ec);
        const bool existed = !ec;
        if (ec && ec != std::errc::no_such_file_or_directory) {
            SKSE::log::error("settings tab: could not check {}", kIni);
            return SaveResult::kFailed;
        }
        if (existed && diskTime != g_iniTime) return SaveResult::kChanged;
        std::string text;
        if (existed) {
            std::ifstream in(iniPath, std::ios::binary);
            std::array<char, 4096> block;
            while (in.read(block.data(), block.size())) text.append(block.data(), block.size());
            text.append(block.data(), static_cast<std::size_t>(in.gcount()));
            if (in.bad() || !in.eof()) {
                SKSE::log::error("settings tab: could not read {}", kIni);
                return SaveResult::kFailed;
            }
        }
        const std::string nl = text.find("\r\n") != std::string::npos || text.empty() ? "\r\n" : "\n";
        auto              values = IniValues(a_c);
        std::vector<bool> written(values.size(), false);
        std::string       out;
        if (text.starts_with("\xEF\xBB\xBF")) {   // a UTF-8 mark at the start stays, and the first line is read without it
            out = "\xEF\xBB\xBF";
            text.erase(0, 3);
        }
        std::size_t       pos = 0;
        while (pos < text.size()) {
            std::size_t end = text.find('\n', pos);
            if (end == std::string::npos) end = text.size();
            std::string line = text.substr(pos, end - pos);
            pos = end + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const std::string_view t = detail::Trim(line);
            if (!t.empty() && t[0] != ';' && t[0] != '#' && t[0] != '[')
                if (const auto eq = t.find('='); eq != std::string_view::npos) {
                    const std::string_view keyText = detail::Trim(t.substr(0, eq));
                    const std::string      key = Lowered(keyText);
                    for (std::size_t i = 0; i < values.size(); ++i) {
                        if (std::none_of(values[i].first.begin(), values[i].first.end(), [&](const std::string& k) { return Lowered(k) == key; })) continue;
                        line = std::format("{} = {}", keyText, values[i].second);
                        written[i] = true;
                        break;
                    }
                }
            out += line + nl;
        }
        std::string added;
        for (std::size_t i = 0; i < values.size(); ++i)
            if (!written[i]) added += std::format("{} = {}{}", values[i].first.front(), values[i].second, nl);
        if (!added.empty()) out += nl + "; Added by the settings tab (settings this file didn't have yet)" + nl + added;   // (sections don't matter)
        const std::filesystem::path temp = std::format("{}.{}.tmp", kIni, GetCurrentProcessId());
        std::ofstream              o(temp, std::ios::binary | std::ios::trunc);
        if (!o) {
            SKSE::log::error("settings tab: could not open {} for writing", temp.string());
            return SaveResult::kFailed;
        }
        o.write(out.data(), static_cast<std::streamsize>(out.size()));
        o.close();
        std::error_code stampError;
        const auto savedTime = std::filesystem::last_write_time(temp, stampError);
        if (o) {
            const auto currentTime = std::filesystem::last_write_time(iniPath, ec);
            const bool changed = (!ec && (!existed || currentTime != diskTime)) ||
                                 (existed && ec == std::errc::no_such_file_or_directory);
            if (changed) {
                std::filesystem::remove(temp, ec);
                return SaveResult::kChanged;
            }
            if (!ec || ec == std::errc::no_such_file_or_directory) {
                ec.clear();
                // Require a same-volume replacement even if a mod manager redirects the paths.
                if (!MoveFileExW(temp.c_str(), iniPath.c_str(), MOVEFILE_REPLACE_EXISTING))
                    ec.assign(static_cast<int>(GetLastError()), std::system_category());
            }
        }
        if (!o || ec) {
            SKSE::log::error("settings tab: could not write {}", kIni);
            std::filesystem::remove(temp, ec);
            return SaveResult::kFailed;
        }
        if (!stampError) g_iniTime = savedTime;   // an external edit after replacement must still be detected
        SKSE::log::info("settings tab: saved to {}", kIni);
        LogConfig(a_c);
        return SaveResult::kSaved;
    }

    namespace Menu
    {
        namespace IG = SMF::ImGui;
        std::mutex         lock;   // the tab's copy and requests (the tab and Tick are both on the main thread; kept safe anyway)
        Config             working;
        std::string        excludePacksText, excludePrefixesText, clapSoundsText;
        std::uint32_t      workingGen = 0;   // the settings generation (g_cfgGen) working was copied from
        std::uint32_t      saveGen = 0;
        bool               have = false, live = false, defaults = false;
        bool               saveFailed = false;
        Clock::time_point  rescanAt{};   // her meshes are set up again then (the last change to a setting that shapes them + 0.4 s)
        Clock::time_point  saveAt{};     // the ini is written then (the last change + 0.8 s: no writing while a slider moves)
        Clock::time_point  armedUntil{}; // Defaults was clicked once: a second click before then resets
        bool               registered = false;

        // The looks: the wave's own settings, set together (Bouncy = the shipped ones)
        struct Look
        {
            const char* name;
            float       amplitude, speed, wavelength, packet, decay, spread, motion, maxAge;
        };
        constexpr std::array<Look, 3> kLooks{ { { "Subtle##br.look0", 0.55f, 44.0f, 4.0f, 2.5f, 0.28f, 6.0f, 1.6f, 0.9f },
            { "Bouncy##br.look1", 0.8f, 40.0f, 4.5f, 3.0f, 0.36f, 7.0f, 2.0f, 1.0f },
            { "Jelly##br.look2", 1.0f, 32.0f, 5.5f, 3.5f, 0.5f, 9.0f, 2.4f, 1.4f } } };

        bool IsLook(const Config& a_c, const Look& a_l)
        {
            const auto same = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };
            const auto& w = a_c.wave;
            return same(w.amplitude, a_l.amplitude) && same(w.waveSpeed, a_l.speed) && same(w.wavelength, a_l.wavelength) &&
                   same(w.packetWidth, a_l.packet) && same(w.decay, a_l.decay) && same(w.spread, a_l.spread) && same(a_c.motionScale, a_l.motion) &&
                   same(a_c.maxAge, a_l.maxAge);
        }

        void SetLook(Config& a_c, const Look& a_l)
        {
            auto& w = a_c.wave;
            w.amplitude = a_l.amplitude;
            w.waveSpeed = a_l.speed;
            w.wavelength = a_l.wavelength;
            w.packetWidth = a_l.packet;
            w.decay = a_l.decay;
            w.spread = a_l.spread;
            a_c.motionScale = a_l.motion;
            a_c.maxAge = a_l.maxAge;
        }

        bool Slider(const char* a_label, float* a_v, float a_lo, float a_hi, const char* a_fmt = "%.2f", const char* a_tip = nullptr)
        {
            const bool c = IG::SliderFloat(a_label, a_v, a_lo, a_hi, a_fmt, IG::ImGuiSliderFlags_AlwaysClamp);
            if (a_tip) IG::SetItemTooltip("%s", a_tip);
            return c;
        }

        bool SliderI(const char* a_label, int* a_v, int a_lo, int a_hi, const char* a_tip = nullptr)
        {
            const bool c = IG::SliderInt(a_label, a_v, a_lo, a_hi, "%d", IG::ImGuiSliderFlags_AlwaysClamp);
            if (a_tip) IG::SetItemTooltip("%s", a_tip);
            return c;
        }

        bool Check(const char* a_label, bool* a_v, const char* a_tip = nullptr)
        {
            const bool c = IG::Checkbox(a_label, a_v);
            if (a_tip) IG::SetItemTooltip("%s", a_tip);
            return c;
        }

        bool EditList(const char* a_label, std::string& a_text, std::vector<std::string>& a_values, bool a_lower, const char* a_tip)
        {
            // An INI reload replaces the draft; ImGui must drop the old active text buffer too.
            IG::PushID(static_cast<int>(workingGen));
            const bool edited = IG::InputText(a_label, a_text);
            IG::SetItemTooltip("%s Comma-separated.", a_tip);
            IG::PopID();
            if (!edited) return false;
            auto values = ini::List(std::string_view(a_text).substr(0, a_text.find(';')), a_lower);
            if (values == a_values) return false;
            a_values = std::move(values);
            return true;
        }

        void __stdcall Render()
        {
            if (GetCurrentThreadId() != g_mainThread) {   // (the framework draws on the main thread; nothing is shared otherwise)
                static bool once = false;
                if (!once) {
                    once = true;
                    SKSE::log::warn("settings tab: drawn on thread {} instead of the main thread - not shown", GetCurrentThreadId());
                }
                return;
            }
            std::scoped_lock l(lock);
            if (!have || workingGen != g_cfgGen) {   // first open, or the ini was read again since
                working = cfg;
                excludePacksText = ini::ListText(working.rules.excludeModpacks);
                excludePrefixesText = ini::ListText(working.rules.excludePrefixes);
                clapSoundsText = ini::ListText(working.clapGlobs);
                have = true;
                workingGen = g_cfgGen;
            }
            auto& c = working;
            bool  ch = false;
            IG::TextDisabled("%s %s", BR_TITLE, kVersion);
            if (IG::Button("Test ripple##br.test")) testRequested = true;
            IG::SameLine();
            ch |= Check("Enabled##br.enabled", &c.enabled);
            if (saveFailed)
                IG::TextWrapped("The last Recoiling Buns settings save failed. See RecoilingBuns.log.");

            IG::SeparatorText("Look");
            for (std::size_t i = 0; i < kLooks.size(); ++i) {
                if (i) IG::SameLine();
                if (IG::RadioButton(kLooks[i].name, IsLook(c, kLooks[i]))) {
                    SetLook(c, kLooks[i]);
                    ch = true;
                }
            }
            ch |= Slider("Strength##br.f.str", &c.soundStrength, 0.0f, 1.0f, "%.2f");
            ch |= Slider("Size##br.f.sz", &c.regionScale, 0.5f, 15.0f, "%.2f", "Area around her butt");
            ch |= Slider("Wobble##br.f.wb", &c.wave.decay, 0.01f, 10.0f, "%.2f s", "How long each wave lasts");
            ch |= Slider("Shading##br.f.sh", &c.shade.gain, 0.0f, 20.0f, "%.2f", "How dark the bands get");

            IG::SeparatorText("Also ripple");
            ch |= Check("Thighs##br.f.th", &c.regions[kThighs].enabled);
            IG::SameLine();
            ch |= Check("Belly##br.f.be", &c.regions[kBelly].enabled);
            IG::SameLine();
            ch |= Check("Breasts##br.f.br", &c.regions[kBreasts].enabled);

            IG::Spacing();
            if (IG::CollapsingHeader("Advanced##br.adv")) {
                if (IG::TreeNode("Body parts##br.a.parts")) {
                    ch |= Check("All around##br.aa", &c.allAround, "No edges between body parts");
                    for (int r = 0; r < kRegionCount; ++r) {
                        auto& rc = c.regions[r];
                        IG::PushID(r);
                        IG::SeparatorText(std::string(kRegionNames[r]).c_str());
                        if (r != kButt) ch |= Check("On##en", &rc.enabled);
                        IG::BeginDisabled(r != kButt && !rc.enabled);
                        ch |= Slider("Strength##st", &rc.strength, 0.0f, 5.0f, "%.2f");
                        if (r == kButt)
                            ch |= Slider("Size##sz", &c.regionScale, 0.5f, 15.0f, "%.2f");
                        else
                            ch |= Slider("Size##sz", &rc.size, 0.2f, 15.0f, "%.2f");
                        ch |= Slider("Delay##dl", &rc.delay, 0.0f, 1.0f, "%.3f s");
                        ch |= Slider("Speed x##sp", &rc.speed, 0.05f, 10.0f, "%.2f");
                        ch |= Slider("Wavelength x##wl", &rc.wavelength, 0.1f, 10.0f, "%.2f");
                        ch |= Slider("Decay x##dc", &rc.decay, 0.05f, 10.0f, "%.2f");
                        ch |= Slider("Dent x##dn", &rc.dent, 0.0f, 10.0f, "%.2f");
                        IG::EndDisabled();
                        IG::PopID();
                    }
                    IG::TreePop();
                }
                if (IG::TreeNode("Wave##br.a.wave")) {
                    ch |= Slider("Amplitude##br.amp", &c.wave.amplitude, 0.0f, 5.0f, "%.2f");
                    ch |= Slider("Motion scale##br.ms", &c.motionScale, 0.0f, 5.0f, "%.2f");
                    ch |= Slider("Wave speed##br.ws", &c.wave.waveSpeed, 1.0f, 1000.0f, "%.1f");
                    ch |= Slider("Wavelength##br.wl", &c.wave.wavelength, 0.5f, 100.0f, "%.2f");
                    ch |= Slider("Packet width##br.pw", &c.wave.packetWidth, 0.3f, 100.0f, "%.2f", "More rings per wave");
                    ch |= Slider("Decay##br.dc", &c.wave.decay, 0.01f, 10.0f, "%.2f s");
                    ch |= Slider("Spread##br.sp", &c.wave.spread, 0.1f, 1000.0f, "%.1f");
                    ch |= Slider("Dent depth##br.dd", &c.wave.dentDepth, 0.0f, 5.0f, "%.2f");
                    ch |= Slider("Dent radius##br.dr", &c.wave.dentRadius, 0.1f, 50.0f, "%.2f");
                    ch |= Slider("Dent time##br.dt", &c.wave.dentTime, 0.005f, 5.0f, "%.3f s");
                    ch |= Slider("Max age##br.ma", &c.maxAge, 0.05f, 10.0f, "%.2f s");
                    ch |= SliderI("Waves at once##br.me", &c.maxEvents, 1, 32);
                    IG::TreePop();
                }
                if (IG::TreeNode("Shading##br.a.shade")) {
                    ch |= Check("Shading bands##br.sh", &c.shading);
                    ch |= Check("Colour layer##br.cl", &c.addColourLayer, "For bodies without vertex colours");
                    ch |= Check("Tilt normals##br.tn", &c.tiltNormals, "For clothing");
                    IG::TextUnformatted("Light");
                    IG::SameLine();
                    if (IG::RadioButton("Fixed##br.bl0", c.bandLight == 0)) c.bandLight = 0, ch = true;
                    IG::SameLine();
                    if (IG::RadioButton("Camera##br.bl1", c.bandLight == 1)) c.bandLight = 1, ch = true;
                    ch |= Slider("Band gain##br.sg", &c.shade.gain, 0.0f, 20.0f, "%.2f");
                    ch |= Slider("Darkest##br.sd", &c.shade.darkest, 0.0f, 1.0f, "%.2f");
                    ch |= IG::ColorEdit3("Tint##br.st", c.shade.tint.data(), IG::ImGuiColorEditFlags_Float);
                    IG::TreePop();
                }
                if (IG::TreeNode("When it ripples##br.a.rules")) {
                    ch |= Check("Rules##br.ru", &c.rules.enabled, "Off: every thrust ripples");
                    ch |= Check("Outside scenes##br.os", &c.rules.outsideOStim);
                    ch |= Check("SexLab scenes##br.slf", &c.sexLab);
                    ch |= Slider("Min speed##br.mins", &c.rules.minSpeed, 0.0f, 100.0f, "%.2fx");
                    ch |= Slider("Max speed##br.maxs", &c.rules.maxSpeed, 0.0f, 100.0f, "%.2fx", "Up to, not at");
                    ch |= SliderI("Min stage##br.minst", &c.rules.minStage, 0, 1000);
                    ch |= SliderI("Max stage##br.maxst", &c.rules.maxStage, 0, 1001, "Up to, not at");
                    ch |= EditList("Excluded OStim modpacks##br.packs", excludePacksText, c.rules.excludeModpacks, true, "Match the scene's modpack name.");
                    ch |= EditList("Excluded OStim scene prefixes##br.prefixes", excludePrefixesText, c.rules.excludePrefixes, true, "Match the start of the scene ID.");
                    IG::TreePop();
                }
                if (IG::TreeNode("Thrusts##br.a.thrusts")) {
                    constexpr const char* modes[] = { "Motion", "PPA sound", "Motion and PPA sound" };
                    int mode = c.soundTrigger ? (c.motionTrigger ? 2 : 1) : 0;
                    if (IG::Combo("Trigger##br.trig", &mode, modes, 3)) {
                        c.motionTrigger = mode != 1;
                        c.soundTrigger = mode != 0;
                        ch = true;
                    }
                    if (c.soundTrigger && !soundHooks)
                        IG::TextWrapped("Restart Skyrim to enable PPA sound detection. Motion detection is active until then.");
                    ch |= EditList("PPA impact sound files##br.claps", clapSoundsText, c.clapGlobs, false, "Paths relative to Data. * matches part of the file name.");
                    ch |= Check("Thrust force##br.tf", &c.thrustForce, "Harder thrusts, stronger ripples");
                    ch |= Check("Settle wobble##br.sj", &c.settle, "One soft wobble when he stops");
                    ch |= Slider("Min approach speed##br.map", &c.minApproach, 0.0f, 1000.0f, "%.0f /s");
                    ch |= Slider("Contact distance##br.cd", &c.contactDistance, 0.0f, 200.0f, "%.0f");
                    ch |= Slider("Min interval##br.mi", &c.minInterval, 0.0f, 5.0f, "%.2f s");
                    ch |= Slider("Scan distance##br.scan", &c.scanDistance, 100.0f, 20000.0f, "%.0f", "Search radius around the player.");
                    ch |= Slider("Partner distance##br.partner", &c.partnerDistance, 10.0f, 1000.0f, "%.0f", "Search radius around each tracked actor.");
                    IG::TreePop();
                }
                ch |= SliderI("Test key scan code##br.key", &c.testKey, 0, 255, "DirectInput scan code. 197 = Pause, 0 = off.");
                ch |= Check("Debug log##br.debug", &c.debug);
            }

            IG::Spacing();
            const bool armed = Clock::now() < armedUntil;
            if (IG::Button(armed ? "Click again to reset##br.defaults" : "Defaults##br.defaults")) {
                if (armed) {
                    defaults = true;
                    armedUntil = {};
                } else {
                    armedUntil = Clock::now() + std::chrono::seconds(3);
                }
            }
            if (ch) live = true;
        }

        // Tick, first thing: what the tab asked for
        void Consume(Clock::time_point a_now)
        {
            std::scoped_lock l(lock);
            if (defaults) {
                defaults = live = false;
                Config d;
                d.testKey = cfg.testKey;
                ApplyConfig(d);
                have = false;
                saveAt = a_now;   // (written right away)
                saveGen = g_cfgGen;
            }
            if (live && workingGen != g_cfgGen) {   // the ini was read again since the tab copied the settings: the ini wins
                live = false;
                have = false;
            }
            if (live) {
                live = false;
                const bool rescan = NeedsRescan(cfg, working);
                Config next = working;
                // A sound mode change applies now. Directory scans from typing in ClapSounds wait for autosave.
                if (next.soundTrigger == cfg.soundTrigger) next.clapGlobs = cfg.clapGlobs;
                UpdateConfig(std::move(next));
                for (auto& t : tracked) t->ruleLine.clear();
                if (rescan) rescanAt = a_now + std::chrono::milliseconds(400);
                saveAt = a_now + std::chrono::milliseconds(800);   // (each change moves it on: written once the sliders rest)
                saveGen = g_cfgGen;
            }
            if (rescanAt != Clock::time_point{} && a_now >= rescanAt) {
                rescanAt = {};
                for (auto& t : tracked) t->rescan = true;
                SKSE::log::info("settings tab: her meshes are set up again with the new settings");
            }
            if (saveAt != Clock::time_point{} && a_now >= saveAt) {
                saveAt = {};
                CheckIni(a_now, true);
                if (saveGen != g_cfgGen) {
                    saveFailed = false;
                    return;
                }
                if (have && workingGen == g_cfgGen && working.clapGlobs != cfg.clapGlobs) {
                    Config next = cfg;
                    next.clapGlobs = working.clapGlobs;
                    UpdateConfig(std::move(next));
                }
                const auto result = WriteConfig(cfg);
                saveFailed = result == SaveResult::kFailed;
                if (result == SaveResult::kChanged) CheckIni(a_now, true);
            }
        }

        // a_last: the last try (logged when the framework isn't there)
        void Register(bool a_last)
        {
            if (registered) return;
            if (SMF::AddSectionItem(BR_TITLE "/Settings", Render)) {
                registered = true;
                SKSE::log::info("settings tab: added to SKSE Menu Framework's window");
            } else if (a_last) {
                SKSE::log::info("settings tab: SKSE Menu Framework isn't installed - the ini holds every setting");
            }
        }
    }

    void TickFrame()
    {
        ++frameNo;
        const auto now = Clock::now();
        CheckIni(now);
        Menu::Consume(now);
        if (!sceneTable && g_tableReady.load()) {
            std::scoped_lock l(g_tableLock);
            sceneTable = g_tableDone;
        }
        UpdateScenes(now);
        UpdateSexLab(now);
        if (!cfg.enabled) {
            CaptureClaps(false);
            if (!tracked.empty()) {
                ResetAll();
                SKSE::log::info("Enabled = 0 - every mesh is back as the game set it up");
            }
            lastFrame = {};
            testRequested = false;   // (a test asked for now would fire whenever it is switched on again)
            return;
        }
        static const RE::BSFixedString loading(RE::LoadingMenu::MENU_NAME);
        if (auto* ui = RE::UI::GetSingleton(); ui && ui->IsMenuOpen(loading)) {
            CaptureClaps(false);
            lastFrame = {};
            testRequested = false;
            return;
        }
        CaptureClaps(SoundActive());
        // a frame longer than this (a hitch, a menu that paused the game) measures no speed: the motion detection starts
        // its distance anew, and no step is taken as longer than this
        constexpr float kHitch = 0.1f;
        float dt = lastFrame.time_since_epoch().count() ? std::chrono::duration<float>(now - lastFrame).count() : 0.0f;
        lastFrame = now;
        bool hitch = dt > kHitch;
        if (now - lastRefresh > std::chrono::milliseconds(500)) {
            lastRefresh = now;
            Refresh();
        }
        if (testRequested.exchange(false)) {
            auto*    player = RE::PlayerCharacter::GetSingleton();
            Tracked* best = nullptr;
            float    bd = 400.0f;
            for (auto& t : tracked) {
                auto a = t->handle.get();
                if (!a || !player || !Alive(*t)) continue;
                float d = (a->GetPosition() - player->GetPosition()).Length();
                if (d < bd) {
                    bd = d;
                    best = t.get();
                }
            }
            if (best) {
                std::string names;
                for (auto& s : best->shapes) names += std::format("{}'{}'{}", names.empty() ? "" : ", ", s->name, s->shared ? " (shared)" : "");
                if (Fire(*best, nullptr, 1.0f, std::format("test key, meshes: {}", names), false) == Fired::kNothing)
                    SKSE::log::info("test key: {} - her body mesh is shared with another woman, no ripple", best->name);
            } else {
                SKSE::log::info("test key: no woman with a supported body within 400 units");
            }
        }
        float t = Now();
        for (auto& tr : tracked) {
            if (hitch) tr->strokes.Forget();
            Detect(*tr, std::min(dt, kHitch));
        }
        ConsumeClaps();
        SoundStats();
        // his thrusts stopped after a run of ripples: one soft wobble (whatever the rules say by now - the stage may have
        // moved on to one that doesn't ripple)
        for (auto& tr : tracked)
            if (tr->settle.Due(t) && cfg.settle) Fire(*tr, nullptr, 0.5f * cfg.soundStrength, "settling after his last thrust", false);
        for (auto& tr : tracked) {
            const bool alive = cfg.bandLight == 1 && Alive(*tr);   // her skeleton may be read (Band light = camera)
            for (auto& s : tr->shapes) Draw(*s, t, alive);
        }
        FlushGraveyard(false);
    }

    // Right before the frame's render, on the main thread (the render call in Main::Update): every shader whose vertex
    // colour flag is on because of us must still draw blocks that carry colours. Between our frame and this render
    // another mod may have given her geometry a new skin partition (an immediate body morph: RaceMenu / OBody on the
    // main thread, a slider in RaceMenu) - the game's own blocks, without colours. A vertex shader reading colours from
    // a layout without them gets no input layout, and the game keeps that failure for every mesh of that layout for
    // the session: the flag goes off now, before any render pass is built (Tick puts the rest back). The same for her
    // geometry's shader should it be another one by now, and for the copies of her body Draw saw with a flag. With the
    // game paused (a menu: no frame jobs run beside the main thread) her whole 3D is walked too, for a copy made since.
    // It only ever switches flags off, so it also runs after an exception switched the ripple off.
    void BeforeRender()
    {
        if (GetCurrentThreadId() != g_mainThread) return;
        try {
            bool walk = false;
            if (auto* ui = RE::UI::GetSingleton(); ui && ui->GameIsPaused()) walk = true;
            if (auto* mn = RE::Main::GetSingleton(); mn && mn->freezeTime) walk = true;
            for (auto& tr : tracked)
                for (auto& s : tr->shapes) {
                    if (!s->swapped) continue;
                    auto* herNow = PartitionOf(s->geom.get());
                    if ((s->layered || s->flagProp) && !HasColours(herNow)) {
                        if (s->flagProp) {
                            SetVertexColours(s->flagProp.get(), false);
                            WatchPasses(*s, s->flagProp.get());
                            s->flagProp.reset();
                            static bool once = false;
                            if (!once || cfg.debug) {
                                once = true;
                                SKSE::log::info("'{}' of {}: her mesh was replaced by another mod since the last frame - vertex colours off before the render",
                                    s->name, s->who);
                            }
                        }
                        DropCopiedFlag(s->geom.get(), herNow);   // a shader of hers we did not flag
                    }
                    for (auto& observed : s->flagged) {
                        auto* g = observed.geometry.get();
                        if (ShaderProp(g) == observed.shader.get()) DropCopiedFlag(g, PartitionOf(g));
                    }
                    if (walk && s->layered)
                        ForOtherDrawers(s->top.get(), s->geom.get(), false, [&](RE::BSGeometry* g, auto* p, const auto&) {
                            if (p && (p == s->part.get() || p == herNow)) DropCopiedFlag(g, p);
                        });
                }
        } catch (...) {
        }
    }

    // The frame, on the main thread, right after Main::Update has rendered it: what we write is drawn by the next
    // frame's render, which also builds any render passes marked stale before it draws. A call from any other thread
    // is refused. Every engine write happens on the main thread: here, or in ResetAll at a new game /
    // before a load (SKSE messages, on the main thread too).
    void Tick()
    {
        if (GetCurrentThreadId() != g_mainThread) {
            static bool once = false;
            if (!once) {
                once = true;
                SKSE::log::warn("frame: called on thread {} instead of the main thread {} - skipped", GetCurrentThreadId(), g_mainThread);
            }
            return;
        }
        if (g_failed) return;
        try {
            TickFrame();
        } catch (const std::exception& e) {
            g_failed = true;
            SKSE::log::error("frame: {} - the ripple is switched off for this session", e.what());
            try {
                ResetAll();
            } catch (...) {
            }
        }
    }

    // ------------------------------------------------------------------------------------------------ hooks and events
    std::string ModuleAt(std::uintptr_t a_addr)
    {
        auto* p = reinterpret_cast<const std::uint8_t*>(a_addr);
        if (Safe::Readable(p, 14) && p[0] == 0xFF && p[1] == 0x25 && *reinterpret_cast<const std::int32_t*>(p + 2) == 0)
            a_addr = *reinterpret_cast<const std::uintptr_t*>(p + 6);
        HMODULE mod = nullptr;
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(a_addr), &mod) ||
            !mod)
            return std::format("{:X} (no module)", a_addr);
        char path[MAX_PATH]{};
        GetModuleFileNameA(mod, path, MAX_PATH);
        return std::filesystem::path(path).filename().string();
    }

    // The frame's render call in Main::Update (SE 1.5.97 +0x5D2, AE 1.6.1170 +0xA97: it takes Main in rcx and nothing
    // else, and nothing reads what it leaves in rax): BeforeRender, then the render. Without it the colour layer never
    // goes in (BuildShape): the shading bands need that check every frame.
    struct RenderHook
    {
        static void thunk(void* a_main)
        {
            BeforeRender();
            func(a_main);
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    // The game build the plugin runs on (set in SKSEPluginLoad, after the version gate) - where its two Main::Update calls
    // sit (Gate::SitesFor). On an untested build (GOG) each is looked for inside Main::Update's unwind bounds by what it
    // calls (an Address Library id); either way it must have the shape it has on the tested builds before anything is
    // written.
    Gate::Ver             g_build{};
    std::size_t GameFunctionBytes(std::uintptr_t a_fn)
    {
        if (!a_fn) return 0;
        DWORD64 imageBase = 0;
        const auto* entry = RtlLookupFunctionEntry(a_fn, &imageBase, nullptr);
        const auto& module = REL::Module::get();
        if (!entry || imageBase != module.base() || a_fn - imageBase != entry->BeginAddress || entry->EndAddress <= entry->BeginAddress) return 0;
        const auto bytes = entry->EndAddress - entry->BeginAddress;
        return bytes <= ExecutableBytes(a_fn, imageBase) ? bytes : 0;
    }

    std::vector<std::uintptr_t> CallsTo(std::uintptr_t a_fn, std::size_t a_bytes, std::uintptr_t a_target)
    {
        std::vector<std::uintptr_t> out;
        for (std::size_t i = 0; i + 5 <= a_bytes; ++i) {
            const auto* p = reinterpret_cast<const std::uint8_t*>(a_fn + i);
            if (p[0] != 0xE8) continue;
            std::int32_t displacement;
            std::memcpy(&displacement, p + 1, sizeof(displacement));
            if (a_fn + i + 5 + displacement == a_target) out.push_back(a_fn + i);
        }
        return out;
    }

    void InstallRenderHook()
    {
        const bool                      ae = REL::Module::IsAE();
        const auto                      known = Gate::SitesFor(g_build);
        const auto                      fn = GameAddress(REL::RelocationID(35565, 36564).id(), REL::Segment::textx, known.known ? known.render + 9 : 1);
        if (!fn) return;
        std::uintptr_t site = fn + known.render;
        const auto scanBytes = known.known ? 0 : GameFunctionBytes(fn);
        if (!known.known) {   // an untested build: the one call in Main::Update to the frame's render function
            const auto target = GameAddress(REL::RelocationID(35556, 36555).id(), REL::Segment::textx, 1);
            if (!target || !scanBytes) return;
            const auto calls = CallsTo(fn, scanBytes, target);
            if (calls.size() != 1) {
                SKSE::log::error("render hook: {} calls to the render function in Main::Update on this untested game version - not hooked: no shading "
                                 "bands on meshes without vertex colours, the ripple itself is unaffected",
                    calls.size());
                return;
            }
            site = calls[0];
            SKSE::log::info("render hook: the render call found at Main::Update+{:X} (untested game version)", site - fn);
        }
        const std::uintptr_t off = site - fn;
        if (off < 3 || (!known.known && off + 9 > scanBytes)) return;
        const auto*          p = reinterpret_cast<const std::uint8_t*>(site);
        // the call's neighbourhood as it is on every tested build: SE "mov rcx, rbx; call; test dil, dil; je", AE
        // "mov rcx, r12; call; test r15b, r15b; je". Anything else: nothing is touched.
        const bool shape = ae ? p[-3] == 0x49 && p[-2] == 0x8B && p[-1] == 0xCC && p[0] == 0xE8 && p[5] == 0x45 && p[6] == 0x84 && p[7] == 0xFF && p[8] == 0x74 :
                                p[-3] == 0x48 && p[-2] == 0x8B && p[-1] == 0xCB && p[0] == 0xE8 && p[5] == 0x40 && p[6] == 0x84 && p[7] == 0xFF && p[8] == 0x74;
        if (!shape) {
            SKSE::log::error("render hook: Main::Update+{:X} isn't the render call it is on the tested game builds (bytes {:02X} {:02X} {:02X}) - "
                             "no shading bands on meshes without vertex colours, the ripple itself is unaffected",
                off, p[-1], p[0], p[5]);
            return;
        }
        const std::uintptr_t before = site + 5 + *reinterpret_cast<const std::int32_t*>(p + 1);
        if (!ExecutableBytes(before)) return;
        RenderHook::func = SKSE::GetTrampoline().write_call<5>(site, RenderHook::thunk);
        g_renderHooked = true;
        SKSE::log::info("render hook: Main::Update+{:X} chained; the call went to {} before", off, ModuleAt(before));
    }

    // The once-per-frame main-thread call in Main::Update: the original first, then our frame. Whatever the original
    // leaves in rax is handed back.
    struct FrameHook
    {
        static std::uint64_t thunk()
        {
            const std::uint64_t r = func();
            Tick();
            return r;
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    void InstallFrameHook()
    {
        static bool done = false;
        if (done) return;
        done = true;
        // The call's neighbourhood as it is on every tested build: SE 1.5.97 = the empty per-frame call, a call before
        // it, "mov rcx, [rip+x]" after it; AE = the call right before AE's empty one (the same moment in the frame), then
        // that call, then the same "mov rcx, [rip+x]". Anything else: nothing is touched.
        const auto shapeAt = [](const std::uint8_t* q) {
            return REL::Module::IsAE() ? q[-5] == 0xE8 && q[0] == 0xE8 && q[5] == 0xE8 && q[10] == 0x48 && q[11] == 0x8B && q[12] == 0x0D :
                                         q[-5] == 0xE8 && q[0] == 0xE8 && q[5] == 0x48 && q[6] == 0x8B && q[7] == 0x0D;
        };
        const auto known = Gate::SitesFor(g_build);
        const auto fn = GameAddress(REL::RelocationID(35565, 36564).id(), REL::Segment::textx, known.known ? known.frame + 13 : 1);
        if (!fn) {
            SKSE::log::error("frame hook: Main::Update is outside the expected game code - ripples off");
            return;
        }
        std::uintptr_t site = fn + known.frame;
        const auto scanBytes = known.known ? 0 : GameFunctionBytes(fn);
        if (!known.known) {
            // An untested executable must reach the exact target once within Main::Update's unwind bounds.
            const auto target = GameAddress(REL::RelocationID(76765, 21873).id(), REL::Segment::textx, 1);
            const auto calls = target && scanBytes ? CallsTo(fn, scanBytes, target) : std::vector<std::uintptr_t>{};
            if (calls.size() != 1) {
                SKSE::log::error("frame hook: could not identify one call to the exact target in Main::Update on this untested game version - ripples off");
                return;
            }
            site = calls[0];
            SKSE::log::info("frame hook: the per-frame call found at Main::Update+{:X} (untested game version)", site - fn);
        }
        const std::uintptr_t off = site - fn;
        if (off < 5 || (!known.known && off + 13 > scanBytes)) return;
        const auto*          p = reinterpret_cast<const std::uint8_t*>(site);
        if (!shapeAt(p)) {
            SKSE::log::error("frame hook: Main::Update+{:X} isn't the call it is on the tested game builds (bytes {:02X} {:02X} {:02X}) - "
                             "ripples off, nothing touched",
                off, p[-5], p[0], p[5]);
            return;
        }
        // the render call first: without its check (BeforeRender) the colour layer never goes in
        const std::uintptr_t before = site + 5 + *reinterpret_cast<const std::int32_t*>(p + 1);
        if (!ExecutableBytes(before)) return;
        InstallRenderHook();
        FrameHook::func = SKSE::GetTrampoline().write_call<5>(site, FrameHook::thunk);
        SKSE::log::info("frame hook: Main::Update+{:X} chained; the call went to {} before (thread {}, plugins loaded on {})", off, ModuleAt(before),
            GetCurrentThreadId(), g_mainThread);
    }

    // the player's first update once the world runs (after the data load, a load or a new game): the frame hook goes
    // in there (main thread, outside the hooked call)
    std::atomic<bool> frameHookWanted{ false };
    struct PlayerUpdateHook
    {
        static constexpr std::size_t kSlot = 0xAD;   // all versions accepted by VersionGate are non-VR
        static void thunk(RE::PlayerCharacter* a_this, float a_delta)
        {
            if (frameHookWanted.load() && frameHookWanted.exchange(false)) InstallFrameHook();
            func(a_this, a_delta);
        }
        static inline REL::Relocation<decltype(thunk)> func;
        static void                                    Install(std::uintptr_t a_table)
        {
            REL::Relocation<std::uintptr_t> vtbl{ a_table };
            func = vtbl.write_vfunc(kSlot, thunk);
        }
    };

    class InputSink : public RE::BSTEventSink<RE::InputEvent*>
    {
    public:
        static InputSink* Get()
        {
            static InputSink s;
            return &s;
        }
        RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
        {
            const int key = g_testKey.load(std::memory_order_relaxed);
            if (!a_event || key == 0) return RE::BSEventNotifyControl::kContinue;
            for (auto* e = *a_event; e; e = e->next) {
                auto* b = e->AsButtonEvent();
                if (b && b->GetDevice() == RE::INPUT_DEVICE::kKeyboard && b->IsDown() && static_cast<int>(b->GetIDCode()) == key) testRequested = true;
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    void OnMessage(SKSE::MessagingInterface::Message* a_msg)
    {
        switch (a_msg->type) {
        case SKSE::MessagingInterface::kPostLoad:   // every plugin loaded: SKSE Menu Framework's too, if installed
            Menu::Register(false);
            break;
        case SKSE::MessagingInterface::kPostPostLoad:
            Menu::Register(true);   // (nothing when kPostLoad added it)
            ConnectOStim();
            break;
        case SKSE::MessagingInterface::kInputLoaded:
            if (auto* im = RE::BSInputDeviceManager::GetSingleton()) im->AddEventSink(InputSink::Get());
            break;
        case SKSE::MessagingInterface::kDataLoaded:
            g_dataLoaded = true;
            BuildClapIDs();
            ConnectSexLab();
            try {
                std::thread(ReadScenes, cfg.rules).detach();
            } catch (const std::exception& e) {
                SKSE::log::error("OStim scenes: the reader could not start ({}) - every OStim scene counts as unknown", e.what());
            }
            // also armed here: a world entered without a load or a new game sends neither message
            frameHookWanted = true;
            break;
        case SKSE::MessagingInterface::kPostLoadGame:
            frameHookWanted = true;
            break;
        case SKSE::MessagingInterface::kNewGame:
            ResetAll();
            ClearScenes();
            ClearSexLab();
            frameHookWanted = true;
            break;
        case SKSE::MessagingInterface::kPreLoadGame:
            ResetAll();
            ClearScenes();
            ClearSexLab();
            break;
        default:
            break;
        }
    }

    void InitLog()
    {
        auto path = SKSE::log::log_directory();
        if (!path) return;
        *path /= BR_NAME ".log";
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
        auto log = std::make_shared<spdlog::logger>("global", std::move(sink));
        log->set_level(spdlog::level::info);
        log->flush_on(spdlog::level::info);
        spdlog::set_default_logger(std::move(log));
        spdlog::set_pattern("[%H:%M:%S.%e] %v");
    }
}

SKSEPluginInfo(
    .Version = { BR_VERSION_MAJOR, BR_VERSION_MINOR, BR_VERSION_PATCH, 0 },
    .Name = BR_NAME,
    .Author = BR_AUTHOR,
    // versionIndependenceEx bit 0 = no struct use (how SKSE 2.2.x loads it on 1.6.629+), bit 1 = reads the 1.7.x Address
    // Library (format 5): SKSE 2.3.x on 1.7.x disables a plugin without it
    .StructCompatibility = static_cast<SKSE::StructCompatibility>(1u | 2u),
    .RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary)

namespace
{
    // SKSE hands over the Papyrus VM here: the library reads it from this on every build (1.7.x moved it in the game)
    bool OnVM(RE::BSScript::IVirtualMachine* a_vm)
    {
        RE::BSScript::Internal::VirtualMachine::SetSingletonFromSKSE(a_vm);
        return true;
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
    // the build check comes BEFORE CommonLib's Init (Init loads the Address Library: a build the plugin doesn't start on,
    // or a missing library file, must leave it off - never CommonLib's fatal box). VersionGate.h: the four tested builds
    // and the two GOG ones.
    const auto            ver = a_skse->RuntimeVersion();
    const BR::Gate::Ver    gv{ ver[0], ver[1], ver[2], ver[3] };
    const BR::Gate::Family family = BR::Gate::FamilyOf(gv);
    const std::string      libName = family == BR::Gate::Family::kNone ? std::string() : BR::Gate::LibraryName(gv, family);
    std::string            libraryError;
    const auto             libPath = std::filesystem::path("Data/SKSE/Plugins/" + libName).wstring();
    bool                   ours = family != BR::Gate::Family::kNone &&
                                 REL::IDDatabase::try_load(libPath.c_str(), ver, family == BR::Gate::Family::kSE ? 1 : 2, libraryError);
    if (ours) {
        MODULEINFO image{};
        ours = K32GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &image, sizeof(image)) &&
               REL::IDDatabase::get().offsets_within(image.SizeOfImage);
        if (!ours) libraryError = "address library contains offsets outside the running game image or the image size could not be verified";
    }
    if (ours) SKSE::Init(a_skse);
    BR::g_mainThread = GetCurrentThreadId();   // plugins load on the game's main thread
    BR::InitLog();                             // after Init: NG's SKSE::Init installs its own logger
    SKSE::log::info(BR_TITLE " {} on Skyrim {}", BR::kVersion, ver.string("."));
    if (family == BR::Gate::Family::kNone) {
        SKSE::log::error("this is Skyrim {} - " BR_TITLE " runs on 1.5.97, 1.6.640, 1.6.1170 and 1.7.104 (and GOG 1.6.659 / 1.6.1179); stays off "
                         "(nothing hooked)",
            ver.string("."));
        return true;   // loaded, but nothing of ours is ever called
    }
    if (!ours) {
        SKSE::log::error("the Address Library file for Skyrim {} (Data/SKSE/Plugins/{}): {} - " BR_TITLE " stays off", ver.string("."), libName,
            libraryError);
        return true;
    }
    if (!BR::Gate::Tested(gv)) SKSE::log::warn("Skyrim {} isn't one of the builds " BR_TITLE " was tested on - each hook is checked before it goes in", ver.string("."));
    BR::g_build = gv;
    const auto playerVtable = BR::GameAddress(RE::VTABLE_PlayerCharacter[0].id(), REL::Segment::rdata,
        (BR::PlayerUpdateHook::kSlot + 1) * sizeof(std::uintptr_t));
    const auto mainUpdate = BR::GameAddress(REL::RelocationID(35565, 36564).id(), REL::Segment::textx, 1);
    const auto* slot = playerVtable ? reinterpret_cast<const std::uintptr_t*>(playerVtable) + BR::PlayerUpdateHook::kSlot : nullptr;
    if (!mainUpdate || !BR::Safe::Readable(slot, sizeof(std::uintptr_t)) || !BR::ExecutableBytes(*slot)) {
        SKSE::log::error("required Address Library entries for PlayerCharacter or Main::Update are absent or outside the expected game sections - " BR_TITLE " stays off");
        return true;
    }
    SKSE::AllocTrampoline(256);   // the frame and render calls (14 bytes each), the two sound entry hooks (14 bytes + a stub each)
    BR::EnsureIni();
    {
        std::error_code ec;
        BR::g_iniTime = std::filesystem::last_write_time(BR::kIni, ec);
    }
    if (auto config = BR::ReadConfig()) BR::cfg = std::move(*config);
    else SKSE::log::warn("{} could not be read - the defaults are used", BR::kIni);
    BR::g_testKey = BR::cfg.testKey;
    BR::g_logSteps = BR::cfg.debug;
    BR::g_slFollow = BR::cfg.sexLab;
    BR::LogConfig(BR::cfg);
    BR::PlayerUpdateHook::Install(playerVtable);
    if (BR::cfg.soundTrigger) {
        BR::soundHooks = BR::InstallSoundHooks();
        if (!BR::soundHooks) SKSE::log::warn("impact sounds unavailable - motion detection is used instead");
    }
    BR::g_rawMessaging = static_cast<const SKSE::detail::SKSEMessagingInterface*>(a_skse->QueryInterface(SKSE::LoadInterface::kMessaging));
    if (auto* pap = SKSE::GetPapyrusInterface(); !pap || !pap->Register(OnVM))
        SKSE::log::warn("SexLab: the Papyrus VM could not be asked for - SexLab scenes not followed");
    SKSE::GetMessagingInterface()->RegisterListener(BR::OnMessage);
    return true;
}
