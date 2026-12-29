#pragma once

#include <juce_core/juce_core.h>
#include <SpatialCore/Core/Types.h>
#include <SpatialCore/IO/SpeakerLayout.h>

namespace spatialcore
{

//==============================================================================
// Degree-to-radian conversion
//==============================================================================
inline constexpr float degToRad (float deg) { return deg * juce::MathConstants<float>::pi / 180.0f; }

//==============================================================================
// Distance in metres (SpatialCore#16). Every distance in the library is normalised: 0 at the
// listener, 1 at the edge of the map. 1.0 stands for 10 m. DopplerVelocity and the map's ring
// labels use this scale; the attenuation curves and AirAbsorption are functions of the 0..1 value.
//==============================================================================
inline constexpr float kMetresPerUnitDistance = 10.0f;
inline float distanceToMetres (float distance) noexcept { return distance * kMetresPerUnitDistance; }

//==============================================================================
// Cartesian->Polar conversion per ITU-R BS.2127-0
// Converts ADM-OSC Cartesian (x,y,z) to polar (azimuth, elevation, distance)
//==============================================================================
inline void cartesianToPolar (float x, float y, float z,
                              float& azDeg, float& elDeg, float& dist)
{
    azDeg = std::atan2 (-x, y) * (180.0f / juce::MathConstants<float>::pi);
    float r = std::sqrt (x * x + y * y);
    elDeg = std::atan2 (z, r) * (180.0f / juce::MathConstants<float>::pi);
    dist = juce::jlimit (0.0f, 1.0f, std::sqrt (x * x + y * y + z * z));
}

//==============================================================================
// NOTE: layoutHasHeight() is declared (non-inline) in SpeakerLayout.h and
// defined once in SpeakerLayout.cpp (added in 08-05). A duplicate `inline`
// definition used to live here too (from 08-02, before SpeakerLayout.cpp's
// real implementation existed) -- MSVC's linker caught it as LNK2005/LNK1169
// multiply-defined-symbol once both TUs were linked into the same binary.
// Removed; SpeakerLayout.h is already #included above, so callers of this
// header get the canonical declaration automatically.
//==============================================================================
// DEPRECATED (comment-only): 3D nearest-speaker snap, scheduled for removal at
// the next major version. No SpatialCore code calls it since Phase 2 (D-01):
// height layouts always carry VBAP triplets, and below-horizon directions use
// the ITU-R BS.2127 (EAR) lower-hemisphere triplets (D-04). It is kept, body
// and signature unchanged, because removing a public inline function is a
// major-version change under the CLAUDE.md versioning rule. No deprecation
// attribute: in a header it would add warnings to consumer builds (RESEARCH F9).
//==============================================================================
inline void nearestSpeaker3DFallback (const SpeakerLayout& layout,
                                      float azimuthRad, float elevationRad,
                                      float* outGains, int numSpeakers)
{
    for (int s = 0; s < numSpeakers; ++s)
        outGains[s] = 0.0f;

    float px = std::cos (elevationRad) * std::sin (azimuthRad);
    float py = std::cos (elevationRad) * std::cos (azimuthRad);
    float pz = std::sin (elevationRad);

    float bestDot = -2.0f;
    int bestSpeaker = 0;
    for (int s = 0; s < numSpeakers; ++s)
    {
        float sx = std::cos (layout.speakers[s].elevationRad) * std::sin (layout.speakers[s].azimuthRad);
        float sy = std::cos (layout.speakers[s].elevationRad) * std::cos (layout.speakers[s].azimuthRad);
        float sz = std::sin (layout.speakers[s].elevationRad);
        float dot = px * sx + py * sy + pz * sz;
        if (dot > bestDot)
        {
            bestDot = dot;
            bestSpeaker = s;
        }
    }
    outGains[bestSpeaker] = 1.0f;
}

//==============================================================================
// Forward declarations for functions defined in SpatialMath.cpp
//==============================================================================
/** Evaluates one real spherical harmonic, ACN channel `acnIndex` (0..48, orders 0-6).

    Convention (D-10; AndrewRahman/SpatialCore#11): real spherical harmonics, ACN channel
    order (acn = l*l + l + m; m > 0 uses cos(m*az), m < 0 uses sin(|m|*az)), SN3D
    normalisation (the sum over m of Y_lm^2 is 1 at every order l), no Condon-Shortley
    phase, angles in radians, azimuth 0 = front, positive azimuth toward the listener's
    left (AmbiX +Y; +x in SpatialCore's internal Cartesian frame, where
    x = cos(el) sin(az) and y = cos(el) cos(az) is front), elevation 0 = horizon,
    positive up. This is the AmbiX convention.

    This is the single SH implementation in SpatialCore (D-08):
    AmbisonicsCodec::evaluateSH forwards to it. Its values are pinned against 49
    independent scipy reference values and the SN3D addition theorem in
    tests/IO/AmbisonicsCodecTests.cpp ([sn3d]). Returns 0 for acnIndex outside 0..48.
*/
float evalSH (int acnIndex, float azimuthRad, float elevationRad);
void computeVBAPGains2D (const SpeakerLayout& layout, float azimuthRad, float* outGains);

/** 3D VBAP over a precomputed triplet list. Audio-thread safe: no allocation,
    lock or log.

    `triplets` must be what RenderEngine stores for the layout:
    buildVBAPTripletsForLayout followed by appendLowerHemisphereTriplets (see
    SpeakerLayout.h). The first builder alone has no below-horizon coverage.
    With a partial list, a direction no triplet encloses still gets a defined,
    audible result (WR-03): the triplet with the largest minimum gain,
    negatives clamped to 0 (D-06b), or, if that clamps to all zeros, unity on
    the nearest speaker. There is no assert on this path. An empty list, or a
    non-finite direction, gives silence.
*/
void computeVBAPGains3D (const SpeakerLayout& layout, const std::vector<VBAPTriplet>& triplets,
                         float azimuthRad, float elevationRad, float* outGains);

//==============================================================================
// SPATIAL FRAMEWORK: Utility DSP (reusable by any SML plugin)
// Consolidated verbatim from Source/PluginProcessor.h:1083-1104 (softClip,
// outputLimiter) and the distance-attenuation formula duplicated at
// Source/PluginProcessor.cpp:3091 and :4500 (verified byte-identical before
// consolidation, per D-09 / RESEARCH.md Pitfall 5 — see 08-02-SUMMARY.md).
//==============================================================================

// Soft Clipper helper (NaN-safe, preserves natural asymptotic curve for self-oscillation)
inline float softClip (float x)
{
    if (! std::isfinite (x))
        return 0.0f;

    const float threshold = 0.8f;
    if (x > threshold)
        return threshold + (x - threshold) / (1.0f + (x - threshold) * (x - threshold));
    if (x < -threshold)
        return -threshold + (x + threshold) / (1.0f + (x + threshold) * (x + threshold));
    return x;
}

// Output Limiter -- tanh-based soft ceiling for speaker protection during self-oscillation
// C-infinity continuous (no derivative discontinuities), asymptotes to +/-threshold
inline float outputLimiter (float x)
{
    if (! std::isfinite (x))
        return 0.0f;
    const float threshold = 1.2589f;  // +2 dB
    return threshold * std::tanh (x / threshold);
}

// Distance attenuation (inverse-distance law, clamped) -- consolidated from the
// two verified byte-identical occurrences in PluginProcessor.cpp (:3091, :4500)
inline float distanceAttenuation (float distance)
{
    return 1.0f / std::max (0.1f, distance * 4.0f + 0.25f);
}

} // namespace spatialcore
