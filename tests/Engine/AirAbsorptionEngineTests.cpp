#include <catch2/catch_test_macros.hpp>
#include <SpatialCore/Core/AirAbsorption.h>
#include <SpatialCore/Engine/RenderEngine.h>
#include <SpatialCore/IO/OutputFormatRegistry.h>
#include "../Support/RealtimeGuard.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <vector>

using namespace spatialcore;
using namespace spatialcore::test;

// DIST-02, SpatialCore#5: RenderBlockContext::engineAppliesAirAbsorption, the engine stage that runs
// one AirAbsorption filter per object ahead of every render path. The filter's own response is tested
// in Core/AirAbsorptionTests.cpp.

namespace
{
constexpr double kRate = 48000.0;
constexpr int kBlock = 256;

struct PathConfig
{
    const char* name;
    OutputFormat format;
    bool hrtf;
};

constexpr std::array<PathConfig, 5> kPaths { {
    { "Simple binaural",   OutputFormat::Binaural,      false },
    { "HRTF binaural",     OutputFormat::Binaural,      true  },
    { "Stereo variant",    OutputFormat::Stereo,        false },
    { "Discrete surround", OutputFormat::Surround7_1_4, false },
    { "Ambisonics HOA",    OutputFormat::AmbisonicsHOA, false } } };

int channelsOf (OutputFormat format) { return OutputFormatRegistry::getInfo (format).requiredChannels; }

std::unique_ptr<RenderEngine> makeEngine (const PathConfig& path, int prepared = kBlock)
{
    auto engine = std::make_unique<RenderEngine>();
    engine->prepare (kRate, prepared);
    engine->setOutputFormat (path.format);
    if (path.hrtf)
    {
        engine->setHRTFProfile (5);
        REQUIRE (engine->waitForHRTFProfileIdle (30000));
    }
    return engine;
}

using Channels = std::vector<std::vector<float>>;

// Feeds objects from long mono signals, block by block, with a distance gain of 1 so that only the
// air stage can make a distance audible.
struct Player
{
    explicit Player (const PathConfig& p, int prepared = kBlock) : path (p), engine (makeEngine (p, prepared)) {}

    void addObject (int slot, std::vector<float> signal, float azimuth, float distance)
    {
        signals[(size_t) slot] = std::move (signal);
        states[(size_t) slot] = { azimuth, 0.0f, distance, true };
    }

    // Appends numSamples samples of output to `out`.
    void render (int numSamples, bool air)
    {
        ones.assign ((size_t) numSamples, 1.0f);
        const int numCh = channelsOf (path.format);
        out.resize ((size_t) numCh);
        std::vector<float*> ptrs;
        for (auto& ch : out)
        {
            ch.resize ((size_t) (position + numSamples), 0.0f);
            ptrs.push_back (ch.data() + position);
        }

        RenderSources sources;
        sources.numSamples = numSamples;
        for (size_t t = 0; t < signals.size(); ++t)
        {
            if (signals[t].empty())
                continue;
            REQUIRE (signals[t].size() >= (size_t) (position + numSamples));
            sources.monoBuffers[t] = signals[t].data() + position;
            sources.tapFadeGainPerSample[t] = ones.data();
            sources.distGainPerSample[t] = ones.data();
            sources.objects[t] = states[t];
            sources.objectLive[t] = true;
            sources.sourceEnabledBlock[t] = true;
        }

        RenderBlockContext ctx;
        ctx.sampleRate = rate;
        ctx.engineComputesGains = ! consumerGains;
        ctx.engineDerivesDispatch = true;
        ctx.engineSelectsHRTF = ! consumerGains;
        ctx.useHRTF = path.hrtf;
        ctx.engineFadesFormatSwitch = fadesFormatSwitch;
        ctx.engineAppliesAirAbsorption = air;
        if (consumerGains)
            for (size_t t = 0; t < signals.size(); ++t)
            {
                ctx.objGains[t].leftGain = ctx.objGainL[t] = 0.6f;
                ctx.objGains[t].rightGain = ctx.objGainR[t] = 0.3f;
                std::fill (std::begin (ctx.objChannelGains[t]), std::end (ctx.objChannelGains[t]), 0.25f);
            }
        engine->renderBlock (sources, ctx, ptrs.data(), numCh);
        position += numSamples;
    }

