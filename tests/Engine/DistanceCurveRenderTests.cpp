#include <catch2/catch_test_macros.hpp>
#include <SpatialCore/Core/SpatialMath.h>
#include <SpatialCore/Engine/RenderEngine.h>
#include <SpatialCore/IO/OutputFormatRegistry.h>
#include "../Support/RealtimeGuard.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

using namespace spatialcore;
using namespace spatialcore::test;

// ============================================================================
// DIST-01 (SpatialCore#4): RenderBlockContext::engineComputesDistance and
// RenderSources::distanceCurve, on every render path. "The consumer" below is a render with
// the flag off and the gain supplied in distGainPerSample, the route that existed before.
// ============================================================================

namespace
{
    constexpr int kBlock = 64;
    constexpr double kRate = 48000.0;
    constexpr DistanceCurve kAllCurves[] = { DistanceCurve::Inverse, DistanceCurve::InverseSquare,
                                             DistanceCurve::Linear, DistanceCurve::Exponential };

    struct Path { const char* name; OutputFormat format; bool hrtf; bool gainArraysCarryDistance; };
    constexpr Path kSpeaker { "discrete surround", OutputFormat::Surround7_1_4, false, false };
    constexpr Path kAmbi    { "Ambisonics",        OutputFormat::AmbisonicsHOA, false, false };
    constexpr Path kHrtf    { "HRTF binaural",     OutputFormat::Binaural,      true,  false };
    constexpr Path kSimple  { "Simple binaural",   OutputFormat::Binaural,      false, true };
    constexpr Path kStereo  { "stereo variant",    OutputFormat::Stereo,        false, true };
    constexpr Path kPaths[] = { kSpeaker, kAmbi, kHrtf, kSimple, kStereo };

    struct Rig
    {
        static constexpr int kMaxBlock = 1024;

        explicit Rig (const Path& path, int prepared = kBlock)
            : hrtf (path.hrtf), numCh (OutputFormatRegistry::getInfo (path.format).requiredChannels),
              mono ((size_t) kMaxBlock, 0.0f), ones ((size_t) kMaxBlock, 1.0f)
        {
            engine.prepare (kRate, prepared);
            engine.setOutputFormat (path.format);
            if (hrtf)
            {
                engine.setHRTFProfile (5);
                REQUIRE (engine.waitForHRTFProfileIdle (30000));
            }
            bank.assign ((size_t) numCh, std::vector<float> ((size_t) kMaxBlock, 0.0f));
            for (auto& ch : bank)
                ptrs.push_back (ch.data());
            for (auto& d : consumerGain)
                d.assign ((size_t) kMaxBlock, 1.0f);
        }

        // Object t sounds, at this position. Its consumer-side gain stays 1 unless written.
        void place (int t, float az, float distance, DistanceCurve curve = DistanceCurve::Inverse)
        {
            src.objects[t] = { az, 0.0f, distance, true };
            src.objectLive[t] = true;
            src.monoBuffers[t] = mono.data();
            src.tapFadeGainPerSample[t] = ones.data();
            src.distGainPerSample[t] = consumerGain[(size_t) t].data();
            src.distanceCurve[t] = curve;
        }

        RenderBlockContext context (bool engineDistance) const
        {
            RenderBlockContext ctx;
            ctx.sampleRate = kRate;
            ctx.engineComputesGains = engineGains;
            ctx.engineDerivesDispatch = true;
            ctx.engineSelectsHRTF = selectsHRTF;
            ctx.useHRTF = hrtf;
            ctx.engineComputesDistance = engineDistance;
            return ctx;
        }

        void render (bool engineDistance, int n = kBlock, bool dc = false)
        {
            for (int i = 0; i < n; ++i, ++clock)
                mono[(size_t) i] = dc ? 1.0f : 0.5f * std::sin (0.2f * (float) (clock % 100000));
            for (auto& ch : bank)
                std::fill (ch.begin(), ch.end(), 0.0f);
            src.numSamples = n;
            engine.renderBlock (src, context (engineDistance), ptrs.data(), numCh);
        }

        void settle (bool engineDistance, int blocks = 60)
        {
            for (int b = 0; b < blocks; ++b)
                render (engineDistance);
        }

        RenderEngine engine;
        bool hrtf;
        bool engineGains = true;
        bool selectsHRTF = false;
        int numCh;
        long clock = 0;
        RenderSources src;
        std::vector<float> mono, ones;
        std::array<std::vector<float>, MAX_SOURCES> consumerGain;
        std::vector<std::vector<float>> bank;
        std::vector<float*> ptrs;
    };

