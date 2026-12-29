#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <SpatialCore/Core/AirAbsorption.h>
#include <juce_dsp/juce_dsp.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <vector>

using namespace spatialcore;
using Catch::Matchers::WithinAbs;

// DIST-02, SpatialCore#5: the per-object air-absorption filter on its own. The engine stage that
// runs it is tested in Engine/AirAbsorptionEngineTests.cpp.

namespace
{
constexpr double kPi = 3.14159265358979323846;

AirAbsorption settledAt (float distance, double sampleRate)
{
    AirAbsorption filter;
    filter.prepare (sampleRate);
    filter.setDistance (distance);
    filter.snapToTarget();
    return filter;
}

std::vector<float> impulseResponse (AirAbsorption filter, int length = 8192)
{
    std::vector<float> h (static_cast<size_t> (length), 0.0f);
    h[0] = 1.0f;
    filter.process (h.data(), h.data(), length);
    return h;
}

double gainAt (const std::vector<float>& h, double frequency, double sampleRate)
{
    std::complex<double> sum;
    for (size_t n = 0; n < h.size(); ++n)
        sum += static_cast<double> (h[n]) * std::polar (1.0, -2.0 * kPi * frequency * static_cast<double> (n) / sampleRate);
    return std::abs (sum);
}

double toDb (double gain) { return 20.0 * std::log10 (std::max (gain, 1.0e-12)); }

// The documented curve and magnitude, written out here independently of the implementation.
double documentedCutoff (double d) { return std::clamp (20000.0 * std::exp (-3.1 * d * d), 500.0, 20000.0); }

double documentedGain (double d, double frequency, double sampleRate)
{
    const double fc = documentedCutoff (d);
    const double r = std::clamp ((fc - 16000.0) / 4000.0, 0.0, 1.0);
    const double ratio = std::tan (kPi * frequency / sampleRate) / std::tan (kPi * std::min (fc, 0.49 * sampleRate) / sampleRate);
    return std::sqrt ((1.0 + std::pow (r * ratio, 4.0)) / (1.0 + std::pow (ratio, 4.0)));
}

std::vector<float> noise (int length, unsigned seed = 1u)
{
    std::vector<float> x (static_cast<size_t> (length));
    for (auto& v : x)
    {
        seed = seed * 1664525u + 1013904223u;
        v = 0.5f * static_cast<float> (static_cast<double> (seed) / 2147483648.0 - 1.0);
    }
    return x;
}

bool allFinite (const std::vector<float>& x)
{
    return std::all_of (x.begin(), x.end(), [] (float v) { return std::isfinite (v); });
}
}

TEST_CASE ("AirAbsorption: the cutoff follows the documented curve and its clamps", "[air]")
{
    for (float d : { 0.0f, 0.1f, 0.25f, 0.5f, 0.75f, 1.0f, 1.05f })
        CHECK_THAT (AirAbsorption::cutoffForDistance (d), WithinAbs (documentedCutoff (d), 0.01));

    CHECK (AirAbsorption::cutoffForDistance (0.0f) == 20000.0);
    CHECK (AirAbsorption::cutoffForDistance (-0.5f) == 20000.0);
    CHECK (AirAbsorption::cutoffForDistance (1.2f) == 500.0);
    CHECK (AirAbsorption::cutoffForDistance (1.0e30f) == 500.0);
}

TEST_CASE ("AirAbsorption: the magnitude response matches the analytic curve", "[air]")
{
    for (double sampleRate : { 22050.0, 44100.0, 48000.0, 96000.0, 192000.0 })
        for (float d : { 0.05f, 0.1f, 0.2f, 0.25f, 0.3f, 0.5f, 0.75f, 1.0f, 2.0f })
        {
            const auto h = impulseResponse (settledAt (d, sampleRate));
            for (double f : { 0.0, 50.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 10000.0, 16000.0, 20000.0 })
            {
                if (f >= 0.48 * sampleRate)
                    continue;
                CAPTURE (sampleRate, d, f);
                CHECK_THAT (gainAt (h, f, sampleRate), WithinAbs (documentedGain (d, f, sampleRate), 2.0e-4));
            }
        }
}

