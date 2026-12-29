#pragma once

namespace spatialcore
{

//==============================================================================
// Distance attenuation curves (DIST-01, SpatialCore#4).
//
// How loud an object is at a given distance. A consumer picks one per object in
// RenderSources::distanceCurve and sets RenderBlockContext::engineComputesDistance
// together with engineComputesGains; the engine then turns the object's distance into
// its gain on every render path. Without engineComputesGains the curve has no effect on
// the stereo variants, nor on Simple binaural unless engineSelectsHRTF is set.
//
// All four curves are written in the scaled distance the library has always used:
//
//     r = max (0.1, 4 * distance + 0.25)
//
// `distance` is the normalised ObjectState::distance (0 = at the listener, 1 = the edge
// of the map), so r runs from 0.25 to 4.25. Every curve is exactly 1 (0 dB) at r = 1,
// distance 0.1875 (kDistanceCurveReference), and never rises with distance.
//
//   curve          gain                      distance 0   0.1875   0.5        1
//   Inverse        1 / r                     +12.0 dB     0 dB     -7.0 dB    -12.6 dB
//   InverseSquare  min (4, 1 / r^2)          +12.0 dB     0 dB     -14.1 dB   -25.1 dB
//   Linear         max (0, (4.25 - r)/3.25)  +1.8 dB      0 dB     -4.2 dB    silent
//   Exponential    2^(1 - r)                 +4.5 dB      0 dB     -7.5 dB    -19.6 dB
//
// The values are PERSISTED in consumers' saved sessions: never renumber or reorder them,
// add new curves at the end.
//==============================================================================
enum class DistanceCurve : int
{
    Inverse       = 0,   // the default: distanceAttenuation() in SpatialMath.h, bit for bit
    InverseSquare = 1,   // twice the dB fall-off of Inverse, capped at Inverse's gain at distance 0
    Linear        = 2,   // straight line in amplitude, reaching silence at distance 1
    Exponential   = 3    // straight line in dB: halves for every 0.25 of distance
};

inline constexpr int kNumDistanceCurves = 4;

// The distance at which every curve is exactly 1.
inline constexpr float kDistanceCurveReference = 0.1875f;

/** The linear gain of `curve` at a normalised `distance`. Pure and realtime-safe (no
    allocation, lock or log), and never returns a non-finite or negative gain:
      - a negative distance is legal; r stops at 0.1, so the gain stays finite (at most 10,
        which only Inverse reaches);
      - a distance beyond 1 keeps falling (Linear stays at 0);
      - NaN and either infinity give 0, silence. (distanceAttenuation() itself returns 10 for
        NaN and -infinity; for every finite distance Inverse is bit-identical to it.)
    A value outside the enum, for example cast from a damaged session, is treated as Inverse.
    Defined in a .cpp so a consumer's -ffast-math cannot fold the non-finite test away. */
float distanceCurveGain (DistanceCurve curve, float distance) noexcept;

} // namespace spatialcore
