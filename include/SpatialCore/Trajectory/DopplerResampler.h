#pragma once

#include <SpatialCore/Core/Types.h>

#include <vector>

namespace spatialcore
{

//==============================================================================
// DopplerResampler: applies DopplerVelocity's semitones to audio (SpatialCore#17).
//
// One delay line per object slot, whose delay changes by (1 - ratio) samples per sample,
// ratio = 2^(semitones / 12). That is OpenSpatialDelay's doppler: a moving delay, no pitch
// shifter. A consumer runs it on each object's mono buffer before RenderEngine::renderBlock.
//
// Latency: fixed, getLatencySamples() = ceil (40 ms) + 12 samples (1932 at 48 kHz). At 0 semitones
// a resting object is a bit-exact copy that many samples late. Run every object that shares a
// mix through the stage (with 0 semitones where there is no doppler) so they stay aligned.
//
// Bounded delay: 40 ms each way is the sound travel time over DopplerVelocity's whole range
// (12.5 m), so ordinary motion fits. The delay also glides back to the nominal latency, at most
// 1.8 cents off pitch, so a slow orbit does not creep to one end and an object at rest returns to
// the exact copy (after up to 40 s). A shift the line cannot follow any further (one held for
// long, or an orbit of about one turn a second or faster, now and then) crossfades back to the
// centre over 10 ms and carries on at the same pitch.
//
// Threads: prepare() allocates, call it with audio stopped. Everything else is realtime-safe and
// belongs to the audio thread. Blocks may have any length, whatever was given to prepare().
//==============================================================================
class DopplerResampler
{
public:
    /** The range of DopplerVelocity; larger shifts are clamped to it. */
    static constexpr float kMaxSemitones = 12.0f;
    static constexpr double kRecentreFadeMs = 10.0;

    /** Allocates every line and clears all state. maxBlockSize is accepted for symmetry with
        RenderEngine::prepare; nothing here depends on it. */
    void prepare (double sampleRate, int maxBlockSize);

    /** Clears every object: silence in the lines, delay back at the nominal latency. */
    void reset() noexcept;

    /** Clears one object, e.g. when it is switched on again after being skipped. */
    void reset (int objectIndex) noexcept;

    /** Processes one object's block; input and output may be the same buffer.
        semitones (DopplerVelocity::getSmoothedSemitones) is reached at the end of the block, in a
        straight line from the previous block's value; the first block after a reset starts at it.
        A non-finite value means no shift. Before prepare(), or with an index out of range, the
        input is copied through. */
    void process (int objectIndex, const float* input, float* output, int numSamples, float semitones) noexcept;

    /** The nominal delay in samples, for the host's latency report. 0 before prepare(). */
    int getLatencySamples() const noexcept { return latency_; }

    /** The object's current delay in samples (audio thread). */
    double getDelaySamples (int objectIndex) const noexcept;

private:
    static constexpr int kTaps = 24;       // Kaiser-windowed sinc
    static constexpr int kPhases = 512;    // kernel rows per sample, linearly interpolated

    struct ObjectLine
    {
        int    writeIndex = 0;
        double delay = 0.0;
        double ratio = 1.0;
        double fadingDelay = 0.0;          // the outgoing read position during a re-centring fade
        int    fadeRemaining = 0;
        bool   started = false;
    };

    float read (const float* line, int writeIndex, double delay) const noexcept;

    std::vector<float> lines_;             // MAX_SOURCES lines of stride_ samples, newest first
    std::vector<float> kernel_;            // (kPhases + 1) rows of kTaps
    ObjectLine objects_[MAX_SOURCES] = {};
    int lineLength_ = 0;                   // power of two
    int stride_ = 0;                       // lineLength_ + the wrap copy a kernel read may run into
    int latency_ = 0;
    int travel_ = 0;                       // how far the delay may move either way
    int fadeLength_ = 1;
};

} // namespace spatialcore