TEST_CASE ("AirAbsorption: from distance 0.27 up it is OpenSpatialDelay's Butterworth low-pass", "[air]")
{
    for (float d : { 0.3f, 0.5f, 0.75f, 1.0f })
    {
        juce::dsp::IIR::Filter<double> reference;
        reference.coefficients = juce::dsp::IIR::Coefficients<double>::makeLowPass (48000.0, documentedCutoff (d));
        auto filter = settledAt (d, 48000.0);

        const auto x = noise (4096);
        std::vector<float> y (x.size());
        filter.process (x.data(), y.data(), static_cast<int> (x.size()));

        double worst = 0.0;
        for (size_t n = 0; n < x.size(); ++n)
            worst = std::max (worst, std::abs (static_cast<double> (y[n]) - reference.processSample (x[n])));
        CAPTURE (d, worst);
        CHECK (worst < 5.0e-6);
    }
}

TEST_CASE ("AirAbsorption: loss grows with distance at every frequency and DC gain is 1", "[air]")
{
    for (double sampleRate : { 44100.0, 48000.0, 96000.0 })
    {
        std::vector<double> previous;
        for (int step = 0; step <= 22; ++step)
        {
            const float d = 0.05f * static_cast<float> (step);
            const auto h = impulseResponse (settledAt (d, sampleRate));
            CAPTURE (sampleRate, d);
            CHECK_THAT (gainAt (h, 0.0, sampleRate), WithinAbs (1.0, 1.0e-4));

            std::vector<double> gains;
            for (double f = 1000.0; f <= 20000.0; f += 1000.0)
                gains.push_back (gainAt (h, f, sampleRate));

            for (size_t i = 0; i < previous.size(); ++i)
                CHECK (gains[i] <= previous[i] + 1.0e-5);
            if (! previous.empty() && step <= 21)
                CHECK (gains[9] < previous[9]);   // strictly less at 10 kHz until the 500 Hz floor
            previous = gains;
        }
    }
}

TEST_CASE ("AirAbsorption: the -3 dB point does not depend on the sample rate", "[air]")
{
    for (double sampleRate : { 44100.0, 48000.0, 88200.0, 96000.0, 192000.0 })
        for (float d : { 0.5f, 0.75f, 1.0f })
        {
            const auto h = impulseResponse (settledAt (d, sampleRate), 16384);
            CAPTURE (sampleRate, d);
            CHECK_THAT (toDb (gainAt (h, documentedCutoff (d), sampleRate)), WithinAbs (-3.0103, 0.01));
        }
}

TEST_CASE ("AirAbsorption: distance 0 is bit-identical, also after coming back from far", "[air]")
{
    const auto x = noise (48000);
    std::vector<float> y (x.size());

    auto filter = settledAt (0.0f, 48000.0);
    CHECK (filter.isTransparent());
    filter.process (x.data(), y.data(), 48000);
    CHECK (y == x);

    filter.setDistance (1.0f);
    CHECK_FALSE (filter.isTransparent());
    filter.process (x.data(), y.data(), 48000);
    CHECK (y != x);

    filter.setDistance (0.0f);
    filter.process (x.data(), y.data(), 48000);
    CHECK (filter.isTransparent());
    filter.process (x.data(), y.data(), 48000);
    CHECK (y == x);
}