    void renderBlocks (int blocks, bool air)
    {
        for (int b = 0; b < blocks; ++b)
            render (kBlock, air);
    }

    PathConfig path;
    std::unique_ptr<RenderEngine> engine;
    std::array<std::vector<float>, MAX_SOURCES> signals;
    std::array<ObjectState, MAX_SOURCES> states {};
    std::vector<float> ones;
    Channels out;
    int position = 0;
    double rate = kRate;
    bool consumerGains = false;       // engineComputesGains off: fixed gains and useHRTF from here
    bool fadesFormatSwitch = false;
};

std::vector<float> noise (int length, unsigned seed)
{
    std::vector<float> x ((size_t) length);
    for (auto& v : x)
    {
        seed = seed * 1664525u + 1013904223u;
        v = 0.25f * (float) ((double) seed / 2147483648.0 - 1.0);
    }
    return x;
}

std::vector<float> tone (int length, double frequency)
{
    std::vector<float> x ((size_t) length);
    for (int n = 0; n < length; ++n)
        x[(size_t) n] = 0.25f * (float) std::sin (2.0 * 3.14159265358979323846 * frequency * n / kRate);
    return x;
}

// What the engine's stage must hand to the render path: the signal through one filter that starts
// at its target, with the distance set once per block.
std::vector<float> filtered (std::vector<float> x, float distance, double rate = kRate)
{
    AirAbsorption filter;
    filter.prepare (rate);
    filter.setDistance (distance);
    filter.snapToTarget();
    filter.process (x.data(), x.data(), (int) x.size());
    return x;
}

// The largest sample-to-sample step of a channel from sample `from` on.
double largestStep (const std::vector<float>& y, size_t from)
{
    double worst = 0.0;
    for (size_t n = std::max<size_t> (from, 1); n < y.size(); ++n)
        worst = std::max (worst, std::abs ((double) y[n] - y[n - 1]));
    return worst;
}

double energy (const Channels& out, size_t from)
{
    double sum = 0.0;
    for (auto& ch : out)
        for (size_t i = from; i < ch.size(); ++i)
            sum += (double) ch[i] * ch[i];
    return sum;
}
}

TEST_CASE ("Engine air absorption: every path hears each object's own filter exactly once", "[air][engine]")
{
    constexpr int blocks = 24;
    for (const auto& path : kPaths)
    {
        INFO (path.name);
        const auto a = noise (blocks * kBlock, 1u), b = noise (blocks * kBlock, 2u), c = noise (blocks * kBlock, 3u);

        Player stage (path);
        stage.addObject (0, a, 30.0f, 0.9f);
        stage.addObject (5, b, -110.0f, 0.4f);
        stage.addObject (31, c, 170.0f, 0.0f);
        stage.renderBlocks (blocks, true);

        // The same scene with the flag off and the signals filtered beforehand.
        Player reference (path);
        reference.addObject (0, filtered (a, 0.9f), 30.0f, 0.9f);
        reference.addObject (5, filtered (b, 0.4f), -110.0f, 0.4f);
        reference.addObject (31, c, 170.0f, 0.0f);
        reference.renderBlocks (blocks, false);

        CHECK (stage.out == reference.out);
        CHECK (energy (stage.out, 0) > 0.0);
        CHECK (stage.signals[0] == a);   // the consumer's buffer is only read
    }
}

