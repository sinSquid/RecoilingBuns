// Recoiling Buns: the body regions a ripple can run over. Header-only and free of game types.
//
// The butt is the region the ripple was made for. Thighs (the back of each thigh), belly and breasts are optional
// regions on the same body mesh, each with its own on/off, strength, size, delay and wave multipliers. A vertex
// belongs to at most two regions; overlapping regions share it in priority order (butt, thighs, belly, breasts), each
// later one getting only the weight the earlier ones left, so the butt's own weights never change.
#pragma once

#include "Ripple.h"

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace BR
{
    enum Region : std::uint8_t
    {
        kButt,
        kThighs,
        kBelly,
        kBreasts,
        kRegionCount
    };

    // Lobes: one wave centre each. Butt left/right, thigh left/right, belly, breast left/right.
    inline constexpr int                          kLobes = 7;
    inline constexpr std::array<Region, kLobes>    kRegionOf{ kButt, kButt, kThighs, kThighs, kBelly, kBreasts, kBreasts };
    inline constexpr std::uint8_t                  kNoLobe = 0xFF;
    // All-around blends paired regions across the middle. Each breast radiates independently from its own tip.
    inline constexpr std::array<int, kLobes> kTwin{ 1, 0, 3, 2, -1, -1, -1 };
    inline constexpr std::array<std::string_view, kRegionCount> kRegionNames{ "Butt", "Thighs", "Belly", "Breasts" };

    // Pick a surface vertex near each breast bone axis. The axial peak is favored over a shoulder or
    // cleavage vertex, even when the breast projects outward as well as forward.
    template <class Point>
    std::array<std::optional<Point>, 2> BreastTips(std::span<const Point> a_vertices, const std::array<Point, 2>& a_guides,
        const std::array<Point, 2>& a_axes, float a_midX, float a_radius)
    {
        std::array<std::optional<Point>, 2> result;
        const auto lowest = std::numeric_limits<float>::lowest();
        std::array<float, 2> best{ lowest, lowest };
        const float radiusSquared = a_radius * a_radius;
        for (const auto& p : a_vertices) {
            const std::size_t side = p.x < a_midX ? 0 : 1;
            const auto& guide = a_guides[side];
            const auto& axis = a_axes[side];
            const float x = p.x - guide.x, y = p.y - guide.y, z = p.z - guide.z;
            const float along = x * axis.x + y * axis.y + z * axis.z;
            if (along < -a_radius) continue;
            const float across = std::max(0.0f, x * x + y * y + z * z - along * along);
            if (across > radiusSquared) continue;
            const float score = along - across / a_radius;
            if (score > best[side]) {
                best[side] = score;
                result[side] = p;
            }
        }
        return result;
    }

    struct RegionConfig
    {
        bool  enabled = false;
        float strength = 1.0f;     // multiplies the impact's strength
        float size = 1.0f;         // radius in butt-bone separations (the butt uses RegionScale instead)
        float delay = 0.0f;        // seconds after the impact the region's wave starts
        float speed = 1.0f;        // multipliers on the [Ripple] wave: travel speed, wavelength, decay, dent depth
        float wavelength = 1.0f;
        float decay = 1.0f;
        float dent = 1.0f;
    };

    // The shipped defaults: the butt, every multiplier 1; the others off with settings to start tuning from (the back of
    // the thighs at the butt's own strength and wave).
    inline std::array<RegionConfig, kRegionCount> DefaultRegions()
    {
        std::array<RegionConfig, kRegionCount> r{};
        r[kButt] = { true, 1.0f, 1.5f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f };
        r[kThighs] = { false, 1.0f, 1.6f, 0.03f, 1.0f, 1.0f, 1.0f, 1.0f };
        r[kBelly] = { false, 0.4f, 1.3f, 0.05f, 1.0f, 1.0f, 1.0f, 0.5f };
        r[kBreasts] = { false, 0.5f, 1.1f, 0.08f, 1.0f, 1.0f, 1.0f, 0.0f };
        return r;
    }

    // The wave a region runs: the [Ripple] wave with the region's multipliers. With every multiplier 1 it is the [Ripple]
    // wave bit for bit (x * 1.0f == x).
    inline WaveConfig WaveFor(const WaveConfig& a_w, const RegionConfig& a_r)
    {
        WaveConfig w = a_w;
        w.waveSpeed = a_w.waveSpeed * a_r.speed;
        w.wavelength = a_w.wavelength * a_r.wavelength;
        w.decay = a_w.decay * a_r.decay;
        w.dentDepth = a_w.dentDepth * a_r.dent;
        if (w.wavelength < 0.5f) w.wavelength = 0.5f;
        if (w.decay < 0.01f) w.decay = 0.01f;
        return w;
    }
}
