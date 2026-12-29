#include <SpatialCore/Trajectory/DopplerResampler.h>
#include <juce_core/juce_core.h>

#include "../Core/FloatSemanticsGuard.h"

#include <algorithm>
#include <cmath>

namespace spatialcore
{

namespace
{
    constexpr double kTravelSeconds = 0.040;
    constexpr double kKaiserBeta = 8.0;
    constexpr double kHomingRate = 0.001;     // samples per sample
    constexpr double kRestRatio = 0.0006;     // |ratio - 1| below this (1 cent) counts as at rest

    double besselI0 (double x)
    {
        double sum = 1.0, term = 1.0;
        for (int k = 1; term > 1.0e-17 * sum; ++k)
        {
            const double f = x / (2.0 * k);
            term *= f * f;
            sum += term;
        }
        return sum;
    }
}

//==============================================================================
void DopplerResampler::prepare (double sampleRate, int /*maxBlockSize*/)
{
    jassert (sampleRate > 0.0);
    if (! (std::isfinite (sampleRate) && sampleRate > 0.0))
        sampleRate = 48000.0;

    travel_ = (int) std::ceil (kTravelSeconds * sampleRate);
    latency_ = travel_ + kTaps / 2;
    fadeLength_ = std::max (1, juce::roundToInt (kRecentreFadeMs * 0.001 * sampleRate));
    lineLength_ = juce::nextPowerOfTwo (latency_ + travel_ + kTaps);
    stride_ = lineLength_ + kTaps - 1;
    lines_.assign ((size_t) MAX_SOURCES * (size_t) stride_, 0.0f);

    // Row p holds the kernel for a delay of p / kPhases past a whole sample. Rows 0 and kPhases
    // are exact unit impulses, so a whole-sample delay copies.
    constexpr int kHalf = kTaps / 2;
    kernel_.assign ((size_t) (kPhases + 1) * kTaps, 0.0f);
    for (int p = 0; p <= kPhases; ++p)
    {
        double row[kTaps];
        double sum = 0.0;
        for (int k = 0; k < kTaps; ++k)
        {
            const double t = (double) (k - (kHalf - 1)) - (double) p / kPhases;
            if (p == 0 || p == kPhases)
                row[k] = std::abs (t) < 0.5 ? 1.0 : 0.0;
            else
            {
                const double w = t / kHalf;
                const double x = juce::MathConstants<double>::pi * t;
                row[k] = std::sin (x) / x * besselI0 (kKaiserBeta * std::sqrt (std::max (0.0, 1.0 - w * w)));
            }
            sum += row[k];
        }
        for (int k = 0; k < kTaps; ++k)
            kernel_[(size_t) (p * kTaps + k)] = (float) (row[k] / sum);
    }

    reset();
}

void DopplerResampler::reset() noexcept
{
    for (int t = 0; t < MAX_SOURCES; ++t)
        reset (t);
}

void DopplerResampler::reset (int objectIndex) noexcept
{
    if (objectIndex < 0 || objectIndex >= MAX_SOURCES)
        return;

    if (! lines_.empty())
        std::fill_n (lines_.data() + (size_t) objectIndex * (size_t) stride_, stride_, 0.0f);

    objects_[objectIndex] = {};
    objects_[objectIndex].delay = (double) latency_;
}

double DopplerResampler::getDelaySamples (int objectIndex) const noexcept
{
    return objectIndex >= 0 && objectIndex < MAX_SOURCES ? objects_[objectIndex].delay : 0.0;
}

//==============================================================================
float DopplerResampler::read (const float* line, int writeIndex, double delay) const noexcept
{
    // Samples are stored newest first, so a delay of d samples is d places after writeIndex.
    const int whole = (int) delay;
    const double phase = (delay - (double) whole) * kPhases;

    if (phase == 0.0)
        return line[(writeIndex + whole) & (lineLength_ - 1)];

    const int row = (int) phase;
    const float blend = (float) (phase - (double) row);
    const float* a = kernel_.data() + row * kTaps;
    const float* b = a + kTaps;
    const float* x = line + ((writeIndex + whole - (kTaps / 2 - 1)) & (lineLength_ - 1));

    float sum = 0.0f;
    for (int k = 0; k < kTaps; ++k)
        sum += x[k] * (a[k] + blend * (b[k] - a[k]));
    return sum;
}

void DopplerResampler::process (int objectIndex, const float* input, float* output,
                                int numSamples, float semitones) noexcept
{
    if (numSamples <= 0)
        return;

    if (lines_.empty() || objectIndex < 0 || objectIndex >= MAX_SOURCES)
    {
        if (output != input)
            std::copy_n (input, numSamples, output);
        return;
    }

    ObjectLine& o = objects_[objectIndex];
    float* line = lines_.data() + (size_t) objectIndex * (size_t) stride_;

    const double centre = (double) latency_;
    const double minDelay = centre - (double) travel_;
    const double maxDelay = centre + (double) travel_;

    const double shift = std::isfinite (semitones) ? (double) juce::jlimit (-kMaxSemitones, kMaxSemitones, semitones) : 0.0;
    const double targetRatio = std::exp2 (shift / 12.0);
    if (! o.started)
    {
        o.ratio = targetRatio;
        o.started = true;
    }
    // Multiplying by a constant is a straight line in semitones.
    const double ratioStep = o.ratio == targetRatio ? 1.0 : std::pow (targetRatio / o.ratio, 1.0 / numSamples);

    for (int n = 0; n < numSamples; ++n)
    {
        o.writeIndex = (o.writeIndex - 1) & (lineLength_ - 1);
        const float in = std::isfinite (input[n]) ? input[n] : 0.0f;
        line[o.writeIndex] = in;
        if (o.writeIndex < kTaps - 1)
            line[lineLength_ + o.writeIndex] = in;

        o.ratio = n == numSamples - 1 ? targetRatio : o.ratio * ratioStep;
        const double rate = 1.0 - o.ratio;
        o.delay += rate;

        const double offset = centre - o.delay;
        if (std::abs (rate) < kRestRatio)
            o.delay = std::abs (offset) <= kHomingRate ? centre : o.delay + std::copysign (kHomingRate, offset);
        else
            o.delay += kHomingRate * o.ratio * offset / (double) travel_;   // the same few cents at any ratio

        // Start the fade while the old position still has a fade's worth of room at this rate.
        const double reach = o.delay + rate * fadeLength_;
        if (o.fadeRemaining == 0 && (reach < minDelay || reach > maxDelay))
        {
            o.fadingDelay = o.delay;
            o.delay = centre;
            o.fadeRemaining = fadeLength_;
        }
        o.delay = juce::jlimit (minDelay, maxDelay, o.delay);

        float out = read (line, o.writeIndex, o.delay);
        if (o.fadeRemaining > 0)
        {
            o.fadingDelay = juce::jlimit (minDelay, maxDelay, o.fadingDelay);
            const float t = (float) o.fadeRemaining / (float) fadeLength_;
            const float oldGain = t * t * (3.0f - 2.0f * t);
            out += oldGain * (read (line, o.writeIndex, o.fadingDelay) - out);
            o.fadingDelay += rate;
            --o.fadeRemaining;
        }
        output[n] = out;
    }
}

} // namespace spatialcore
