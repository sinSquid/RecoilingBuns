// Recoiling Buns: the ripple wave field and the shading colour. Header-only and free of game types, so the same code
// also runs outside the game.
//
//  * Field: the surface offset (body units, along the vertex normal) of one impact at distance r from its centre,
//    tau seconds after it, at strength s: a damped wave packet running outward plus a short dent at the centre.
//  * Shade: the colour multipliers for the change in lighting a ripple causes. The body's model-space normal map
//    ignores vertex normals, so the wave is shown through the vertex colour layer as moving shading bands.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <span>

namespace BR
{
    // Ripple shape (body units / seconds). The plugin clamps the loaded values: wavelength >= 0.5,
    // packetWidth >= 0.3, decay >= 0.01; spread and dentTime are guarded inside Field.
    struct WaveConfig
    {
        float amplitude = 0.8f;     // peak height of the wave packet at strength 1
        float waveSpeed = 40.0f;    // outward speed of the packet, units per second
        float wavelength = 4.5f;    // distance between crests
        float packetWidth = 3.0f;   // gaussian width of the packet around its travelling centre
        float decay = 0.36f;        // seconds for the packet to fall to 1/e
        float spread = 7.0f;        // distance over which the packet thins as it widens (1 / sqrt falloff)
        float dentDepth = 0.7f;     // depth of the dent at the impact point at strength 1
        float dentRadius = 2.5f;    // gaussian radius of the dent
        float dentTime = 0.06f;     // seconds for the dent to fall to 1/e
    };

    // These terms are shared by all vertices sampled from the same region and impact this frame.
    struct PreparedWave
    {
        float travel, amplitude, dent, dentDecay;
        float frontWidth = 0.0f;
    };

    inline PreparedWave PrepareWave(const WaveConfig& a_c, float a_tau, float a_s, bool a_surfaceOrigin = false)
    {
        return { a_c.waveSpeed * a_tau, a_c.amplitude * a_s * std::exp(-a_tau / a_c.decay), -a_c.dentDepth * a_s,
            std::exp(-a_tau / (std::max)(0.005f, a_c.dentTime)), a_surfaceOrigin ? std::clamp(a_c.wavelength * 0.15f, 0.25f, 1.0f) : 0.0f };
    }

    // Keep the float operations within each term in the same order as the original surface formula.
    inline float Field(const WaveConfig& a_c, float a_r, const PreparedWave& a_sample)
    {
        constexpr float twoPi = 6.2831853f;
        float sft = a_r - a_sample.travel;
        if (a_sample.frontWidth > 0.0f && sft >= 0.0f) {
            if (a_sample.dent == 0.0f) return a_sample.dent;
            return a_sample.dent * std::exp(-(a_r / a_c.dentRadius) * (a_r / a_c.dentRadius)) * a_sample.dentDecay;
        }
        float packet = -std::sin(twoPi * sft / a_c.wavelength) * std::exp(-(sft / a_c.packetWidth) * (sft / a_c.packetWidth));
        if (a_sample.frontWidth > 0.0f) {
            const float arrival = (std::min)(1.0f, -sft / a_sample.frontWidth);
            packet *= arrival * arrival * (3.0f - 2.0f * arrival);
        }
        float amp = a_sample.amplitude / std::sqrt(1.0f + a_r / (std::max)(0.1f, a_c.spread));
        float dent = a_sample.dent * std::exp(-(a_r / a_c.dentRadius) * (a_r / a_c.dentRadius)) * a_sample.dentDecay;
        return amp * packet + dent;
    }

    inline float Field(const WaveConfig& a_c, float a_r, float a_tau, float a_s)
    {
        return Field(a_c, a_r, PrepareWave(a_c, a_tau, a_s));
    }

    inline constexpr float kRadialSamplesPerUnit = 16.0f;

