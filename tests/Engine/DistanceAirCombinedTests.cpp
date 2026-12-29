#include <catch2/catch_test_macros.hpp>
#include <SpatialCore/Core/AirAbsorption.h>
#include <SpatialCore/Core/DistanceCurves.h>
#include <SpatialCore/Engine/RenderEngine.h>
#include <SpatialCore/IO/OutputFormatRegistry.h>
#include "../Support/RealtimeGuard.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

using namespace spatialcore;
using namespace spatialcore::test;

// engineComputesDistance (DIST-01, SpatialCore#4) and engineAppliesAirAbsorption (DIST-02,
// SpatialCore#5) together. The reference is always the two features apart: the input is filtered
// here, by AirAbsorption objects of the test's own, and rendered with only the distance flag set.
// Every comparison is bit-exact.

namespace
{
constexpr double kRate = 48000.0;
constexpr int kPrepared = 128;
constexpr std::array<int, 3> kSlots { 0, 5, MAX_SOURCES - 1 };

struct Path
{
    const char* name;
    OutputFormat format;
    bool hrtf;
    bool gainArraysCarryDistance;   // the distance is in the block-rate pan gains, not a ramp of its own
};

constexpr std::array<Path, 5> kPaths { {
    { "Simple binaural",   OutputFormat::Binaural,      false, true  },
    { "HRTF binaural",     OutputFormat::Binaural,      true,  false },
    { "Stereo variant",    OutputFormat::Stereo,        false, true  },
    { "Discrete surround", OutputFormat::Surround7_1_4, false, false },
    { "Ambisonics HOA",    OutputFormat::AmbisonicsHOA, false, false } } };

struct Scene
{
    std::array<ObjectState, MAX_SOURCES> objects {};
    std::array<DistanceCurve, MAX_SOURCES> curves {};
};

// Moving distances and changing curves; the azimuths move only when asked.
Scene sceneAt (int block, bool moveAzimuth)
{
    Scene s;
    for (int k = 0; k < (int) kSlots.size(); ++k)
    {
        const auto t = (size_t) kSlots[(size_t) k];
        const float az = 40.0f - 95.0f * (float) k + (moveAzimuth ? 4.0f * (float) block : 0.0f);
        s.objects[t] = { std::remainder (az, 360.0f), 0.0f,
                         0.5f + 0.45f * std::sin (0.7f * (float) block + 2.0f * (float) k), true };
        s.curves[t] = static_cast<DistanceCurve> ((block / 3 + k) % kNumDistanceCurves);
    }
    return s;
}

using Signals = std::array<std::vector<float>, MAX_SOURCES>;

Signals noiseSignals (int length)
{
    Signals x;
    unsigned seed = 21u;
    for (int t : kSlots)
        for (int n = 0; n < length; ++n)
        {
            seed = seed * 1664525u + 1013904223u;
            x[(size_t) t].push_back (0.25f * (float) ((double) seed / 2147483648.0 - 1.0));
        }
    return x;
}

struct Rig
{
    explicit Rig (const Path& path)
        : hrtf (path.hrtf), numCh (OutputFormatRegistry::getInfo (path.format).requiredChannels)
    {
        engine.prepare (kRate, kPrepared);
        engine.setOutputFormat (path.format);
        if (hrtf)
        {
            engine.setHRTFProfile (5);
            REQUIRE (engine.waitForHRTFProfileIdle (30000));
        }
        out.resize ((size_t) numCh);
    }

    // Appends n samples of output, read from x at the rig's position.
    void render (const Signals& x, const Scene& scene, int n, bool air)
    {
        ones.assign ((size_t) n, 1.0f);
        std::vector<float*> ptrs;
        for (auto& ch : out)
        {
            ch.resize ((size_t) (position + n), 0.0f);
            ptrs.push_back (ch.data() + position);
        }

        RenderSources src;
        src.numSamples = n;
        for (int t : kSlots)
        {
            src.monoBuffers[t] = x[(size_t) t].data() + position;
            src.tapFadeGainPerSample[t] = ones.data();
            src.objects[t] = scene.objects[(size_t) t];
            src.distanceCurve[t] = scene.curves[(size_t) t];
            src.objectLive[t] = src.sourceEnabledBlock[t] = true;
        }

        auto ctx = context (hrtf, air);
        ctx.engineSelectsHRTF = selectsHRTF;
        ctx.engineFadesFormatSwitch = fadesSwitch;
        engine.renderBlock (src, ctx, ptrs.data(), numCh);
        position += n;
    }

    static RenderBlockContext context (bool useHRTF, bool air)
    {
        RenderBlockContext ctx;
        ctx.sampleRate = kRate;
        ctx.engineComputesGains = true;
        ctx.engineDerivesDispatch = true;
        ctx.useHRTF = useHRTF;
        ctx.engineComputesDistance = true;
        ctx.engineAppliesAirAbsorption = air;
        return ctx;
    }

