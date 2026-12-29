#pragma once

#include <SpatialCore/Core/Types.h>
#include <array>
#include <atomic>
#include <cmath>

namespace spatialcore
{

//==============================================================================
// ObjectLevelMeter -- carries one level per object from the audio thread to the UI (UI-04,
// SpatialCore#7). The processor owns it; the map reads it (SpatialMapComponent::setLevelMeter).
//
// Threads: process() and setLevel() belong to ONE thread, the audio thread. They take no lock,
// allocate nothing and log nothing. getLevel() is safe from any thread. Each object is one
// lock-free atomic; two objects read together may come from neighbouring blocks, which a meter
// does not show.
//==============================================================================
class ObjectLevelMeter
{
public:
    /** Averaging time of process(), the "fast" setting of a sound level meter. */
    static constexpr double kTimeConstantSeconds = 0.125;

    /** Sets the sample rate and clears every level. Call from prepareToPlay, not while process()
        runs. */
    void prepare (double sampleRate) noexcept;

    /** Clears every level. Call it when audio stops (releaseResources): with no blocks coming,
        nothing else brings the levels down. */
    void reset() noexcept;

    /** Audio thread, once per object per block: folds the block into the object's running RMS.
        Pass nullptr for an object that is silent or off, so its level falls. The result does not
        depend on the block size for a steady signal. A block holding a NaN or infinity counts as
        silence. */
    void process (int objectIndex, const float* mono, int numSamples) noexcept;

    /** Audio thread: stores a linear RMS you measured yourself, unsmoothed. A negative or
        non-finite value stores 0. */
    void setLevel (int objectIndex, float rms) noexcept;

    /** The object's linear RMS level: 0 is silence, a full-scale sine is 0.707. Any thread. */
    float getLevel (int objectIndex) const noexcept
    {
        if (objectIndex < 0 || objectIndex >= MAX_SOURCES)
            return 0.0f;
        return std::sqrt (meanSquare_[(size_t) objectIndex].load (std::memory_order_relaxed));
    }

    /** Bottom of the display range. A level at or under it is drawn as silence. */
    static constexpr float kDisplayFloorDb = -60.0f;

    /** Maps a linear RMS to 0..1, linear in decibels from kDisplayFloorDb to 0 dBFS. */
    static float toDisplayRange (float rms) noexcept
    {
        if (! (rms > 0.0f))
            return 0.0f;
        const float position = 1.0f - 20.0f * std::log10 (rms) / kDisplayFloorDb;
        return position <= 0.0f ? 0.0f : (position >= 1.0f ? 1.0f : position);
    }

private:
    static_assert (std::atomic<float>::is_always_lock_free, "the audio thread must never take a lock here");

    std::array<std::atomic<float>, MAX_SOURCES> meanSquare_ {};
    double sampleRate_ = 48000.0;
};

} // namespace spatialcore