    float peak (const Rig& r, int n = kBlock)
    {
        float p = 0.0f;
        for (const auto& ch : r.bank)
            for (int i = 0; i < n; ++i)
                p = std::max (p, std::abs (ch[(size_t) i]));
        return p;
    }

    // Largest |a - scale * b| over the block.
    float worstDifference (const Rig& a, const Rig& b, float scale = 1.0f, int n = kBlock)
    {
        float worst = 0.0f;
        for (size_t c = 0; c < a.bank.size(); ++c)
            for (int i = 0; i < n; ++i)
            {
                const float d = std::abs (a.bank[c][(size_t) i] - scale * b.bank[c][(size_t) i]);
                worst = std::isfinite (d) ? std::max (worst, d) : 1.0e9f;
            }
        return worst;
    }

    bool identical (const Rig& a, const Rig& b, int n = kBlock)
    {
        for (size_t c = 0; c < a.bank.size(); ++c)
            if (std::memcmp (a.bank[c].data(), b.bank[c].data(), sizeof (float) * (size_t) n) != 0)
                return false;
        return true;
    }
}

TEST_CASE ("Distance curves: with the flag off the curve selection changes nothing", "[engine][distance]")
{
    for (const auto& path : kPaths)
    {
        INFO (path.name);
        Rig plain (path), selected (path);
        bool same = true;
        for (int b = 0; b < 12; ++b)
        {
            const float d = 0.5f + 0.4f * std::sin (0.5f * (float) b);
            for (auto* rig : { &plain, &selected })
            {
                std::fill (rig->consumerGain[0].begin(), rig->consumerGain[0].end(), distanceAttenuation (d));
                rig->place (0, 40.0f + 3.0f * (float) b, d);
            }
            selected.src.distanceCurve[0] = kAllCurves[b % 4];
            plain.render (false);
            selected.render (false);
            same = same && identical (plain, selected);
        }
        CHECK (same);
        CHECK (peak (plain) > 0.0f);
    }
}

TEST_CASE ("Distance curves: each curve renders its expected level on every path", "[engine][distance]")
{
    // At distance 0.5 the scaled distance r is 2.25: 1/r, 1/r^2, 2/3.25, 2^-1.25.
    constexpr float expected[] = { 0.4444444f, 0.1975309f, 0.6153846f, 0.4204482f };

    for (const auto& path : kPaths)
    {
        // Unity level without the feature: a consumer gain of 1, and, where the engine's own gain
        // array carries the default distance law, the distance at which that law is 1.
        Rig unity (path);
        unity.place (0, 40.0f, path.gainArraysCarryDistance ? 0.1875f : 0.5f);
        unity.settle (false);
        const float level = peak (unity);
        REQUIRE (level > 0.01f);
        // Scaling the input of the FFT convolver changes its rounding, by a few 1e-6 here.
        const float tolerance = (path.hrtf ? 2.0e-5f : 2.0e-6f) * std::max (1.0f, level);

        for (int c = 0; c < kNumDistanceCurves; ++c)
        {
            INFO (path.name << ", curve " << c);
            Rig rig (path);
            rig.place (0, 40.0f, 0.5f, kAllCurves[c]);
            rig.src.distGainPerSample[0] = nullptr;   // not needed any more
            rig.settle (true);
            CHECK (worstDifference (rig, unity, expected[c]) <= tolerance);
        }
    }
}

TEST_CASE ("Distance curves: the engine's gain is what a consumer would have supplied, ramp included",
           "[engine][distance]")
{
    // Moving distance and a curve that changes every third block, at the prepared block size and
    // at one the engine has to render in pieces on the HRTF path.
    for (const auto& path : { kSpeaker, kAmbi, kHrtf, kStereo })
        for (const int n : { 1, kBlock, 5 * kBlock + 7 })
        {
            INFO (path.name << ", block of " << n);
            Rig consumer (path), engine (path);
            float prev = 0.0f;
            bool same = true;
            float worst = 0.0f;

            for (int b = 0; b < 16; ++b)
            {
                const float d = 0.5f + 0.45f * std::sin (0.7f * (float) b);
                const auto curve = kAllCurves[(b / 3) % 4];
                const float g = distanceCurveGain (curve, d);
                if (b == 0)
                    prev = g;

                const float invN = n > 1 ? 1.0f / (float) (n - 1) : 1.0f;
                for (int i = 0; i < n; ++i)
                    consumer.consumerGain[0][(size_t) i] = prev + ((float) i * invN) * (g - prev);
                if (path.format == OutputFormat::Stereo)   // that path reads only the last sample
                    consumer.consumerGain[0][(size_t) (n - 1)] = g;
                prev = g;

                consumer.place (0, 40.0f, d);
                engine.place (0, 40.0f, d, curve);
                engine.src.distGainPerSample[0] = nullptr;
                consumer.render (false, n);
                engine.render (true, n);
                same = same && identical (consumer, engine, n);
                worst = std::max (worst, worstDifference (consumer, engine, 1.0f, n));
            }
            CAPTURE (worst);
            CHECK (same);
        }

    SECTION ("Simple binaural: the default curve is byte-identical to the flag being off")
    {
        Rig off (kSimple), on (kSimple);
        bool same = true;
        for (int b = 0; b < 40; ++b)
        {
            const float d = 0.5f + 0.7f * std::sin (0.7f * (float) b);   // beyond both ends too
            off.place (0, -170.0f + 8.0f * (float) b, d);
            on.place (0, -170.0f + 8.0f * (float) b, d);
            off.render (false);
            on.render (true);
            same = same && identical (off, on);
        }
        CHECK (same);
    }
}

