#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <SpatialCore/Core/DistanceCurves.h>
#include <SpatialCore/Core/SpatialMath.h>
#include <cmath>
#include <cstring>
#include <limits>

using namespace spatialcore;
using Catch::Matchers::WithinAbs;

// DIST-01 (SpatialCore#4): the four distance attenuation curves as pure functions.

namespace
{
    constexpr DistanceCurve kAll[] = { DistanceCurve::Inverse, DistanceCurve::InverseSquare,
                                       DistanceCurve::Linear, DistanceCurve::Exponential };

    bool sameBits (float a, float b) { return std::memcmp (&a, &b, sizeof (float)) == 0; }
}

TEST_CASE ("Distance curves: the persisted values are frozen", "[distance][curves]")
{
    CHECK (static_cast<int> (DistanceCurve::Inverse) == 0);
    CHECK (static_cast<int> (DistanceCurve::InverseSquare) == 1);
    CHECK (static_cast<int> (DistanceCurve::Linear) == 2);
    CHECK (static_cast<int> (DistanceCurve::Exponential) == 3);
    CHECK (kNumDistanceCurves == 4);
    CHECK (DistanceCurve {} == DistanceCurve::Inverse);
}

TEST_CASE ("Distance curves: known values", "[distance][curves]")
{
    struct Row { DistanceCurve curve; float at0, atHalf, at1; };
    const Row rows[] = {
        { DistanceCurve::Inverse,       4.0f,       0.4444444f, 0.2352941f },
        { DistanceCurve::InverseSquare, 4.0f,       0.1975309f, 0.0553633f },
        { DistanceCurve::Linear,        1.2307692f, 0.6153846f, 0.0f },
        { DistanceCurve::Exponential,   1.6817928f, 0.4204482f, 0.1051121f },
    };

    for (const auto& row : rows)
    {
        CAPTURE (static_cast<int> (row.curve));
        CHECK_THAT (distanceCurveGain (row.curve, 0.0f), WithinAbs (row.at0, 1e-6));
        CHECK_THAT (distanceCurveGain (row.curve, 0.5f), WithinAbs (row.atHalf, 1e-6));
        CHECK_THAT (distanceCurveGain (row.curve, 1.0f), WithinAbs (row.at1, 1e-6));
        CHECK (distanceCurveGain (row.curve, kDistanceCurveReference) == 1.0f);
    }

    CHECK (distanceCurveGain (DistanceCurve::Linear, 1.0f) == 0.0f);
    CHECK (distanceCurveGain (DistanceCurve::Linear, 5.0f) == 0.0f);
}

TEST_CASE ("Distance curves: Inverse is distanceAttenuation bit for bit", "[distance][curves]")
{
    int mismatches = 0;
    for (int i = -2000000; i <= 8000000; ++i)
    {
        const float d = static_cast<float> (i) * 1.0e-6f;
        if (! sameBits (distanceCurveGain (DistanceCurve::Inverse, d), distanceAttenuation (d)))
            ++mismatches;
    }
    for (float d : { 1.0e10f, 3.0e38f, -1.0e10f, -3.0e38f, 1.0e-40f, -0.0f })
        if (! sameBits (distanceCurveGain (DistanceCurve::Inverse, d), distanceAttenuation (d)))
            ++mismatches;
    CHECK (mismatches == 0);
}

TEST_CASE ("Distance curves: never rising, no step, finite and bounded over the whole range", "[distance][curves]")
{
    constexpr float step = 1.0e-5f;
    for (const auto curve : kAll)
    {
        CAPTURE (static_cast<int> (curve));
        float prev = distanceCurveGain (curve, -1.0f);
        float worstRise = 0.0f, worstStep = 0.0f;
        bool bounded = true;

        for (int i = -99999; i <= 300000; ++i)
        {
            const float d = static_cast<float> (i) * step;
            const float g = distanceCurveGain (curve, d);
            bounded = bounded && std::isfinite (g) && g >= 0.0f && g <= 10.0f;
            worstRise = std::max (worstRise, g - prev);
            // On the map: the steepest slope is Inverse at distance 0, 4 / r^2 = 64 per unit.
            if (i > 0)
                worstStep = std::max (worstStep, std::abs (g - prev));
            prev = g;
        }

        CHECK (bounded);
        CHECK (worstRise <= 0.0f);
        CHECK (worstStep <= 70.0f * step);
    }
}

TEST_CASE ("Distance curves: non-finite distances are silent, unknown curves are Inverse", "[distance][curves]")
{
    const float inf = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();

    for (const auto curve : kAll)
    {
        CAPTURE (static_cast<int> (curve));
        CHECK (distanceCurveGain (curve, nan) == 0.0f);
        CHECK (distanceCurveGain (curve, inf) == 0.0f);
        CHECK (distanceCurveGain (curve, -inf) == 0.0f);
        for (float d : { 3.0e38f, -3.0e38f, -0.0625f, -5.0f })
        {
            const float g = distanceCurveGain (curve, d);
            CHECK (std::isfinite (g));
            CHECK (g >= 0.0f);
        }
    }

    for (int bad : { -1, 4, 9999 })
        CHECK (distanceCurveGain (static_cast<DistanceCurve> (bad), 0.5f) == distanceAttenuation (0.5f));
}
