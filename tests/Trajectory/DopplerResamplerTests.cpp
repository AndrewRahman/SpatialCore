#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <SpatialCore/Trajectory/DopplerResampler.h>
#include <SpatialCore/Trajectory/DopplerVelocity.h>
#include "../Support/RealtimeGuard.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <vector>

using namespace spatialcore;
using namespace spatialcore::test;

// ============================================================================
// DopplerResampler (SpatialCore#17): the stage that applies DopplerVelocity's semitones to audio.
// ============================================================================

namespace
{
    constexpr double kTwoPi = 6.283185307179586;
    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
    constexpr float kInf = std::numeric_limits<float>::infinity();

    std::vector<float> sine (double freq, double sampleRate, int length, double amplitude = 1.0)
    {
        std::vector<float> v ((size_t) length);
        for (int n = 0; n < length; ++n)
            v[(size_t) n] = (float) (amplitude * std::sin (kTwoPi * freq * (double) n / sampleRate));
        return v;
    }

    // Deterministic broadband noise in [-1, 1).
    std::vector<float> noise (int length, unsigned seed = 1)
    {
        std::vector<float> v ((size_t) length);
        for (auto& s : v)
        {
            seed = seed * 1664525u + 1013904223u;
            s = (float) (seed >> 8) / 8388608.0f - 1.0f;
        }
        return v;
    }

    // semitonesAt (n) is the value reached at sample n, handed over at each block's end.
    std::vector<float> render (DopplerResampler& stage, int object, const std::vector<float>& in, int block,
                               const std::function<float (int)>& semitonesAt)
    {
        std::vector<float> out (in.size());
        for (int done = 0; done < (int) in.size();)
        {
            const int n = std::min (block, (int) in.size() - done);
            stage.process (object, in.data() + done, out.data() + done, n, semitonesAt (done + n));
            done += n;
        }
        return out;
    }

    // Median frequency between interpolated rising zero crossings in [from, to). The median ignores
    // the few periods a re-centring crossfade touches.
    double medianFrequency (const std::vector<float>& x, int from, int to, double sampleRate)
    {
        std::vector<double> periods;
        double last = -1.0;
        for (int n = from + 1; n < to; ++n)
        {
            const double a = x[(size_t) n - 1], b = x[(size_t) n];
            if (a < 0.0 && b >= 0.0)
            {
                const double at = (double) (n - 1) + a / (a - b);
                if (last >= 0.0)
                    periods.push_back (at - last);
                last = at;
            }
        }
        REQUIRE (periods.size() > 5);
        std::nth_element (periods.begin(), periods.begin() + (long) periods.size() / 2, periods.end());
        return sampleRate / periods[periods.size() / 2];
    }

    double cents (double a, double b) { return 1200.0 * std::log2 (a / b); }

    float maxStep (const std::vector<float>& x, int from)
    {
        float m = 0.0f;
        for (size_t n = (size_t) from + 1; n < x.size(); ++n)
            m = std::max (m, std::abs (x[n] - x[n - 1]));
        return m;
    }

    bool allFinite (const std::vector<float>& x)
    {
        return std::all_of (x.begin(), x.end(), [] (float v) { return std::isfinite (v); });
    }

    // The largest step a crossfade between two copies of a full-scale sine can make: the sine's own
    // slope plus the steepest fade slope (1.5 / fade length) times the largest difference (2).
    float stepBound (double outputFreq, double sampleRate)
    {
        const double fade = DopplerResampler::kRecentreFadeMs * 0.001 * sampleRate;
        return (float) (1.02 * (kTwoPi * outputFreq / sampleRate + 1.5 / fade * 2.0));
    }
}

