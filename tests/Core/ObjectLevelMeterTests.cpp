// ObjectLevelMeter (UI-04, SpatialCore#7): the audio-to-UI level hand-off. What the map draws from it
// is tested in tests/UI/ObjectLevelTests.cpp.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "../Support/RealtimeGuard.h"
#include <SpatialCore/Core/ObjectLevelMeter.h>
#include <juce_core/juce_core.h>

#include <atomic>
#include <cmath>
#include <limits>
#include <thread>
#include <vector>

using namespace spatialcore;
using namespace spatialcore::test;

namespace
{

constexpr double kRate = 48000.0;

// `seconds` of a sine into object 0, in blocks of `block`.
float meteredSine (float amplitude, int block, double seconds)
{
    ObjectLevelMeter meter;
    meter.prepare (kRate);
    std::vector<float> buffer ((size_t) block);
    const int blocks = (int) (seconds * kRate) / block;
    int n = 0;
    for (int b = 0; b < blocks; ++b)
    {
        for (auto& v : buffer)
            v = amplitude * (float) std::sin (juce::MathConstants<double>::twoPi * 1000.0 * n++ / kRate);
        meter.process (0, buffer.data(), block);
    }
    return meter.getLevel (0);
}

} // namespace

TEST_CASE ("Levels: process measures RMS at any block size", "[levels]")
{
    for (int block : { 16, 64, 512, 4096 })
    {
        CAPTURE (block);
        CHECK (meteredSine (1.0f, block, 2.0) == Catch::Approx (0.7071).epsilon (0.02));
        CHECK (meteredSine (0.01f, block, 2.0) == Catch::Approx (0.007071).epsilon (0.02));
    }
}

TEST_CASE ("Levels: a silent object falls to exactly zero", "[levels]")
{
    ObjectLevelMeter meter;
    meter.prepare (kRate);
    meter.setLevel (0, 1.0f);

    const std::vector<float> zeros (480, 0.0f);
    float previous = meter.getLevel (0);
    for (int b = 0; b < 100; ++b)   // one second
    {
        meter.process (0, b % 2 == 0 ? nullptr : zeros.data(), 480);
        CHECK (meter.getLevel (0) < previous);
        previous = meter.getLevel (0);
    }
    CHECK (ObjectLevelMeter::toDisplayRange (previous) < 0.5f);

    for (int b = 0; b < 400; ++b)
        meter.process (0, nullptr, 480);
    CHECK (meter.getLevel (0) == 0.0f);
}

TEST_CASE ("Levels: bad input never reaches the reader", "[levels]")
{
    ObjectLevelMeter meter;
    meter.prepare (kRate);
    CHECK (meter.getLevel (0) == 0.0f);

    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    for (float bad : { nan, inf, -inf })
    {
        const float block[] = { 0.5f, bad, 0.5f };
        meter.process (0, block, 3);
        CHECK (meter.getLevel (0) == 0.0f);
        meter.setLevel (0, bad);
        CHECK (meter.getLevel (0) == 0.0f);
    }
    meter.setLevel (0, -1.0f);
    CHECK (meter.getLevel (0) == 0.0f);

    const float good[] = { 0.5f };
    meter.process (-1, good, 1);
    meter.process (MAX_SOURCES, good, 1);
    meter.process (0, good, 0);
    meter.setLevel (MAX_SOURCES, 1.0f);
    for (int i = -1; i <= MAX_SOURCES; ++i)
        CHECK (meter.getLevel (i) == 0.0f);

    meter.setLevel (MAX_SOURCES - 1, 0.25f);
    CHECK (meter.getLevel (MAX_SOURCES - 1) == 0.25f);
    CHECK (meter.getLevel (MAX_SOURCES - 2) == 0.0f);
    meter.reset();
    CHECK (meter.getLevel (MAX_SOURCES - 1) == 0.0f);
}

TEST_CASE ("Levels: the display range is linear in decibels", "[levels]")
{
    CHECK (ObjectLevelMeter::toDisplayRange (0.0f) == 0.0f);
    CHECK (ObjectLevelMeter::toDisplayRange (0.0005f) == 0.0f);   // -66 dB
    CHECK (ObjectLevelMeter::toDisplayRange (0.0316228f) == Catch::Approx (0.5f).margin (1.0e-4));   // -30 dB
    CHECK (ObjectLevelMeter::toDisplayRange (1.0f) == 1.0f);
    CHECK (ObjectLevelMeter::toDisplayRange (4.0f) == 1.0f);
}

TEST_CASE ("Levels: the audio-thread calls allocate and lock nothing", "[levels][rt][rt-alloc][rt-lock]")
{
    requireRealtimeTrapCanary();

    ObjectLevelMeter meter;
    meter.prepare (kRate);
    const std::vector<float> block (512, 0.25f);

    resetRealtimeCounts();
    {
        const ScopedRealtimeTrap trap;
        for (int b = 0; b < 100; ++b)
            for (int i = 0; i < MAX_SOURCES; ++i)
            {
                meter.process (i, i % 2 == 0 ? block.data() : nullptr, 512);
                if (i == 7)
                    meter.setLevel (i, 0.5f);
            }
    }
    const auto counts = realtimeCounts();
    CAPTURE (counts.allocs, counts.frees, counts.locks);
    CHECK (counts.allocs == 0);
    CHECK (counts.frees == 0);
    CHECK (counts.locks == 0);
    CHECK (meter.getLevel (0) > 0.2f);
}

TEST_CASE ("Levels: the 125 ms time constant holds at every sample rate", "[levels]")
{
    // After one time constant a steady full-scale input reaches 1 - 1/e of its mean square, and one
    // more time constant of silence leaves 1/e of that.
    const double risen = 1.0 - std::exp (-1.0);
    for (double rate : { 44100.0, 96000.0 })
    {
        ObjectLevelMeter meter;
        meter.prepare (rate);
        const int total = (int) (rate * 0.125);
        const std::vector<float> ones ((size_t) total, 1.0f);

        for (int done = 0; done < total; done += 100)
            meter.process (0, ones.data(), std::min (100, total - done));
        CAPTURE (rate, meter.getLevel (0));
        CHECK (meter.getLevel (0) == Catch::Approx (std::sqrt (risen)).epsilon (0.001));

        for (int done = 0; done < total; done += 100)
            meter.process (0, nullptr, std::min (100, total - done));
        CHECK (meter.getLevel (0) == Catch::Approx (std::sqrt (risen * std::exp (-1.0))).epsilon (0.001));
    }
}

TEST_CASE ("Levels: another thread can read while the audio thread writes", "[levels]")
{
    ObjectLevelMeter meter;
    meter.prepare (kRate);
    std::atomic<bool> started { false }, stop { false };
    std::thread audio ([&]
    {
        const std::vector<float> block (64, 0.5f);
        while (! stop.load())
        {
            for (int i = 0; i < MAX_SOURCES; ++i)
                meter.process (i, block.data(), 64);
            started.store (true);
        }
    });
    while (! started.load())
        std::this_thread::yield();

    bool valid = true;
    for (int n = 0; n < 100000; ++n)
    {
        const float level = meter.getLevel (n % MAX_SOURCES);
        valid = valid && level > 0.0f && level <= 0.5001f;
    }

    stop.store (true);
    audio.join();
    CHECK (valid);
}