TEST_CASE ("Distance curves: objects choose independently", "[engine][distance]")
{
    for (const auto& path : kPaths)
    {
        INFO (path.name);
        Rig both (path), first (path), second (path);
        both.place (0, 60.0f, 0.7f, DistanceCurve::InverseSquare);
        both.place (31, -60.0f, 0.7f, DistanceCurve::Linear);
        first.place (0, 60.0f, 0.7f, DistanceCurve::InverseSquare);
        second.place (31, -60.0f, 0.7f, DistanceCurve::Linear);
        for (auto* rig : { &both, &first, &second })
            rig->settle (true);

        for (size_t c = 0; c < first.bank.size(); ++c)
            for (int i = 0; i < kBlock; ++i)
                first.bank[c][(size_t) i] += second.bank[c][(size_t) i];
        CHECK (peak (both) > 0.01f);
        CHECK (worstDifference (both, first) <= 1.0e-6f);
    }
}

TEST_CASE ("Distance curves: a curve switch mid-playback ramps and does not click", "[engine][distance]")
{
    // A constant input makes every sample-to-sample step the gain's own. The HRTF path is covered
    // by the bit-identity with the consumer ramp above.
    for (const auto& path : { kSpeaker, kAmbi, kSimple, kStereo })
    {
        INFO (path.name);
        Rig rig (path);
        rig.place (0, 40.0f, 0.0f, DistanceCurve::Inverse);
        for (int b = 0; b < 20; ++b)
            rig.render (true, kBlock, true);

        // Skip the low-passed LFE channel: it is a filter output, not a gain.
        const int lfe = path.format == OutputFormat::Surround7_1_4
                            ? rig.engine.getBlockLayout().layout.lfeChannelIndex : -1;
        std::vector<float> last;
        for (const auto& ch : rig.bank)
            last.push_back (ch[(size_t) kBlock - 1]);

        rig.src.distanceCurve[0] = DistanceCurve::Linear;   // gain 4 -> 1.23
        rig.render (true, kBlock, true);

        for (int c = 0; c < rig.numCh; ++c)
        {
            if (c == lfe)
                continue;
            const auto& out = rig.bank[(size_t) c];
            const float full = std::abs (out[(size_t) kBlock - 1] - last[(size_t) c]);
            float worst = std::abs (out[0] - last[(size_t) c]);
            for (int i = 1; i < kBlock; ++i)
                worst = std::max (worst, std::abs (out[(size_t) i] - out[(size_t) i - 1]));
            CAPTURE (c, full, worst);
            CHECK (worst <= 1.02f * full / (float) (kBlock - 1) + 2.0e-6f);
        }

        CHECK (peak (rig) > 0.1f);
        rig.render (true, kBlock, true);
        CHECK (std::abs (rig.bank[0][0] / last[0] - 1.2307692f / 4.0f) < 1.0e-4f);
    }
}