TEST_CASE ("AirAbsorption: a distance jump glides without a click", "[air]")
{
    // A 200 Hz tone lies below every cutoff, so any fast change in the output is an artefact of the
    // coefficient motion. The second difference of the clean tone is A w^2.
    constexpr double sampleRate = 48000.0;
    const double w = 2.0 * kPi * 200.0 / sampleRate;
    std::vector<float> x (48000);
    for (size_t n = 0; n < x.size(); ++n)
        x[n] = static_cast<float> (std::cos (w * static_cast<double> (n)));   // every jump lands on a peak

    AirAbsorption filter;
    filter.prepare (sampleRate);
    std::vector<float> y (x.size());
    float d = 0.0f;
    for (int start = 0; start < 48000; start += 480)
    {
        if (start % 9600 == 0)
        {
            d = d > 0.5f ? 0.0f : 1.0f;
            filter.setDistance (d);
        }
        filter.process (x.data() + start, y.data() + start, 480);
    }

    double worst = 0.0;
    for (size_t n = 2; n < y.size(); ++n)
        worst = std::max (worst, std::abs (static_cast<double> (y[n]) - 2.0 * y[n - 1] + y[n - 2]));
    CAPTURE (worst, w * w);
    CHECK (worst < 1.5 * w * w);
}

TEST_CASE ("AirAbsorption: the glide takes the documented time and ignores the block size", "[air]")
{
    const auto x = noise (24000);
    std::vector<float> whole (x.size());

    AirAbsorption filter;
    filter.prepare (48000.0);
    filter.setDistance (1.0f);
    filter.process (x.data(), whole.data(), 24000);

    for (int block : { 1, 7, 32, 100, 512 })
    {
        AirAbsorption split;
        split.prepare (48000.0);
        std::vector<float> y (x.size());
        for (int start = 0; start < 24000; start += block)
        {
            split.setDistance (1.0f);   // repeated every block, as the engine does
            split.process (x.data() + start, y.data() + start, std::min (block, 24000 - start));
        }
        CAPTURE (block);
        CHECK (y == whole);
    }

    // Half a second (about 21 time constants) after the jump it is the settled filter exactly.
    auto settled = settledAt (1.0f, 48000.0);
    filter.process (x.data(), whole.data(), 24000);
    std::vector<float> y (x.size());
    settled.process (x.data(), y.data(), 24000);
    CHECK_THAT (whole.back(), WithinAbs (y.back(), 1.0e-5));
}

TEST_CASE ("AirAbsorption: non-finite distances and samples never reach the state", "[air]")
{
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();

    for (float bad : { nan, inf, -inf })
    {
        auto filter = settledAt (0.5f, 48000.0);
        auto reference = settledAt (0.5f, 48000.0);
        const auto x = noise (512);
        std::vector<float> y (512), expected (512);

        filter.setDistance (bad);
        filter.process (x.data(), y.data(), 512);
        reference.process (x.data(), expected.data(), 512);
        CHECK (y == expected);   // the last finite distance stays

        auto dirty = x;
        dirty[100] = bad;
        filter.process (dirty.data(), y.data(), 512);
        CHECK_FALSE (std::isfinite (y[100]));
        y[100] = 0.0f;
        CHECK (allFinite (y));
    }

    auto negative = settledAt (-3.0f, 48000.0);
    CHECK (negative.isTransparent());
}

TEST_CASE ("AirAbsorption: reset clears the tail and silence decays to exact zero", "[air]")
{
    const auto x = noise (512);
    std::vector<float> y (512), silence (48000, 0.0f), tail (48000);

    auto filter = settledAt (1.0f, 48000.0);
    filter.process (x.data(), y.data(), 512);
    auto decaying = filter;

    filter.reset();
    CHECK (filter.isTransparent());
    filter.setDistance (1.0f);
    filter.snapToTarget();
    filter.process (silence.data(), tail.data(), 48000);
    CHECK (tail == silence);

    decaying.process (silence.data(), tail.data(), 48000);
    CHECK (tail[0] != 0.0f);
    CHECK (tail.back() == 0.0f);
    CHECK (std::none_of (tail.begin(), tail.end(), [] (float v) { return std::fpclassify (v) == FP_SUBNORMAL; }));
}