TEST_CASE ("DopplerResampler: zero semitones is a bit-exact fixed delay", "[doppler][resampler]")
{
    for (const double sampleRate : { 44100.0, 48000.0, 96000.0, 192000.0 })
    {
        DopplerResampler stage;
        stage.prepare (sampleRate, 512);
        const int latency = stage.getLatencySamples();
        CAPTURE (sampleRate, latency);
        CHECK (latency == (int) std::ceil (0.040 * sampleRate) + 12);

        const auto in = noise (latency + 20000);
        const auto out = render (stage, 0, in, 512, [] (int) { return 0.0f; });

        int mismatches = 0;
        for (int n = 0; n < (int) out.size(); ++n)
            mismatches += out[(size_t) n] != (n < latency ? 0.0f : in[(size_t) (n - latency)]);
        CHECK (mismatches == 0);
    }
}

TEST_CASE ("DopplerResampler: a held shift moves a sine to f times the ratio", "[doppler][resampler]")
{
    for (const double sampleRate : { 44100.0, 48000.0, 96000.0 })
        for (const float semitones : { -12.0f, -3.0f, -0.5f, 0.5f, 1.0f, 3.0f, 12.0f })
        {
            DopplerResampler stage;
            stage.prepare (sampleRate, 512);
            const auto in = sine (1000.0, sampleRate, (int) (10.0 * sampleRate));
            const auto out = render (stage, 0, in, 512, [=] (int) { return semitones; });

            const double expected = 1000.0 * std::pow (2.0, semitones / 12.0);
            const double measured = medianFrequency (out, (int) sampleRate, (int) out.size(), sampleRate);
            CAPTURE (sampleRate, semitones, expected, measured);
            CHECK (std::abs (cents (measured, expected)) < 2.0);
        }
}

TEST_CASE ("DopplerResampler: interpolation error is below -80 dB up to 18 kHz", "[doppler][resampler]")
{
    // With one-sample blocks the delay behind every output sample is known, so the output can be
    // compared with the exact sine at that delay.
    constexpr double sampleRate = 48000.0;
    for (const double freq : { 100.0, 1000.0, 5000.0, 10000.0, 15000.0, 18000.0 })
    {
        DopplerResampler stage;
        stage.prepare (sampleRate, 512);
        const auto in = sine (freq, sampleRate, 20000);
        double peakError = 0.0;
        for (int n = 0; n < (int) in.size(); ++n)
        {
            float out = 0.0f;
            stage.process (0, &in[(size_t) n], &out, 1, 0.5f);
            if (n > 6000)
                peakError = std::max (peakError, std::abs ((double) out
                                - std::sin (kTwoPi * freq * ((double) n - stage.getDelaySamples (0)) / sampleRate)));
        }
        const double errorDb = 20.0 * std::log10 (peakError);
        CAPTURE (freq, errorDb);
        CHECK (errorDb < -80.0);
    }
}

TEST_CASE ("DopplerResampler: minutes at a held extreme stay in range, at pitch and click-free", "[doppler][resampler]")
{
    constexpr double sampleRate = 48000.0;
    for (const float semitones : { -12.0f, -1.0f, 1.0f, 12.0f })
    {
        DopplerResampler stage;
        stage.prepare (sampleRate, 512);
        const auto in = sine (440.0, sampleRate, (int) (180.0 * sampleRate));
        const auto out = render (stage, 0, in, 512, [=] (int) { return semitones; });

        const double expected = 440.0 * std::pow (2.0, semitones / 12.0);
        CAPTURE (semitones);
        REQUIRE (allFinite (out));
        CHECK (std::abs (cents (medianFrequency (out, (int) (170.0 * sampleRate), (int) out.size(), sampleRate), expected)) < 2.0);
        // Skip the sine's onset out of the initial silence; everything after it is under the bound.
        CHECK (maxStep (out, 2 * stage.getLatencySamples()) < stepBound (expected, sampleRate));
    }
}

