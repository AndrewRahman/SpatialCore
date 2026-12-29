// Rotate-all (UI-03, SpatialCore#6): the rotation maths, and the knob that reports it.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "UITestSupport.h"
#include <SpatialCore/Core/SceneRotation.h>
#include <SpatialCore/UI/RotateAllControl.h>

#include <array>
#include <cmath>
#include <vector>

using namespace spatialcore;
using namespace spatialcore::test;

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

// What a plugin writes: its own positions, stored the way a host parameter with a 1 degree step
// stores them, driven by the control.
struct Consumer : RotateAllControl::Listener
{
    Consumer (RotateAllControl& c, float parameterStep) : control (c), step (parameterStep), scene (scatteredScene())
    {
        control.addListener (this);
        control.onDragStarted = [this]
        {
            ++started;
            for (int i = 0; i < MAX_SOURCES; ++i)
                gesture.capture (i, scene[(size_t) i].azimuthDeg);
        };
        control.onDragEnded = [this] { ++ended; };
    }

    ~Consumer() override { control.removeListener (this); }

    void sceneRotationChanged (float rotationDeg) override
    {
        ++changes;
        CHECK (started == ended + 1);   // always inside a gesture
        for (int i = 0; i < MAX_SOURCES; ++i)
        {
            const float az = gesture.getAzimuth (i, rotationDeg);
            scene[(size_t) i].azimuthDeg = step > 0.0f ? std::round (az / step) * step : az;
        }
    }

    RotateAllControl& control;
    float step;
    std::array<ObjectState, MAX_SOURCES> scene;
    SceneRotationGesture gesture;
    int started = 0, ended = 0, changes = 0;
};

float azimuthError (float a, float b) { return std::abs (wrapAzimuth (a - b)); }

} // namespace

TEST_CASE ("Rotation: azimuth wraps at the back", "[ui][rotate]")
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

TEST_CASE ("Rotation: the distance between every two objects is preserved", "[ui][rotate]")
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

TEST_CASE ("RotateAllControl: a drag turns the consumer's whole scene and nothing else", "[ui][rotate]")
{
    SMLLookAndFeel laf;
    RotateAllControl control (laf);
    Consumer consumer (control, 0.0f);
    const auto before = consumer.scene;

    {
        const juce::Slider::ScopedDragNotification drag (control.getKnob());
        for (int deg = 1; deg <= 100; ++deg)
            control.getKnob().setValue (deg, juce::sendNotificationSync);
    }

    CHECK (consumer.started == 1);
    CHECK (consumer.ended == 1);
    CHECK (consumer.changes == 100);
    CHECK (control.getRotation() == 100.0f);
    for (int i = 0; i < MAX_SOURCES; ++i)
    {
        const auto& a = consumer.scene[(size_t) i];
        const auto& b = before[(size_t) i];
        CAPTURE (i);
        CHECK (azimuthError (a.azimuthDeg, b.azimuthDeg + 100.0f) < 1.0e-3f);
        CHECK (a.elevationDeg == b.elevationDeg);
        CHECK (a.distance == b.distance);
        CHECK (a.enabled == b.enabled);
    }

    // A second gesture is relative to where the scene is now, not to the knob's 0.
    {
        const juce::Slider::ScopedDragNotification drag (control.getKnob());
        control.getKnob().setValue (-170.0, juce::sendNotificationSync);
    }
    for (int i = 0; i < MAX_SOURCES; ++i)
        CHECK (azimuthError (consumer.scene[(size_t) i].azimuthDeg, before[(size_t) i].azimuthDeg - 170.0f) < 1.0e-3f);
}

TEST_CASE ("RotateAllControl: rounded parameters do not drift apart during a drag", "[ui][rotate]")
{
    SMLLookAndFeel laf;
    RotateAllControl control (laf);
    Consumer consumer (control, 1.0f);   // the host keeps whole degrees
    const auto before = consumer.scene;

    const juce::Slider::ScopedDragNotification drag (control.getKnob());
    for (int tenth = 1; tenth <= 900; ++tenth)
        control.getKnob().setValue (tenth * 0.1, juce::sendNotificationSync);

    for (int i = 0; i < MAX_SOURCES; ++i)
    {
        CAPTURE (i);
        CHECK (azimuthError (consumer.scene[(size_t) i].azimuthDeg, before[(size_t) i].azimuthDeg + 90.0f) < 0.01f);
    }
}

TEST_CASE ("RotateAllControl: gestures stay balanced", "[ui][rotate]")
{
    SMLLookAndFeel laf;
    RotateAllControl control (laf);
    Consumer consumer (control, 0.0f);
    const auto before = consumer.scene;

    SECTION ("a change with no gesture gets its own")
    {
        control.getKnob().setValue (45.0, juce::sendNotificationSync);
        control.getKnob().setValue (90.0, juce::sendNotificationSync);
        CHECK (consumer.started == 2);
        CHECK (consumer.ended == 2);
        CHECK (azimuthError (consumer.scene[1].azimuthDeg, before[1].azimuthDeg + 90.0f) < 1.0e-3f);
    }

    SECTION ("nested gestures (a double-click) report once")
    {
        {
            const juce::Slider::ScopedDragNotification outer (control.getKnob());
            control.getKnob().setValue (45.0, juce::sendNotificationSync);
            const juce::Slider::ScopedDragNotification inner (control.getKnob());
            control.getKnob().setValue (0.0, juce::sendNotificationSync);
        }
        CHECK (consumer.started == 1);
        CHECK (consumer.ended == 1);
        CHECK (azimuthError (consumer.scene[1].azimuthDeg, before[1].azimuthDeg) < 1.0e-3f);
    }

    SECTION ("setRotation moves no object and reports nothing")
    {
        control.setRotation (60.0f);
        CHECK (control.getRotation() == 60.0f);
        CHECK (consumer.started == 0);
        CHECK (consumer.changes == 0);

        // The next change is measured from the value that was set.
        control.getKnob().setValue (70.0, juce::sendNotificationSync);
        CHECK (azimuthError (consumer.scene[1].azimuthDeg, before[1].azimuthDeg + 10.0f) < 1.0e-3f);
    }
}

TEST_CASE ("RotateAllControl: a real mouse drag reports, clockwise is clockwise on the map", "[ui][rotate]")
{
    SMLLookAndFeel laf;
    RotateAllControl control (laf);
    Consumer consumer (control, 0.0f);
    const auto before = consumer.scene;

    auto& knob = control.getKnob();
    const juce::Point<float> from { 38.0f, 23.0f }, to { 78.0f, 23.0f };   // 40 px to the right
    knob.mouseDown (makeMouseEvent (knob, from, from, false));
    knob.mouseDrag (makeMouseEvent (knob, to, from, true));
    knob.mouseUp (makeMouseEvent (knob, to, from, true));

    const float turned = control.getRotation();
    CAPTURE (turned);
    CHECK (turned < -5.0f);   // to the right: clockwise, so azimuth decreases
    CHECK (consumer.started == 1);
    CHECK (consumer.ended == 1);
    CHECK (consumer.changes >= 1);
    for (int i = 0; i < MAX_SOURCES; ++i)
        CHECK (azimuthError (consumer.scene[(size_t) i].azimuthDeg, before[(size_t) i].azimuthDeg + turned) < 1.0e-3f);
}