TEST_CASE ("Distance curves: engineSelectsHRTF applies the curve on both paths and through the blend",
           "[engine][distance]")
{
    // At a fixed position the whole output, Simple, HRTF and the fade between them, is the unity
    // render times the curve's gain. Distance 0.1875 is where the Simple path's own law is 1.
    for (const bool engineGains : { true, false })
    {
        INFO ("engineComputesGains " << engineGains);
        Rig unity (kSimple), rig (kSimple);
        unity.place (0, 40.0f, 0.1875f);
        rig.place (0, 40.0f, 0.5f, DistanceCurve::InverseSquare);
        rig.src.distGainPerSample[0] = nullptr;
        for (auto* r : { &unity, &rig })
        {
            r->selectsHRTF = true;
            r->engineGains = engineGains;
        }

        unity.settle (false, 10);
        rig.settle (true, 10);

        for (const int profile : { 5, 0 })   // Simple -> HRTF, then back
        {
            INFO ("to profile " << profile);
            for (auto* r : { &unity, &rig })
            {
                r->engine.setHRTFProfile (profile);
                REQUIRE (r->engine.waitForHRTFProfileIdle (30000));
            }

            float worst = 0.0f, level = 0.0f;
            int fadingBlocks = 0;
            for (int b = 0; b < 100; ++b)   // the fade lasts 4096 samples, 64 blocks
            {
                unity.render (false);
                rig.render (true);
                fadingBlocks += rig.engine.isRendererCrossfadeActive() ? 1 : 0;
                worst = std::max (worst, worstDifference (rig, unity, 0.1975309f));
                level = std::max (level, peak (unity));
            }
            CAPTURE (worst, level);
            CHECK (fadingBlocks > 50);
            CHECK (! rig.engine.isRendererCrossfadeActive());
            CHECK (level > 0.1f);
            CHECK (worst <= 2.0e-5f * std::max (1.0f, level));   // FFT rounding, as above
        }
    }
}

TEST_CASE ("Distance curves: gain arrays the consumer supplies are used as they are", "[engine][distance]")
{
    for (const auto& path : { kSimple, kStereo })
    {
        INFO (path.name);
        Rig off (path), on (path);
        for (auto* r : { &off, &on })
        {
            r->place (0, 40.0f, 0.9f, DistanceCurve::InverseSquare);
            r->src.numSamples = kBlock;
            std::fill (r->mono.begin(), r->mono.end(), 0.5f);
            auto ctx = r->context (r == &on);
            ctx.engineComputesGains = false;
            ctx.objGains[0].leftGain = ctx.objGainL[0] = 0.8f;
            ctx.objGains[0].rightGain = ctx.objGainR[0] = 0.3f;
            for (int b = 0; b < 3; ++b)
                r->engine.renderBlock (r->src, ctx, r->ptrs.data(), r->numCh);
        }
        CHECK (peak (off) > 0.1f);
        CHECK (identical (off, on));
    }
}

