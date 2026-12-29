#pragma once

namespace spatialcore
{

//==============================================================================
// AirAbsorption -- one object's distance-driven high-frequency rolloff (DIST-02, SpatialCore#5).
// RenderEngine runs one per object slot when RenderBlockContext::engineAppliesAirAbsorption is set.
//
// Distance is ObjectState::distance: the library's normalised 0..1 value, not metres.
//
// Curve. Air absorbs sound in proportion to the path length and roughly to the square of the
// frequency (ISO 9613-1), so the -3 dB point of a path falls as it gets longer. The curve is the
// one OpenSpatialDelay ships (Source/FilterBank.cpp), kept so its users hear the same thing:
//     fc(d) = clamp (20000 * exp (-3.1 * d^2), 500, 20000) Hz
//     d = 0.25: 16.5 kHz   0.5: 9.2 kHz   0.75: 3.5 kHz   1: 901 Hz   from about 1.09: 500 Hz
// It is a perceptual mapping, not a simulation, and it converts nothing to metres. On the library's
// metre scale (distanceToMetres() in Core/SpatialMath.h: 10 m at distance 1) real air is far
// gentler: ISO 9613-1 at 20 C and 50 % humidity gives about 1 dB of loss at 8 kHz over 10 m. The
// -3 dB points above would need paths of about 8 m, 22 m, 130 m and 700 m.
//
// Filter. A second-order Butterworth low-pass at fc, OpenSpatialDelay's filter, with one addition:
// OpenSpatialDelay still low-passes at 20 kHz when d = 0, whereas here the filter opens into a
// shelf as fc rises from 16 to 20 kHz, so that d = 0 is exactly transparent:
//     H(s) = (r^2 s^2 + sqrt(2) r s + 1) / (s^2 + sqrt(2) s + 1),   s normalised to fc
//     |H|^2 = (1 + (r f/fc)^4) / (1 + (f/fc)^4),   r = clamp ((fc - 16000) / 4000, 0, 1)
// r = 0 (d of about 0.27 and up) is OpenSpatialDelay's low-pass; r = 1 (d = 0) is H = 1. The loss
// at every frequency grows with distance and the gain at DC is always 1. The bilinear transform is
// prewarped at fc, so the -3 dB point is the same at every sample rate. A cutoff above
// 0.49 x the sample rate is held there (only below 40.8 kHz).
//
// Motion. The cutoff follows its target through a one-pole of kSmoothingMs counted in samples, and
// the coefficients ramp per sample, so a moving object neither zippers nor depends on the host's
// block size. OpenSpatialDelay 1.0 instead steps 0.2 of the way once per block, and only on blocks in
// which the position or the toggle changed; kSmoothingMs equals that step at 256 samples / 48 kHz
// only, so at other block sizes and rates the two glide at different speeds.
//
// setDistance() ignores a non-finite distance (the last one stays) and reads a negative one as 0.
// A non-finite input sample leaves unchanged but enters the filter as 0, so it cannot stay in the
// state. After prepare() nothing here allocates, takes a lock or logs.
//==============================================================================
class AirAbsorption
{
public:
    static constexpr double kOpenCutoffHz = 20000.0;      // d = 0: exactly transparent
    static constexpr double kFullLowPassHz = 16000.0;     // from here down a plain low-pass
    static constexpr double kMinCutoffHz = 500.0;
    static constexpr double kDistanceCoefficient = 3.1;
    static constexpr double kSmoothingMs = 23.900891;

    /** The -3 dB frequency of the low-pass for a distance, before any sample-rate limit. */
    static double cutoffForDistance (float distance) noexcept;

    /** Sets the sample rate and calls reset(). */
    void prepare (double sampleRate) noexcept;

    /** Clears the filter state and opens the filter at once (exactly transparent). */
    void reset() noexcept;

    /** Sets the distance to glide to. */
    void setDistance (float distance) noexcept;

    /** Jumps to the current target without a glide. */
    void snapToTarget() noexcept;

    /** True when the filter is open and not moving: process() then copies input to output. */
    bool isTransparent() const noexcept;

    /** Filters numSamples samples. in and out may be the same buffer. */
    void process (const float* in, float* out, int numSamples) noexcept;

private:
    struct Coefficients { float g = 0.0f, r = 1.0f; };
    Coefficients coefficientsFor (double cutoffHz) const noexcept;
    void startNextRamp() noexcept;

    double sampleRate_ = 48000.0;
    double rampAlpha_ = 0.0;            // one-pole step for one control interval
    double targetHz_ = kOpenCutoffHz;
    double cutoffHz_ = kOpenCutoffHz;   // smoothed; the coefficients reach it at the end of the ramp

    Coefficients now_, step_, end_;
    int rampLeft_ = 0;                  // samples left in the current control interval

    float s1_ = 0.0f, s2_ = 0.0f;       // integrator states
};

} // namespace spatialcore