TEST_CASE ("Engine air absorption: a far object loses high frequencies on every path, lows stay", "[air][engine]")
{
    constexpr int blocks = 40;
    const auto level = [] (const PathConfig& path, double frequency, float distance, bool air)
    {
        Player player (path);
        player.addObject (0, tone (blocks * kBlock, frequency), 40.0f, distance);
        player.renderBlocks (blocks, air);
        return 10.0 * std::log10 (energy (player.out, (size_t) (blocks * kBlock / 2)));
    };

    for (const auto& path : kPaths)
    {
        INFO (path.name);
        // Each distance against its own flag-off render, so the path's own distance law cancels.
        const double nearHigh = level (path, 8000.0, 0.1f, true) - level (path, 8000.0, 0.1f, false);
        const double farHigh  = level (path, 8000.0, 0.9f, true) - level (path, 8000.0, 0.9f, false);
        const double farLow   = level (path, 100.0, 0.9f, true) - level (path, 100.0, 0.9f, false);
        CAPTURE (nearHigh, farHigh, farLow);
        CHECK (nearHigh > -0.5);
        CHECK (farHigh < -20.0);
        CHECK (std::abs (farLow) < 0.1);
    }
}

TEST_CASE ("Engine air absorption: distance 0 with the flag on equals the flag off, bit for bit", "[air][engine]")
{
    for (const auto& path : kPaths)
    {
        INFO (path.name);
        const auto x = noise (12 * kBlock, 4u);
        Player on (path), off (path);
        on.addObject (3, x, -60.0f, 0.0f);
        off.addObject (3, x, -60.0f, 0.0f);
        on.renderBlocks (12, true);
        off.renderBlocks (12, false);
        CHECK (on.out == off.out);
    }
}

TEST_CASE ("Engine air absorption: an oversized block renders as the same samples in pieces (D-11)", "[air][engine]")
{
    constexpr int oversized = 1000;   // 256 + 256 + 256 + 232
    for (const auto& path : kPaths)
    {
        INFO (path.name);
        const auto x = noise (20 * kBlock + 6 * oversized, 5u);
        Player big (path), pieces (path);
        big.addObject (0, x, 75.0f, 0.8f);
        pieces.addObject (0, x, 75.0f, 0.8f);

        // The first profile's crossfade is over first: its length follows the host's block size.
        big.renderBlocks (20, true);
        pieces.renderBlocks (20, true);

        for (int b = 0; b < 6; ++b)
        {
            big.render (oversized, true);
            for (int n : { 256, 256, 256, 232 })
                pieces.render (n, true);
        }

        CHECK (big.out == pieces.out);
        CHECK (big.engine->getOversizedBlockCount() == 6);
        for (auto& ch : big.out)
            CHECK (std::all_of (ch.begin(), ch.end(), [] (float v) { return std::isfinite (v); }));
    }
}

TEST_CASE ("Engine air absorption: prepare() leaves no filter state behind", "[air][engine]")
{
    for (const auto& path : kPaths)
    {
        if (path.hrtf)
            continue;   // the convolvers' own tails across prepare() are not this stage's business
        INFO (path.name);
        const auto x = noise (20 * kBlock, 6u);
        Player used (path), fresh (path);
        used.addObject (0, x, 20.0f, 1.0f);
        used.renderBlocks (20, true);

        used.engine->prepare (kRate, kBlock);
        // Silence through the just-prepared engine: any output is a leftover tail. The first block
        // also glides the path's own gains, which silence hides.
        used.position = 0;
        used.out.clear();
        used.addObject (0, std::vector<float> (4 * kBlock, 0.0f), 20.0f, 1.0f);
        used.renderBlocks (4, true);
        // Channel LFE has its own 120 Hz filter, reset by prepare() too, so every channel is silent.
        CHECK (energy (used.out, 0) == 0.0);
    }
}

TEST_CASE ("Engine air absorption: switching the flag glides, and off ends in the untouched render", "[air][engine]")
{
    const PathConfig& path = kPaths[2];   // stereo: no memory of its own beyond the gain ramp
    constexpr int blocks = 150;
    const auto x = tone (blocks * kBlock, 200.0);

    Player toggled (path), off (path);
    toggled.addObject (0, x, 0.0f, 1.0f);
    off.addObject (0, x, 0.0f, 1.0f);
    toggled.renderBlocks (10, false);
    toggled.renderBlocks (70, true);
    toggled.renderBlocks (70, false);
    off.renderBlocks (blocks, false);

    const auto worstBend = [] (const std::vector<float>& y)
    {
        double worst = 0.0;
        for (size_t n = 2 * kBlock; n < y.size(); ++n)
            worst = std::max (worst, std::abs ((double) y[n] - 2.0 * y[n - 1] + y[n - 2]));
        return worst;
    };
    CAPTURE (worstBend (toggled.out[0]), worstBend (off.out[0]));
    CHECK (worstBend (toggled.out[0]) < 1.5 * worstBend (off.out[0]));
    CHECK (toggled.out[0] != off.out[0]);

    // 0.25 s after the switch off the stage has stopped: bit-identical again.
    const auto tail = (std::ptrdiff_t) (130 * kBlock);
    CHECK (std::equal (toggled.out[0].begin() + tail, toggled.out[0].end(), off.out[0].begin() + tail));
}