TEST_CASE ("Distance curves: starting points and bad input", "[engine][distance]")
{
    SECTION ("the first block after prepare(), or after a block without the flag")
    {
        // Distance 0.5 -> 0 on the default curve is a gain of 0.444 -> 4. The three paths with a
        // per-sample distance gain start at 4; the two whose gain arrays carry the distance ramp
        // from the last gains they rendered, across prepare() too.
        for (const auto& path : kPaths)
            for (const bool afterPrepare : { true, false })
            {
                INFO (path.name << (afterPrepare ? ", after prepare()" : ", after a flag-off block"));
                Rig rig (path), consumer (path);   // consumer: flag off, gain supplied (HRTF only)
                for (auto* r : { &rig, &consumer })
                    r->place (0, 0.0f, 0.5f);

                auto& supplied = consumer.consumerGain[0];
                std::fill (supplied.begin(), supplied.end(), distanceAttenuation (0.5f));
                for (int b = 0; b < 20; ++b)
                {
                    rig.render (true, kBlock, true);
                    consumer.render (false, kBlock, true);
                }

                if (afterPrepare)
                {
                    for (auto* r : { &rig, &consumer })
                    {
                        r->engine.prepare (kRate, kBlock);
                        REQUIRE (r->engine.waitForHRTFProfileIdle (30000));
                    }
                }
                else
                {
                    std::fill (supplied.begin(), supplied.end(), 1.0f);
                    rig.render (false, kBlock, true);   // its consumer gain is 1
                    consumer.render (false, kBlock, true);
                }

                const auto before = rig.bank;
                std::fill (supplied.begin(), supplied.end(), 4.0f);
                rig.src.objects[0].distance = consumer.src.objects[0].distance = 0.0f;
                rig.render (true, kBlock, true);
                consumer.render (false, kBlock, true);
                REQUIRE (peak (rig) > 0.0f);

                if (path.hrtf)
                {
                    // The convolver hides the gain itself: compare with a constant supplied 4.
                    CHECK (identical (rig, consumer));
                    continue;
                }

                const auto first = rig.bank;
                rig.render (true, kBlock, true);   // settled at the new gain
                const int lfe = path.format == OutputFormat::Surround7_1_4
                                    ? rig.engine.getBlockLayout().layout.lfeChannelIndex : -1;
                for (int c = 0; c < rig.numCh; ++c)
                {
                    if (c == lfe)
                        continue;
                    const float settled = rig.bank[(size_t) c][0];
                    const float start = path.gainArraysCarryDistance
                                            ? before[(size_t) c][(size_t) kBlock - 1] : settled;
                    CAPTURE (c, start, settled);
                    CHECK (std::abs (first[(size_t) c][0] - start) < 2.0e-6f);
                    CHECK (std::abs (first[(size_t) c][(size_t) kBlock - 1] - settled) < 2.0e-6f);
                    if (path.gainArraysCarryDistance)
                        CHECK (settled > 3.0f * start);
                }
            }
    }

    SECTION ("the fade-in block of a click-free format switch starts at its own gain (SC-20)")
    {
        Rig rig (kAmbi);
        rig.place (0, 0.0f, 0.0f, DistanceCurve::Exponential);
        auto ctx = rig.context (true);
        ctx.engineFadesFormatSwitch = true;
        const auto step = [&] { rig.engine.renderBlock (rig.src, ctx, rig.ptrs.data(), rig.numCh); };
        rig.render (true, kBlock, true);   // fills the constant input
        rig.engine.setOutputFormat (OutputFormat::AmbisonicsSOA);
        step();                            // fade-out block
        CHECK (rig.bank[0][(size_t) kBlock - 1] == 0.0f);
        rig.src.objects[0].distance = 0.5f;
        step();                            // fade-in block: only the 0 -> 1 fade is left in W
        float worst = 0.0f;
        for (int i = 0; i < kBlock; ++i)
            worst = std::max (worst, std::abs (rig.bank[0][(size_t) i]
                                               - 0.4204482f * (float) i / (float) (kBlock - 1)));
        CHECK (worst < 1.0e-6f);
    }

    SECTION ("a non-finite distance holds the last good gain")
    {
        Rig rig (kSpeaker);
        rig.place (0, 30.0f, 0.5f, DistanceCurve::InverseSquare);
        rig.settle (true);
        const auto before = rig.bank;
        const float level = peak (rig);
        rig.src.objects[0].distance = std::nanf ("");
        rig.clock -= kBlock;   // the same input again
        rig.render (true);
        CHECK (peak (rig) == level);
        CHECK (rig.bank[0] == before[0]);
    }
}

TEST_CASE ("Realtime: engine-computed distance curves allocate and lock nothing on any path",
           "[rt][rt-alloc][rt-lock][distance]")
{
    requireRealtimeTrapCanary();

    // libmysofa printf()s on every HRIR lookup in a Debug tree (see RealtimeSafetyTests.cpp), so
    // the HRTF path's counts are checked in Release only.
#if JUCE_DEBUG
    constexpr bool lookupTraces = true;
#else
    constexpr bool lookupTraces = false;
#endif

    for (const auto& path : kPaths)
        for (const int n : { kBlock, 4 * kBlock })   // the second is longer than prepared
        {
            INFO (path.name << ", block of " << n);
            Rig rig (path);
            for (int t = 0; t < MAX_SOURCES; ++t)
                rig.place (t, 0.0f, 0.5f);

            resetRealtimeCounts();
            bool finite = true;
            for (int b = 0; b < 60; ++b)
            {
                for (int t = 0; t < MAX_SOURCES; ++t)
                {
                    rig.src.objects[t].azimuthDeg = -165.0f + 10.0f * (float) t + 2.0f * (float) (b % 5);
                    rig.src.objects[t].distance = 0.5f + 0.5f * std::sin (0.3f * (float) (b + t));
                    rig.src.distanceCurve[t] = kAllCurves[(b + t) % 4];
                    rig.src.distGainPerSample[t] = nullptr;
                }
                const auto ctx = rig.context (true);
                rig.src.numSamples = n;
                for (int i = 0; i < n; ++i)
                    rig.mono[(size_t) i] = 0.1f * std::sin (0.2f * (float) i);

                {
                    const ScopedRealtimeTrap trap;
                    rig.engine.renderBlock (rig.src, ctx, rig.ptrs.data(), rig.numCh);
                }
                finite = finite && std::isfinite (peak (rig, n));
            }

            const RealtimeCounts counts = realtimeCounts();
            CAPTURE (counts.allocs, counts.frees, counts.locks);
            if (! (path.hrtf && lookupTraces))
            {
                CHECK (counts.allocs == 0);
                CHECK (counts.frees == 0);
                CHECK (counts.locks == 0);
            }
            CHECK (finite);
            CHECK (peak (rig, n) > 0.0f);
        }
}