    RenderEngine engine;
    bool hrtf;
    int numCh;
    int position = 0;
    bool selectsHRTF = false;
    bool fadesSwitch = false;
    std::vector<float> ones;
    std::vector<std::vector<float>> out;
};

// The input each render path must hear: one filter per object, at its target from the first
// sample, with the distance set once per host block.
Signals prefiltered (Signals x, const std::vector<int>& blocks, bool moveAzimuth)
{
    for (int t : kSlots)
    {
        AirAbsorption filter;
        filter.prepare (kRate);
        int position = 0;
        for (int b = 0; b < (int) blocks.size(); ++b)
        {
            filter.setDistance (sceneAt (b, moveAzimuth).objects[(size_t) t].distance);
            if (b == 0)
                filter.snapToTarget();
            float* data = x[(size_t) t].data() + position;
            filter.process (data, data, blocks[(size_t) b]);
            position += blocks[(size_t) b];
        }
    }
    return x;
}

int total (const std::vector<int>& blocks)
{
    int n = 0;
    for (int b : blocks)
        n += b;
    return n;
}

double energy (const std::vector<std::vector<float>>& out)
{
    double sum = 0.0;
    for (auto& ch : out)
        for (float v : ch)
            sum += (double) v * v;
    return sum;
}
}

TEST_CASE ("Distance curves with air absorption: equal to the two features apart on every path",
           "[engine][distance][air]")
{
    const std::vector<int> blocks (60, kPrepared);
    const auto x = noiseSignals (total (blocks));
    const auto wet = prefiltered (x, blocks, true);

    for (const auto& path : kPaths)
    {
        INFO (path.name);
        Rig both (path), reference (path), dry (path);
        for (int b = 0; b < (int) blocks.size(); ++b)
        {
            both.render (x, sceneAt (b, true), kPrepared, true);
            reference.render (wet, sceneAt (b, true), kPrepared, false);
            dry.render (x, sceneAt (b, true), kPrepared, false);
        }
        CHECK (both.out == reference.out);
        CHECK (both.out != dry.out);   // the filter is audible, so the comparison means something
        CHECK (energy (both.out) > 0.0);
    }
}

TEST_CASE ("Distance curves with air absorption: an oversized block keeps one distance ramp across its pieces",
           "[engine][distance][air]")
{
    // Prepared blocks first (the HRTF path's first renderer fade ends there), then blocks the air
    // stage renders in pieces, the last piece short, then a prepared one: the state carries over.
    std::vector<int> blocks (40, kPrepared);
    for (int i = 0; i < 6; ++i)
        blocks.insert (blocks.end(), { 5 * kPrepared + 7, 2 * kPrepared, kPrepared });

    const auto x = noiseSignals (total (blocks));
    const auto wet = prefiltered (x, blocks, false);

    for (const auto& path : kPaths)
    {
        INFO (path.name);
        Rig both (path), reference (path);
        for (int b = 0; b < (int) blocks.size(); ++b)
        {
            const auto scene = sceneAt (b, false);
            const int n = blocks[(size_t) b];
            both.render (x, scene, n, true);

            // HRTF, Ambisonics and surround: the whole host block at once, whose distance gain is
            // one line from the first sample to the last. Simple and stereo: the distance is in the
            // pan gains, which finish in the first piece, as they do for a host sending the pieces.
            const int pieceMax = path.gainArraysCarryDistance ? kPrepared : n;
            for (int done = 0; done < n; done += pieceMax)
                reference.render (wet, scene, std::min (pieceMax, n - done), false);
        }
        CHECK (both.engine.getOversizedBlockCount() == 12);
        CHECK (both.out == reference.out);
        CHECK (energy (both.out) > 0.0);
    }
}