TEST_CASE ("DopplerResampler: sweeps and target jumps are click-free", "[doppler][resampler]")
{
    constexpr double sampleRate = 48000.0;
    const auto in = sine (440.0, sampleRate, (int) (20.0 * sampleRate));

    const auto sweep = [] (int n) { return 12.0f * std::sin ((float) n * 0.0002f); };
    const auto square = [] (int n) { return (n / 7000) % 2 == 0 ? 12.0f : -12.0f; };
    const auto broken = [] (int n) { return (n / 3000) % 3 == 0 ? kNaN : ((n / 3000) % 3 == 1 ? 5.0f : kInf); };

    for (const auto& shape : { std::function<float (int)> (sweep), std::function<float (int)> (square),
                               std::function<float (int)> (broken) })
        for (const int block : { 32, 512 })
        {
            DopplerResampler stage;
            stage.prepare (sampleRate, 512);
            const auto out = render (stage, 0, in, block, shape);
            CAPTURE (block);
            CHECK (allFinite (out));
            CHECK (maxStep (out, 2 * stage.getLatencySamples()) < stepBound (880.0, sampleRate));
        }
}

TEST_CASE ("DopplerResampler: extreme and non-finite values are contained", "[doppler][resampler][edge]")
{
    constexpr double sampleRate = 48000.0;
    const auto in = noise (60000);

    const auto run = [&] (float semitones)
    {
        DopplerResampler stage;
        stage.prepare (sampleRate, 512);
        return render (stage, 0, in, 512, [=] (int) { return semitones; });
    };

    // Beyond the range is the range's end; not a number, or infinite, is no shift.
    CHECK (run (1.0e30f) == run (DopplerResampler::kMaxSemitones));
    CHECK (run (-1.0e30f) == run (-DopplerResampler::kMaxSemitones));
    CHECK (run (kNaN) == run (0.0f));
    CHECK (run (kInf) == run (0.0f));
    CHECK (run (-kInf) == run (0.0f));

    // A non-finite input sample is replaced by silence and spreads to no other sample.
    DopplerResampler stage;
    stage.prepare (sampleRate, 512);
    auto bad = in;
    bad[100] = kNaN;
    bad[101] = kInf;
    CHECK (allFinite (render (stage, 0, bad, 512, [] (int) { return 0.7f; })));
}

TEST_CASE ("DopplerResampler: invalid calls are harmless", "[doppler][resampler][edge]")
{
    const std::vector<float> in { 1.0f, 2.0f, 3.0f };
    std::vector<float> out (3, 0.0f);

    DopplerResampler stage;
    stage.process (0, in.data(), out.data(), 3, 5.0f);   // before prepare(): passes the input through
    CHECK (out == in);

    stage.prepare (48000.0, 512);
    std::fill (out.begin(), out.end(), 0.0f);
    stage.process (-1, in.data(), out.data(), 3, 5.0f);
    CHECK (out == in);
    std::fill (out.begin(), out.end(), 0.0f);
    stage.process (MAX_SOURCES, in.data(), out.data(), 3, 5.0f);
    CHECK (out == in);
    stage.process (0, in.data(), out.data(), 0, 5.0f);
    stage.reset (-1);
    stage.reset (MAX_SOURCES);
    CHECK (stage.getDelaySamples (0) == (double) stage.getLatencySamples());
}

TEST_CASE ("DopplerResampler: output does not depend on the block size", "[doppler][resampler]")
{
    constexpr double sampleRate = 48000.0;
    const auto in = sine (1000.0, sampleRate, 200000);

    const auto run = [&] (int block, const std::function<float (int)>& shape)
    {
        DopplerResampler stage;
        stage.prepare (sampleRate, 512);
        return render (stage, 0, in, block, shape);
    };

    // Held: identical, including blocks far longer than the prepared size.
    const auto held = [] (int) { return 2.0f; };
    const auto reference = run (512, held);
    for (const int block : { 1, 32, 333, 4096, 100000 })
    {
        CAPTURE (block);
        CHECK (run (block, held) == reference);
    }

    // Moving: a straight line in semitones is reproduced by the in-block ramp at any block size.
    // The first block starts at its own target, so the line begins with a flat 4000 samples.
    const auto line = [] (int n) { return n <= 4000 ? 0.0f : 0.00001f * (float) (n - 4000); };
    const auto fine = run (1, line);
    for (const int block : { 32, 125, 500, 4000 })
    {
        const auto coarse = run (block, line);
        float worst = 0.0f;
        for (size_t n = 0; n < fine.size(); ++n)
            worst = std::max (worst, std::abs (coarse[n] - fine[n]));
        CAPTURE (block, worst);
        CHECK (worst < 0.002f);
    }
}