TEST_CASE ("Engine air absorption: a slot that starts late starts at its own distance, not in a glide", "[air][engine]")
{
    const PathConfig& path = kPaths[3];
    const auto x = noise (20 * kBlock, 7u);
    Player player (path), reference (path);
    player.renderBlocks (4, true);      // the stage runs, slot 2 has no signal yet
    reference.renderBlocks (4, false);
    player.addObject (2, x, 45.0f, 1.0f);

    auto expected = filtered (std::vector<float> (x.begin() + 4 * kBlock, x.end()), 1.0f);
    expected.insert (expected.begin(), (size_t) (4 * kBlock), 0.0f);
    reference.addObject (2, expected, 45.0f, 1.0f);

    player.renderBlocks (16, true);
    reference.renderBlocks (16, false);
    CHECK (player.out == reference.out);
}

TEST_CASE ("Engine air absorption: the flag coming back on during the wind-down never clicks", "[air][engine]")
{
    // Object 0 keeps the stage winding down; the others start while the flag is off, so they play
    // unfiltered until it comes back on.
    const PathConfig& path = kPaths[2];
    for (int others : { 1, MAX_SOURCES - 1 })
        for (int gap : { 1, 2, 8, 16, 24, 64 })
        {
            CAPTURE (others, gap);
            const int blocks = 60 + gap;
            Player player (path), plain (path);
            player.addObject (0, std::vector<float> ((size_t) (blocks * kBlock), 0.0f), 0.0f, 1.0f);
            player.renderBlocks (20, true);

            for (int t = 1; t <= others; ++t)
            {
                player.addObject (t, tone (blocks * kBlock, 100.0), 0.0f, 1.0f);
                plain.addObject (t, tone (blocks * kBlock, 100.0), 0.0f, 1.0f);
            }
            player.renderBlocks (gap, false);
            player.renderBlocks (40, true);
            plain.renderBlocks (blocks, false);

            // Steps are read from the block the flag returns in; the tone's own step is the yardstick.
            // A glide changes the filter's delay, which stretches the tone a little; a click is many times it.
            const auto from = (size_t) ((20 + gap) * kBlock);
            CHECK (largestStep (player.out[0], from) < 1.5 * largestStep (plain.out[0], from));
        }
}

TEST_CASE ("Engine air absorption: one block off, and a slot that leaves and returns, never click", "[air][engine]")
{
    const PathConfig& path = kPaths[2];
    constexpr int blocks = 80;
    const auto x = tone (blocks * kBlock, 100.0);
    Player plain (path);
    plain.addObject (1, x, 0.0f, 1.0f);
    plain.renderBlocks (blocks, false);
    const double own = largestStep (plain.out[0], 2 * kBlock);

    SECTION ("the flag is off for a single block")
    {
        Player player (path);
        player.addObject (1, x, 0.0f, 1.0f);
        player.renderBlocks (30, true);
        player.renderBlocks (1, false);
        player.renderBlocks (40, true);
        CHECK (largestStep (player.out[0], 2 * kBlock) < 1.5 * own);
    }

    SECTION ("a filtered slot goes silent in the wind-down, returns, then the flag comes back")
    {
        Player player (path);
        player.addObject (0, std::vector<float> (x.size(), 0.0f), 0.0f, 1.0f);
        player.addObject (1, x, 0.0f, 1.0f);
        player.renderBlocks (20, true);
        player.renderBlocks (2, false);
        player.signals[1].clear();
        player.renderBlocks (2, false);
        player.addObject (1, x, 0.0f, 1.0f);
        player.renderBlocks (4, false);
        const auto from = (size_t) player.position;   // the return itself is the consumer's onset
        player.renderBlocks (40, true);
        CHECK (largestStep (player.out[0], from) < 1.5 * own);
    }
}