TEST_CASE ("Distance curves with air absorption: transparent at distance 0 across flag changes and a format fade",
           "[engine][distance][air]")
{
    // At distance 0 the air filter is exactly transparent, so a render with the flag on must equal
    // one that never had it on. The four curves differ there (+12, +12, +1.8 and +4.5 dB), so
    // switching them every block still ramps the distance gain. The azimuths stay put: the pan
    // ramps of an oversized block that the air stage splits are documented to end in its first piece.
    constexpr int big = 5 * kPrepared + 7;
    struct Step { int length; bool air; };

    std::vector<Step> steps (40, { kPrepared, true });   // the first renderer fade ends here
    steps.insert (steps.end(), {
        { big, true }, { kPrepared, true }, { 2 * kPrepared, true }, { kPrepared, true },
        { big, true }, { kPrepared, false }, { kPrepared, false }, { big, false },       // flag off after an oversized block
        { kPrepared, false }, { kPrepared, true }, { big, true }, { kPrepared, true } });
    const int switchAt = (int) steps.size();             // this block fades out, the next fades in
    steps.insert (steps.end(), {
        { big, true }, { big, true }, { kPrepared, true }, { big, true }, { kPrepared, true },
        { big, true }, { kPrepared, false }, { kPrepared, false } });

    struct Case
    {
        const char* name;
        Path path;
        OutputFormat switchTo;
        int profile;   // -1: the consumer chooses the path; otherwise engineSelectsHRTF with this profile
    };

    const std::array<Case, 7> cases { {
        { "Simple binaural to surround",    kPaths[0], OutputFormat::Surround7_1_4, -1 },
        { "HRTF binaural to Ambisonics",    kPaths[1], OutputFormat::AmbisonicsHOA, -1 },
        { "Stereo variant to surround",     kPaths[2], OutputFormat::Surround7_1_4, -1 },
        { "Surround to Ambisonics",         kPaths[3], OutputFormat::AmbisonicsHOA, -1 },
        { "Ambisonics to surround",         kPaths[4], OutputFormat::Surround7_1_4, -1 },
        { "Engine-selected HRTF",           kPaths[0], OutputFormat::Surround7_1_4, 5 },
        { "Engine-selected Simple profile", kPaths[0], OutputFormat::Surround7_1_4, 0 } } };

    std::vector<int> blocks;
    for (const auto& step : steps)
        blocks.push_back (step.length);
    const auto x = noiseSignals (total (blocks));

    for (const auto& c : cases)
    {
        INFO (c.name);
        Rig on (c.path), never (c.path);
        for (Rig* rig : { &on, &never })
        {
            rig->fadesSwitch = true;
            rig->numCh = std::max (rig->numCh, OutputFormatRegistry::getInfo (c.switchTo).requiredChannels);
            rig->out.resize ((size_t) rig->numCh);
            if (c.profile >= 0)
            {
                rig->selectsHRTF = true;
                rig->engine.setHRTFProfile (c.profile);
                REQUIRE (rig->engine.waitForHRTFProfileIdle (30000));
            }
        }

        int oversized = 0;
        for (int b = 0; b < (int) steps.size(); ++b)
        {
            INFO ("block " << b);
            if (b == switchAt)
            {
                on.engine.setOutputFormat (c.switchTo);
                never.engine.setOutputFormat (c.switchTo);
            }

            Scene scene = sceneAt (0, false);
            for (int k = 0; k < (int) kSlots.size(); ++k)
            {
                const auto t = (size_t) kSlots[(size_t) k];
                scene.objects[t].distance = 0.0f;
                scene.curves[t] = static_cast<DistanceCurve> ((b + k) % kNumDistanceCurves);
            }

            const int n = steps[(size_t) b].length;
            const int start = on.position;
            on.render (x, scene, n, steps[(size_t) b].air);
            never.render (x, scene, n, false);
            oversized += n > kPrepared ? 1 : 0;

            // Simple binaural and the stereo variants carry the distance in the pan gains, so an
            // oversized block may differ there (documented). The block after it may not.
            const auto format = b > switchAt ? c.switchTo : c.path.format;
            const bool simple = format == OutputFormat::Stereo
                                || (format == OutputFormat::Binaural && ! c.path.hrtf && c.profile != 5);
            if (simple && n > kPrepared)
                continue;

            bool same = true;
            for (int ch = 0; ch < on.numCh; ++ch)
                same = same && std::equal (on.out[(size_t) ch].begin() + start, on.out[(size_t) ch].end(),
                                           never.out[(size_t) ch].begin() + start);
            CHECK (same);
        }
        CHECK (on.engine.getOversizedBlockCount() == oversized);
        CHECK (energy (on.out) > 0.0);
    }
}

TEST_CASE ("Realtime: distance curves with air absorption allocate and lock nothing on any path",
           "[rt][rt-alloc][rt-lock][distance][air]")
{
    requireRealtimeTrapCanary();

#if JUCE_DEBUG
    constexpr bool hrirLookupTraces = true;   // Debug libmysofa prints per lookup, see RealtimeSafetyTests.cpp
#else
    constexpr bool hrirLookupTraces = false;
#endif

    constexpr int maxBlock = 4 * kPrepared;
    std::vector<float> signal ((size_t) maxBlock), ones ((size_t) maxBlock, 1.0f);
    for (int n = 0; n < maxBlock; ++n)
        signal[(size_t) n] = 0.1f * std::sin (0.2f * (float) n);

    for (const auto& path : kPaths)
    {
        INFO (path.name);
        Rig rig (path);
        for (auto& ch : rig.out)
            ch.assign ((size_t) maxBlock, 0.0f);
        std::vector<float*> ptrs;
        for (auto& ch : rig.out)
            ptrs.push_back (ch.data());

        resetRealtimeCounts();
        for (int b = 0; b < 80; ++b)
        {
            RenderSources src;
            src.numSamples = b % 4 == 3 ? maxBlock : kPrepared;
            for (int t = 0; t < MAX_SOURCES; ++t)
            {
                src.monoBuffers[t] = signal.data();
                src.tapFadeGainPerSample[t] = ones.data();
                src.objects[t] = { (float) ((t * 30 + b * 5) % 360) - 180.0f, 0.0f,
                                   0.5f + 0.5f * std::sin (0.3f * (float) (b + t)), true };
                src.distanceCurve[t] = static_cast<DistanceCurve> ((b + t) % kNumDistanceCurves);
                src.objectLive[t] = true;
            }
            const auto ctx = Rig::context (path.hrtf, true);

            const ScopedRealtimeTrap trap;
            rig.engine.renderBlock (src, ctx, ptrs.data(), rig.numCh);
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
        CHECK (energy (rig.out) > 0.0);
    }
}