TEST_CASE ("DopplerResampler: in-place processing matches out-of-place", "[doppler][resampler]")
{
    const auto in = noise (30000);
    DopplerResampler a, b;
    a.prepare (48000.0, 512);
    b.prepare (48000.0, 512);
    const auto expected = render (a, 0, in, 512, [] (int) { return -1.5f; });

    auto buffer = in;
    for (int done = 0; done < (int) buffer.size(); done += 512)
    {
        const int n = std::min (512, (int) buffer.size() - done);
        b.process (0, buffer.data() + done, buffer.data() + done, n, -1.5f);
    }
    CHECK (buffer == expected);
}

TEST_CASE ("DopplerResampler: every object slot is independent and reset clears one or all", "[doppler][resampler]")
{
    const auto in = noise (8192);
    const auto semitonesFor = [] (int object) { return (float) (object % 25) - 12.0f; };

    auto shared = std::make_unique<DopplerResampler>();
    shared->prepare (48000.0, 512);
    std::array<std::vector<float>, MAX_SOURCES> together;
    for (auto& v : together)
        v.resize (in.size());
    for (int done = 0; done < (int) in.size(); done += 512)
        for (int t = 0; t < MAX_SOURCES; ++t)
            shared->process (t, in.data() + done, together[(size_t) t].data() + done, 512, semitonesFor (t));

    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        DopplerResampler alone;
        alone.prepare (48000.0, 512);
        CAPTURE (t);
        CHECK (render (alone, t, in, 512, [&] (int) { return semitonesFor (t); }) == together[(size_t) t]);
    }

    // reset (0) makes object 0 as new and leaves object 1's history playing.
    const std::vector<float> silence (1024, 0.0f);
    shared->reset (0);
    const auto cleared = render (*shared, 0, silence, 512, [] (int) { return 0.0f; });
    const auto kept = render (*shared, 1, silence, 512, [&] (int) { return semitonesFor (1); });
    CHECK (std::all_of (cleared.begin(), cleared.end(), [] (float v) { return v == 0.0f; }));
    CHECK (std::any_of (kept.begin(), kept.end(), [] (float v) { return v != 0.0f; }));

    shared->reset();
    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        CHECK (shared->getDelaySamples (t) == (double) shared->getLatencySamples());
        const auto quiet = render (*shared, t, silence, 512, [] (int) { return 0.0f; });
        CHECK (std::all_of (quiet.begin(), quiet.end(), [] (float v) { return v == 0.0f; }));
    }
}