TEST_CASE ("Engine air absorption: an oversized block keeps the flag-off renderer crossfade", "[air][engine][hrtf-switch]")
{
    // At distance 0 the filters are open, so only the piecewise rendering could change the output.
    constexpr int oversized = 4 * kBlock;
    const auto x = noise (48 * oversized, 10u);
    Player on (kPaths[1]), off (kPaths[1]);
    int fadeBlocks[2] = {};
    int index = 0;
    for (auto* player : { &on, &off })
    {
        player->addObject (0, x, 50.0f, 0.0f);
        for (int b = 0; b < 12; ++b)   // past the first profile's own fade, so the next one can load
            player->render (oversized, player == &on);
        player->engine->setHRTFProfile (1);
        REQUIRE (player->engine->waitForHRTFProfileIdle (30000));
        for (int b = 0; b < 36; ++b)
        {
            player->render (oversized, player == &on);
            fadeBlocks[index] += player->engine->isRendererCrossfadeActive() ? 1 : 0;
        }
        ++index;
    }
    CHECK (fadeBlocks[1] == 7);   // 8 host blocks long, over by the end of the eighth
    CHECK (fadeBlocks[0] == fadeBlocks[1]);
    CHECK (on.out == off.out);
}

TEST_CASE ("Engine air absorption: a faded format switch keeps the filters running", "[air][engine]")
{
    constexpr int blocks = 24;
    const auto x = noise (blocks * kBlock, 11u);
    Player stage (kPaths[3]), reference (kPaths[3]);
    stage.addObject (0, x, 65.0f, 0.8f);
    reference.addObject (0, filtered (x, 0.8f), 65.0f, 0.8f);

    for (auto* player : { &stage, &reference })
    {
        player->fadesFormatSwitch = true;
        const bool air = player == &stage;
        player->renderBlocks (8, air);
        for (auto format : { OutputFormat::Stereo, OutputFormat::Binaural })
        {
            player->engine->setOutputFormat (format);
            const auto start = (size_t) player->position;
            player->renderBlocks (8, air);
            CHECK (player->out[0][start + kBlock - 1] == 0.0f);   // faded out
            CHECK (player->out[0][start + kBlock] == 0.0f);       // and in
        }
    }
    CHECK (stage.out == reference.out);
}

TEST_CASE ("Engine air absorption: works with gains the consumer supplies", "[air][engine]")
{
    constexpr int blocks = 12;
    for (const auto& path : kPaths)
    {
        INFO (path.name);
        const auto x = noise (blocks * kBlock, 12u);
        Player stage (path), reference (path);
        stage.consumerGains = reference.consumerGains = true;
        stage.addObject (4, x, -35.0f, 0.7f);
        reference.addObject (4, filtered (x, 0.7f), -35.0f, 0.7f);
        stage.renderBlocks (blocks, true);
        reference.renderBlocks (blocks, false);
        CHECK (stage.out == reference.out);
        CHECK (energy (stage.out, 0) > 0.0);
        CHECK (stage.engine->getUnsuppliedGainsBlockCount() == 0);
    }
}