    inline bool CanSampleWave(const WaveConfig& a_c, float a_strength, float a_motionScale, float a_shadeGain)
    {
        const float displacement = std::max(std::abs(a_c.amplitude * a_strength), std::abs(a_c.dentDepth * a_strength));
        // Sharp profiles and extreme gains can magnify interpolation errors in displacement and lighting.
        return a_c.wavelength >= 3.0f && a_c.packetWidth >= 1.25f &&
               (a_c.dentDepth == 0.0f || a_c.dentRadius >= 1.25f) &&
               displacement <= 2.0f && a_motionScale <= 3.0f && a_shadeGain <= 3.0f;
    }

    // Interpolate the smooth radial field from four neighboring samples. The first cell and points beyond the
    // sampled range use the exact formula, including the one-sided gradient sample near the centre.
    inline float SampleField(const WaveConfig& a_c, float a_r, const PreparedWave& a_wave, std::span<const float> a_profile)
    {
        const float at = a_r * kRadialSamplesPerUnit;
        // An interpolation stencil crossing the moving front must not put any wave ahead of it.
        if (a_wave.frontWidth > 0.0f && a_r >= a_wave.travel - 2.0f / kRadialSamplesPerUnit)
            return Field(a_c, a_r, a_wave);
        if (a_profile.size() < 4 || !(at >= 1.0f && at < static_cast<float>(a_profile.size() - 2)))
            return Field(a_c, a_r, a_wave);
        const auto i = static_cast<std::size_t>(at);
        const float t = at - static_cast<float>(i);
        const float a = a_profile[i - 1], b = a_profile[i], c = a_profile[i + 1], d = a_profile[i + 2];
        return b + 0.5f * t * (c - a + t * (2.0f * a - 5.0f * b + 4.0f * c - d +
            t * (3.0f * (b - c) + d - a)));
    }

    // A body bigger than the one the wave was tuned on (3BA): the same wave a_k times its size - it crosses her in the
    // same time with the same number of rings - and its height grows with the square root (a_k = 1: unchanged).
    inline WaveConfig Scaled(WaveConfig a_c, float a_k)
    {
        if (!(a_k > 0.0f) || a_k == 1.0f) return a_c;
        a_c.waveSpeed *= a_k;
        a_c.wavelength *= a_k;
        a_c.packetWidth *= a_k;
        a_c.spread *= a_k;
        a_c.dentRadius *= a_k;
        const float h = std::sqrt(a_k);
        a_c.amplitude *= h;
        a_c.dentDepth *= h;
        return a_c;
    }

    // Shading colour. gain: darkening per unit of lost lighting; darkest: the lowest multiplier a fully tinted
    // channel reaches; tint: how strongly each channel (r, g, b) follows the darkening (1, 1, 1: an even shadow; a
    // lower red gives a warmer one). The defaults are the shipped settings.
    struct ShadeConfig
    {
        float                gain = 2.0f;
        float                darkest = 0.55f;
        std::array<float, 3> tint{ 1.0f, 1.0f, 1.0f };
    };

    namespace detail
    {
        // [0, 1]; NaN -> 0.
        inline float Unit(float a_x) { return a_x > 0.0f ? (a_x < 1.0f ? a_x : 1.0f) : 0.0f; }
    }

    // Colour multipliers (r, g, b) for a change in lighting a_delta = n'.L - n.L (rippled normal against rest normal).
    // dark = clamp(-gain * delta, 0, 1 - darkest), channel k = 1 - dark * tint[k]. Exactly 1 at rest and for any
    // brightening (delta >= 0), and never above 1: the colour layer is white at rest, so swapping it in or out never
    // shows. Out-of-range settings are held in range here as well (gain >= 0, darkest and tint in [0, 1]) and a NaN
    // delta counts as rest, so the result always lies in [0, 1].
    inline std::array<float, 3> Shade(const ShadeConfig& a_c, float a_delta)
    {
        const float gain = a_c.gain > 0.0f ? a_c.gain : 0.0f;
        const float limit = detail::Unit(1.0f - detail::Unit(a_c.darkest));
        float       dark = -gain * a_delta;
        dark = dark > 0.0f ? (dark < limit ? dark : limit) : 0.0f;
        std::array<float, 3> out{};
        for (std::size_t k = 0; k < out.size(); ++k) out[k] = 1.0f - dark * detail::Unit(a_c.tint[k]);
        return out;
    }
}
