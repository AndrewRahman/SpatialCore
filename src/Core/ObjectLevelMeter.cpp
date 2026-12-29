#include <SpatialCore/Core/ObjectLevelMeter.h>
#include "FloatSemanticsGuard.h"

namespace spatialcore
{

void ObjectLevelMeter::prepare (double sampleRate) noexcept
{
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
    reset();
}

void ObjectLevelMeter::reset() noexcept
{
    for (auto& m : meanSquare_)
        m.store (0.0f, std::memory_order_relaxed);
}

void ObjectLevelMeter::process (int objectIndex, const float* mono, int numSamples) noexcept
{
    if (objectIndex < 0 || objectIndex >= MAX_SOURCES || numSamples <= 0)
        return;

    float sum = 0.0f;
    if (mono != nullptr)
        for (int s = 0; s < numSamples; ++s)
            sum += mono[s] * mono[s];
    if (! std::isfinite (sum))
        sum = 0.0f;

    const float blockMeanSquare = sum / (float) numSamples;
    const float keep = (float) std::exp (-(double) numSamples / (sampleRate_ * kTimeConstantSeconds));

    // One writer, so a plain load and store is enough.
    auto& state = meanSquare_[(size_t) objectIndex];
    const float next = blockMeanSquare + keep * (state.load (std::memory_order_relaxed) - blockMeanSquare);

    // -120 dB and below is silence; stopping there also keeps the decay out of denormals.
    state.store (next > 1.0e-12f ? next : 0.0f, std::memory_order_relaxed);
}

void ObjectLevelMeter::setLevel (int objectIndex, float rms) noexcept
{
    if (objectIndex < 0 || objectIndex >= MAX_SOURCES)
        return;

    const float meanSquare = rms > 0.0f ? rms * rms : 0.0f;
    meanSquare_[(size_t) objectIndex].store (std::isfinite (meanSquare) ? meanSquare : 0.0f,
                                             std::memory_order_relaxed);
}

} // namespace spatialcore
