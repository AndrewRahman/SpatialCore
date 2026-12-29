// Per-object levels (UI-04, SpatialCore#7): the audio-to-UI hand-off, and what the map draws.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "UITestSupport.h"
#include "../Support/RealtimeGuard.h"
#include <SpatialCore/Core/ObjectLevelMeter.h>
#include <SpatialCore/UI/SpatialMapComponent.h>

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

juce::Image renderScene (const ObjectLevelMeter* meter, int selected = -1)
{
    SpatialMapComponent map (4);
    map.setSize (400, 400);
    map.setObjectState (0, 90.0f, 0.0f, 0.6f, true);
    map.setObjectState (1, -90.0f, 0.0f, 0.6f, true);
    map.setObjectState (2, 180.0f, 0.0f, 0.6f, false);
    map.setSelectedObject (selected);
    map.setLevelMeter (meter);
    return renderToImage (map);
}

int differingPixels (const juce::Image& a, const juce::Image& b, juce::Rectangle<int> area)
{
    int n = 0;
    for (int y = area.getY(); y < area.getBottom(); ++y)
        for (int x = area.getX(); x < area.getRight(); ++x)
            n += a.getPixelAt (x, y) != b.getPixelAt (x, y) ? 1 : 0;
    return n;
}

int differingPixels (const juce::Image& a, const juce::Image& b) { return differingPixels (a, b, a.getBounds()); }

} // namespace

TEST_CASE ("Levels: process measures RMS at any block size", "[ui][levels]")
{
    for (int block : { 16, 64, 512, 4096 })
    {
        CAPTURE (block);
        CHECK (meteredSine (1.0f, block, 2.0) == Catch::Approx (0.7071).epsilon (0.02));
        CHECK (meteredSine (0.01f, block, 2.0) == Catch::Approx (0.007071).epsilon (0.02));
    }
}

TEST_CASE ("Levels: a silent object falls to exactly zero", "[ui][levels]")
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

TEST_CASE ("Levels: bad input never reaches the reader", "[ui][levels]")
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

TEST_CASE ("Levels: the display range is linear in decibels", "[ui][levels]")
{
    CHECK (ObjectLevelMeter::toDisplayRange (0.0f) == 0.0f);
    CHECK (ObjectLevelMeter::toDisplayRange (0.0005f) == 0.0f);   // -66 dB
    CHECK (ObjectLevelMeter::toDisplayRange (0.0316228f) == Catch::Approx (0.5f).margin (1.0e-4));   // -30 dB
    CHECK (ObjectLevelMeter::toDisplayRange (1.0f) == 1.0f);
    CHECK (ObjectLevelMeter::toDisplayRange (4.0f) == 1.0f);
}

TEST_CASE ("Levels: the audio-thread calls allocate and lock nothing", "[ui][levels][rt]")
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

TEST_CASE ("Levels: a map can paint while the audio thread writes", "[ui][levels]")
{
    ObjectLevelMeter meter;
    meter.prepare (kRate);
    std::atomic<bool> stop { false };
    std::thread audio ([&]
    {
        const std::vector<float> block (64, 0.5f);
        while (! stop.load())
            for (int i = 0; i < MAX_SOURCES; ++i)
                meter.process (i, block.data(), 64);
    });

    bool valid = true;
    for (int frame = 0; frame < 20; ++frame)
        valid = valid && renderScene (&meter).isValid() && std::isfinite (meter.getLevel (3));

    stop.store (true);
    audio.join();
    CHECK (valid);
    CHECK (meter.getLevel (3) <= 0.5001f);
}

TEST_CASE ("Map levels: no meter, or a silent one, draws exactly what it drew before", "[ui][map][pixels][levels]")
{
    ObjectLevelMeter silent;
    silent.setLevel (0, 0.0005f);   // under the display floor
    for (int selected : { -1, 0 })
        CHECK (differingPixels (renderScene (nullptr, selected), renderScene (&silent, selected)) == 0);
}

TEST_CASE ("Map levels: a loud object looks different from a silent one", "[ui][map][pixels][levels]")
{
    const juce::Rectangle<int> left (0, 100, 200, 200), right (200, 100, 200, 200);
    const auto plain = renderScene (nullptr);

    int previous = 0;
    for (float rms : { 0.003f, 0.03f, 0.3f, 1.0f })
    {
        ObjectLevelMeter meter;
        meter.setLevel (0, rms);
        meter.setLevel (2, 1.0f);   // disabled: never drawn
        const auto image = renderScene (&meter);

        const int changed = differingPixels (plain, image, left);
        CAPTURE (rms, changed, previous);
        CHECK (changed > previous);   // louder is larger
        CHECK (differingPixels (plain, image, right) == 0);
        previous = changed;
    }
    CHECK (differingPixels (plain, renderScene (nullptr)) == 0);
    CHECK (previous > 500);

    // The dot itself keeps its colour: the level is drawn around it.
    ObjectLevelMeter loud;
    loud.setLevel (0, 1.0f);
    SpatialMapComponent map (1);
    map.setSize (400, 400);
    map.setObjectState (0, 90.0f, 0.0f, 0.6f, true);
    map.setLevelMeter (&loud);
    const auto centre = map.getObjectScreenPos (0).roundToInt();
    CHECK (maxChannelDiff (renderToImage (map).getPixelAt (centre.x + 5, centre.y),
                           SpatialMapComponent::objectColours[0]) <= 8);
}
