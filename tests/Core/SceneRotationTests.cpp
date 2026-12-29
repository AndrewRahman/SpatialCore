// Scene rotation maths (UI-03, SpatialCore#6). The knob that drives it is tested in
// tests/UI/RotateAllTests.cpp.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <SpatialCore/Core/SceneRotation.h>
#include <juce_core/juce_core.h>

#include <array>
#include <cmath>

using namespace spatialcore;

namespace
{

struct Vec { double x, y, z; };

Vec cartesian (const ObjectState& s)
{
    const double az = juce::degreesToRadians ((double) s.azimuthDeg);
    const double el = juce::degreesToRadians ((double) s.elevationDeg);
    return { std::sin (az) * std::cos (el) * s.distance, std::cos (az) * std::cos (el) * s.distance,
             std::sin (el) * s.distance };
}

double separation (const ObjectState& a, const ObjectState& b)
{
    const Vec p = cartesian (a), q = cartesian (b);
    return std::sqrt ((p.x - q.x) * (p.x - q.x) + (p.y - q.y) * (p.y - q.y) + (p.z - q.z) * (p.z - q.z));
}

std::array<ObjectState, MAX_SOURCES> scatteredScene()
{
    std::array<ObjectState, MAX_SOURCES> scene;
    for (int i = 0; i < MAX_SOURCES; ++i)
        scene[(size_t) i] = { wrapAzimuth ((float) i * 47.0f), (float) (i * 13 % 120) - 60.0f,
                              0.2f + 0.8f * (float) (i % 7) / 7.0f, i % 3 != 0 };
    return scene;
}

float azimuthError (float a, float b) { return std::abs (wrapAzimuth (a - b)); }

} // namespace

TEST_CASE ("Rotation: azimuth wraps at the back", "[rotate]")
{
    CHECK (rotateAzimuth (0.0f, 90.0f) == 90.0f);
    CHECK (rotateAzimuth (170.0f, 20.0f) == -170.0f);
    CHECK (rotateAzimuth (-170.0f, -20.0f) == 170.0f);
    CHECK (rotateAzimuth (135.0f, 180.0f) == -45.0f);
    CHECK (rotateAzimuth (30.0f, 360.0f) == 30.0f);
    CHECK (rotateAzimuth (30.0f, -720.0f) == 30.0f);
    CHECK (std::isnan (rotateAzimuth (std::nanf (""), 10.0f)));

    for (float az = -180.0f; az <= 180.0f; az += 7.5f)
        for (float turn = -360.0f; turn <= 360.0f; turn += 11.25f)
        {
            const float r = rotateAzimuth (az, turn);
            CAPTURE (az, turn, r);
            CHECK (r >= -180.0f);
            CHECK (r <= 180.0f);
            CHECK (azimuthError (rotateAzimuth (r, -turn), az) < 1.0e-3f);
        }
}

TEST_CASE ("Rotation: the distance between every two objects is preserved", "[rotate]")
{
    const auto before = scatteredScene();
    SceneRotationGesture gesture;
    for (int i = 0; i < MAX_SOURCES; ++i)
        gesture.capture (i, before[(size_t) i].azimuthDeg);

    for (float turn : { 33.3f, 90.0f, -179.0f, 180.0f })
    {
        auto after = before;
        for (int i = 0; i < MAX_SOURCES; ++i)
            after[(size_t) i].azimuthDeg = gesture.getAzimuth (i, turn);

        for (int i = 0; i < MAX_SOURCES; ++i)
            for (int j = 0; j < i; ++j)
            {
                CAPTURE (turn, i, j);
                CHECK (separation (after[(size_t) i], after[(size_t) j])
                       == Catch::Approx (separation (before[(size_t) i], before[(size_t) j])).margin (1.0e-5));
            }
    }

    // Out-of-range slots are harmless.
    gesture.capture (-1, 5.0f);
    gesture.capture (MAX_SOURCES, 5.0f);
    CHECK (gesture.getAzimuth (MAX_SOURCES, 10.0f) == 0.0f);
    gesture.clear();
    CHECK (gesture.getAzimuth (3, 10.0f) == 10.0f);
}