TEST_CASE ("Engine air absorption: prepare() at another rate and block size redesigns every filter", "[air][engine]")
{
    constexpr int before = 8 * kBlock;
    for (const auto& path : kPaths)
        for (const auto& [rate, block] : { std::pair { 96000.0, 512 }, std::pair { 44100.0, 128 } })
        {
            CAPTURE (path.name, rate, block);
            const auto a = noise (before, 13u), b = noise (16 * block, 14u);

            auto raw = a;
            raw.insert (raw.end(), b.begin(), b.end());
            auto prefiltered = filtered (a, 0.8f);
            const auto second = filtered (b, 0.8f, rate);
            prefiltered.insert (prefiltered.end(), second.begin(), second.end());

            Player stage (path), reference (path);
            stage.addObject (0, raw, 100.0f, 0.8f);
            reference.addObject (0, prefiltered, 100.0f, 0.8f);
            for (auto* player : { &stage, &reference })
            {
                player->renderBlocks (8, player == &stage);
                player->engine->prepare (rate, block);
                REQUIRE (player->engine->waitForHRTFProfileIdle (30000));
                player->rate = rate;
                for (int i = 0; i < 16; ++i)
                    player->render (block, player == &stage);
            }
            CHECK (stage.out == reference.out);
            CHECK (energy (stage.out, (size_t) before) > 0.0);
        }
}

TEST_CASE ("Engine air absorption: a non-finite or negative distance stays finite", "[air][engine]")
{
    const float inf = std::numeric_limits<float>::infinity();
    for (const auto& path : kPaths)
    {
        INFO (path.name);
        Player player (path);
        player.addObject (0, noise (12 * kBlock, 8u), 10.0f, 0.5f);
        for (float d : { 0.5f, std::numeric_limits<float>::quiet_NaN(), inf, -inf, -2.0f, 1.0e30f })
        {
            player.states[0].distance = d;
            player.renderBlocks (2, true);
        }
        for (auto& ch : player.out)
            CHECK (std::all_of (ch.begin(), ch.end(), [] (float v) { return std::isfinite (v); }));
    }
}

TEST_CASE ("Realtime: the air-absorption stage allocates and locks nothing on any path", "[rt][rt-alloc][rt-lock][air]")
{
    requireRealtimeTrapCanary();

#if JUCE_DEBUG
    constexpr bool hrirLookupTraces = true;   // Debug libmysofa prints per lookup, see RealtimeSafetyTests.cpp
#else
    constexpr bool hrirLookupTraces = false;
#endif

    constexpr int maxBlock = 1024;   // four times the prepared size: the oversized pieces too
    std::vector<float> signal = noise (maxBlock, 9u), ones ((size_t) maxBlock, 1.0f);

    for (const auto& path : kPaths)
    {
        INFO (path.name);
        auto engine = makeEngine (path);
        const int numCh = channelsOf (path.format);
        Channels out ((size_t) numCh, std::vector<float> ((size_t) maxBlock));
        std::vector<float*> ptrs;
        for (auto& ch : out)
            ptrs.push_back (ch.data());

        resetRealtimeCounts();
        for (int block = 0; block < 120; ++block)
        {
            RenderSources sources;
            sources.numSamples = block % 10 == 9 ? maxBlock : kBlock;
            for (int t = 0; t < MAX_SOURCES; ++t)
            {
                sources.monoBuffers[t] = signal.data();
                sources.tapFadeGainPerSample[t] = ones.data();
                sources.distGainPerSample[t] = ones.data();
                sources.objects[t] = { (float) ((t * 30 + block * 5) % 360) - 180.0f, 0.0f,
                                       0.5f + 0.5f * std::sin (0.3f * (float) block + (float) t), true };
                sources.objectLive[t] = true;
            }

            RenderBlockContext ctx;
            ctx.sampleRate = kRate;
            ctx.engineComputesGains = true;
            ctx.engineDerivesDispatch = true;
            ctx.engineSelectsHRTF = true;
            ctx.engineFadesFormatSwitch = true;
            ctx.engineAppliesAirAbsorption = block % 40 < 30;   // on, off (the closing glide), on again

            const ScopedRealtimeTrap trap;
            engine->renderBlock (sources, ctx, ptrs.data(), numCh);
        }

        const RealtimeCounts counts = realtimeCounts();
        CAPTURE (counts.allocs, counts.frees, counts.locks);
        if (counts.allocs != 0)
            printFirstOffender();
        if (! (path.hrtf && hrirLookupTraces))
        {
            CHECK (counts.allocs == 0);
            CHECK (counts.frees == 0);
            CHECK (counts.locks == 0);
        }
    }
}