TEST_CASE ("DopplerResampler: driven by DopplerVelocity, ordinary motion never needs a re-centring fade", "[doppler][resampler]")
{
    constexpr double sampleRate = 48000.0;
    constexpr int block = 512;
    constexpr float blockSeconds = (float) (block / sampleRate);

    // Returns the largest change of the delay over one block, in samples. A re-centring jump
    // would show as hundreds; the motion itself is at most block * |1 - ratio|.
    const auto largestDelayStep = [&] (int blocks, const std::function<void (float, float&, float&)>& positionAt,
                                       double& finalDelay, float& largestShift, int& latency)
    {
        DopplerResampler stage;
        stage.prepare (sampleRate, block);
        latency = stage.getLatencySamples();
        DopplerVelocity velocity;
        float az = 0.0f, dist = 0.5f;
        positionAt (0.0f, az, dist);
        velocity.reset (0, az, 0.0f, dist);

        std::vector<float> buffer ((size_t) block, 0.25f);
        double last = stage.getDelaySamples (0), largest = 0.0;
        largestShift = 0.0f;
        for (int b = 1; b <= blocks; ++b)
        {
            positionAt ((float) b * blockSeconds, az, dist);
            velocity.update (0, az, 0.0f, dist, 1.0f, blockSeconds);
            velocity.smooth (0);
            const float st = velocity.getSmoothedSemitones (0);
            largestShift = std::max (largestShift, std::abs (st));
            stage.process (0, buffer.data(), buffer.data(), block, st);
            largest = std::max (largest, std::abs (stage.getDelaySamples (0) - last));
            last = stage.getDelaySamples (0);
        }
        finalDelay = last;
        return largest;
    };

    double finalDelay = 0.0;
    float shift = 0.0f;
    int latency = 0;

    // Five minutes of a 5 m orbit at 0.3 turns a second, OpenSpatialDelay's default speed.
    const double orbit = largestDelayStep (28125, [] (float t, float& az, float& d) { az = (float) std::fmod (t * kTwoPi * 0.3, kTwoPi); d = 0.5f; },
                                           finalDelay, shift, latency);
    CAPTURE (orbit, shift, finalDelay, latency);
    CHECK (shift > 0.2f);
    CHECK (orbit < 10.0);

    // The full span, 12.5 m of travel to the virtual ear, at 20 m/s, then 60 s at rest. The delay
    // comes back to exactly the nominal latency, so a resting object is again a bit-exact copy.
    const double approach = largestDelayStep (6000, [] (float t, float& az, float& d)
                                              { const float x = std::max (2.5f - 12.5f, -10.0f) + std::min (12.5f, 20.0f * t);
                                                az = x < 0.0f ? -1.5707963f : 1.5707963f; d = std::abs (x) / 10.0f; },
                                              finalDelay, shift, latency);
    CAPTURE (approach);
    CHECK (shift > 0.9f);
    CHECK (approach < 45.0);
    CHECK (finalDelay == (double) latency);
}

TEST_CASE ("DopplerResampler: processing allocates and locks nothing", "[doppler][resampler][rt][rt-alloc][rt-lock]")
{
    requireRealtimeTrapCanary();

    auto stage = std::make_unique<DopplerResampler>();
    stage->prepare (48000.0, 256);
    std::vector<float> buffer (4096);

    for (const int block : { 1, 37, 256, 4096 })   // 4096 is longer than the prepared size (D-11)
    {
        resetRealtimeCounts();
        bool finite = true;
        for (int b = 0; b < 60; ++b)
        {
            const float wild[] = { 0.0f, 12.0f, -12.0f, 1.0e30f, kNaN, kInf, 0.3f };
            for (int t = 0; t < MAX_SOURCES; ++t)
            {
                for (int n = 0; n < block; ++n)
                    buffer[(size_t) n] = std::sin ((float) (b * block + n) * 0.05f);
                const float semitones = wild[(b / 7 + t) % 7];
                {
                    const ScopedRealtimeTrap trap;
                    stage->process (t, buffer.data(), buffer.data(), block, semitones);
                }
                for (int n = 0; n < block; ++n)
                    finite = finite && std::isfinite (buffer[(size_t) n]);
            }
        }
        {
            const ScopedRealtimeTrap trap;
            stage->reset (3);
            stage->reset();
        }

        const RealtimeCounts counts = realtimeCounts();
        CAPTURE (block, counts.allocs, counts.frees, counts.locks);
        CHECK (counts.allocs == 0);
        CHECK (counts.frees == 0);
        CHECK (counts.locks == 0);
        CHECK (finite);
    }
}
