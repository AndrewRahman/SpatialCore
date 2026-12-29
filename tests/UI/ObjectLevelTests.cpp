// What the map draws for per-object levels (UI-04, SpatialCore#7). The meter itself is tested in
// tests/Core/ObjectLevelMeterTests.cpp.

#include <catch2/catch_test_macros.hpp>

#include "UITestSupport.h"
#include <SpatialCore/Core/ObjectLevelMeter.h>
#include <SpatialCore/UI/SpatialMapComponent.h>

#include <cmath>

using namespace spatialcore;
using namespace spatialcore::test;

namespace
{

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

TEST_CASE ("Map levels: a silent meter draws the same pixels as no meter", "[ui][map][pixels][levels]")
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
}

TEST_CASE ("Map levels: the level never paints under the object's own dot", "[ui][map][pixels][levels]")
{
    ObjectLevelMeter loud;
    loud.setLevel (0, 1.0f);

    // Below ear level the fill is transparent and the number is in the object's colour.
    for (float elevation : { 60.0f, 0.0f, -30.0f, -90.0f })
        for (int selected : { -1, 0 })
        {
            SpatialMapComponent map (1);
            map.setSize (400, 400);
            map.setObjectState (0, 90.0f, elevation, 0.6f, true);
            map.setSelectedObject (selected);
            const auto plain = renderToImage (map);
            map.setLevelMeter (&loud);
            const auto metered = renderToImage (map);

            const float z = std::sin (juce::degreesToRadians (elevation));
            const float radius = ((selected == 0 ? 18.0f : 14.0f) + (z >= 0.0f ? 5.0f : 3.0f) * z) * 0.5f;
            const auto centre = map.getObjectScreenPos (0).roundToInt();
            int changed = 0;
            for (int y = -12; y <= 12; ++y)
                for (int x = -12; x <= 12; ++x)
                    if (std::hypot ((float) x, (float) y) <= radius - 1.0f)
                        changed += plain.getPixelAt (centre.x + x, centre.y + y)
                                           != metered.getPixelAt (centre.x + x, centre.y + y) ? 1 : 0;
            CAPTURE (elevation, selected, radius);
            CHECK (changed == 0);
            CHECK (differingPixels (plain, metered) > 200);
        }
}

TEST_CASE ("Map levels: a loud object at the outer ring stays inside a 480 px map", "[ui][map][pixels][levels]")
{
    ObjectLevelMeter loud, quiet;
    loud.setLevel (0, 1.0f);
    quiet.setLevel (0, 0.003f);

    for (float azimuth : { 0.0f, 90.0f, 180.0f, -90.0f })
        for (int selected : { -1, 0 })
        {
            SpatialMapComponent map (1);
            map.setSize (480, 480);
            map.setObjectState (0, azimuth, 90.0f, 1.0f, true);
            map.setSelectedObject (selected);
            const auto plain = renderToImage (map);
            map.setLevelMeter (&quiet);
            const auto quietImage = renderToImage (map);
            map.setLevelMeter (&loud);
            const auto loudImage = renderToImage (map);

            // The outermost pixels are untouched, so the ring is whole.
            juce::Rectangle<int> painted;
            for (int y = 0; y < 480; ++y)
                for (int x = 0; x < 480; ++x)
                    if (plain.getPixelAt (x, y) != loudImage.getPixelAt (x, y))
                        painted = painted.isEmpty() ? juce::Rectangle<int> (x, y, 1, 1)
                                                    : painted.getUnion ({ x, y, 1, 1 });
            CAPTURE (azimuth, selected, painted.toString());
            CHECK (juce::Rectangle<int> (1, 1, 478, 478).contains (painted));
            CHECK (std::abs (painted.getWidth() - painted.getHeight()) <= 1);
            CHECK (painted.getWidth() >= 38);

            // There is still room to tell loud from quiet.
            CHECK (differingPixels (plain, loudImage) > differingPixels (plain, quietImage));
        }
}

TEST_CASE ("Map levels: a cardinal letter stays on top of a loud ring", "[ui][map][pixels][levels]")
{
    ObjectLevelMeter loud;
    loud.setLevel (0, 1.0f);
    SpatialMapComponent map (1);
    map.setSize (480, 480);
    map.setObjectState (0, 90.0f, 0.0f, 1.0f, true);
    const auto plain = renderToImage (map);
    map.setLevelMeter (&loud);
    const auto metered = renderToImage (map);

    // The brightest pixel of the "L", left of the dot (whose left edge is at x = 17).
    juce::Point<int> letter;
    for (int y = 232; y < 248; ++y)
        for (int x = 2; x < 16; ++x)
            if (rgbSum (plain.getPixelAt (x, y)) > rgbSum (plain.getPixelAt (letter.x, letter.y)))
                letter = { x, y };
    const auto before = plain.getPixelAt (letter.x, letter.y), after = metered.getPixelAt (letter.x, letter.y);
    CAPTURE (letter.toString(), before.toDisplayString (true), after.toDisplayString (true));
    CHECK (rgbSum (before) > 150);
    CHECK (maxChannelDiff (before, after) <= 40);
}
