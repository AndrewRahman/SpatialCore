// Object colours and the object panel at MAX_SOURCES objects (SC-21, SpatialCore#31).

#include <catch2/catch_test_macros.hpp>

#include "UITestSupport.h"
#include <SpatialCore/UI/ObjectPalette.h>
#include <SpatialCore/UI/ObjectPanel.h>

#include <cmath>
#include <memory>
#include <set>

using namespace spatialcore;
using namespace spatialcore::test;

namespace
{

struct Lab { double L, a, b; };

double linear (juce::uint8 v)
{
    const double c = v / 255.0;
    return c <= 0.04045 ? c / 12.92 : std::pow ((c + 0.055) / 1.055, 2.4);
}

// OKLab (Ottosson 2020): Euclidean distance approximates perceived colour difference.
Lab toOkLab (juce::Colour c)
{
    const double r = linear (c.getRed()), g = linear (c.getGreen()), b = linear (c.getBlue());
    const double l = std::cbrt (0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
    const double m = std::cbrt (0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
    const double s = std::cbrt (0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    return { 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
             1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
             0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s };
}

double distance (juce::Colour x, juce::Colour y)
{
    const Lab a = toOkLab (x), b = toOkLab (y);
    return std::sqrt ((a.L - b.L) * (a.L - b.L) + (a.a - b.a) * (a.a - b.a) + (a.b - b.b) * (a.b - b.b));
}

// WCAG contrast ratio.
double contrast (juce::Colour x, juce::Colour y)
{
    auto lum = [] (juce::Colour c)
    { return 0.2126 * linear (c.getRed()) + 0.7152 * linear (c.getGreen()) + 0.0722 * linear (c.getBlue()); };
    const double a = lum (x) + 0.05, b = lum (y) + 0.05;
    return a > b ? a / b : b / a;
}

// Every object enabled on two rings, far enough apart that no dot covers another.
void placeAll (SpatialMapComponent& map)
{
    for (int i = 0; i < map.getNumObjects(); ++i)
        map.setObjectState (i, wrapAzimuth ((float) i * 22.5f + (i >= 16 ? 11.25f : 0.0f)), 0.0f,
                            i < 16 ? 0.95f : 0.6f, true);
}

} // namespace

TEST_CASE ("Palette: the first 12 colours never change", "[ui][palette]")
{
    const juce::uint32 original[] = { 0xffED5E5E, 0xffEDA65E, 0xffACD435, 0xff3BCE6C, 0xff3CDDA7, 0xff52E0E0,
                                      0xff4DB3E6, 0xff6390E9, 0xff6767E4, 0xffA667E4, 0xffE467E4, 0xffE963A6 };
    for (int i = 0; i < 12; ++i)
    {
        CAPTURE (i);
        CHECK (getObjectColour (i).getARGB() == original[i]);
    }
}

TEST_CASE ("Palette: every object slot has its own opaque, distinguishable colour", "[ui][palette]")
{
    std::set<juce::uint32> seen;
    for (int i = 0; i < MAX_SOURCES; ++i)
    {
        const auto c = getObjectColour (i);
        CAPTURE (i, c.toDisplayString (true));
        CHECK (c.isOpaque());
        CHECK (seen.insert (c.getARGB()).second);

        // The map's void, and the dark number drawn on an object at or above ear level.
        CHECK (contrast (c, juce::Colour (0xff010204)) >= 4.5);
        CHECK (contrast (c, juce::Colour (0xff161820)) >= 3.9);

        // Colours 13 and up are further from everything than the closest original pair (0.075).
        if (i >= 12)
            for (int j = 0; j < i; ++j)
            {
                CAPTURE (j);
                CHECK (distance (c, getObjectColour (j)) >= 0.10);
            }
    }
}

TEST_CASE ("Palette: the map's colour array is the palette, and an index wraps", "[ui][palette]")
{
    for (int i = 0; i < MAX_SOURCES; ++i)
    {
        CAPTURE (i);
        CHECK (SpatialMapComponent::objectColours[i] == getObjectColour (i));
    }
    CHECK (getObjectColour (MAX_SOURCES) == getObjectColour (0));
    CHECK (getObjectColour (-1) == getObjectColour (MAX_SOURCES - 1));
}

TEST_CASE ("Map: all 32 objects are drawn in their own colour", "[ui][map][pixels][palette]")
{
    SpatialMapComponent map (MAX_SOURCES);
    map.setSize (600, 600);
    placeAll (map);

    const auto image = renderToImage (map);
    for (int i = 0; i < MAX_SOURCES; ++i)
    {
        // The dot is 14 px wide: 5 px left of centre is inside it, and outside the number for
        // one digit; for two digits the row 5 px above centre is clear of the glyphs.
        const auto p = map.getObjectScreenPos (i);
        const auto px = image.getPixelAt (juce::roundToInt (p.x), juce::roundToInt (p.y) - 5);
        CAPTURE (i, px.toDisplayString (true), getObjectColour (i).toDisplayString (true));
        CHECK (maxChannelDiff (px, getObjectColour (i)) <= 8);
    }
}

TEST_CASE ("ObjectPanel: 12 tabs keep the single-row layout", "[ui][panel]")
{
    SMLLookAndFeel laf;
    ObjectPanel panel (laf, 12);
    panel.setSize (800, 120);

    CHECK (panel.getNumTabRows (800) == 1);
    CHECK (panel.getTabAreaHeight (800) == 22);

    // The original formula: 3 px gaps, and the remainder spread one pixel at a time.
    const int base = (800 - 33) / 12, rem = (800 - 33) % 12;
    int x = 0;
    for (int i = 0; i < 12; ++i)
    {
        const int w = base + (i < rem ? 1 : 0);
        CAPTURE (i);
        CHECK (panel.getObjectButton (i).getBounds() == juce::Rectangle<int> (x, 0, w, 22));
        x += w + 3;
    }
    CHECK (panel.getAzimuthLabel().getY() == 30);
}

TEST_CASE ("ObjectPanel: 32 tabs stay readable, inside the panel and apart", "[ui][panel]")
{
    SMLLookAndFeel laf;
    ObjectPanel panel (laf, MAX_SOURCES);

    // The width a two-digit label needs: JUCE insets button text by up to 7 px a side.
    const auto font = laf.getTextButtonFont (panel.getObjectButton (31), 22);
    juce::GlyphArrangement glyphs;
    glyphs.addLineOfText (font, "32", 0.0f, 0.0f);
    const float needed = glyphs.getBoundingBox (0, -1, false).getWidth() + 14.0f;
    CAPTURE (needed);
    CHECK ((float) ObjectPanel::kMinTabWidth >= needed);

    for (int width : { 500, 640, 820, 1200 })
    {
        const int tabs = panel.getTabAreaHeight (width);
        panel.setSize (width, tabs + 90);
        CAPTURE (width, tabs, panel.getNumTabRows (width));

        for (int i = 0; i < MAX_SOURCES; ++i)
        {
            const auto b = panel.getObjectButton (i).getBounds();
            CAPTURE (i, b.toString());
            CHECK (b.getWidth() >= ObjectPanel::kMinTabWidth);
            CHECK (b.getHeight() == 22);
            CHECK (juce::Rectangle<int> (0, 0, width, tabs).contains (b));
            for (int j = 0; j < i; ++j)
                CHECK_FALSE (b.intersects (panel.getObjectButton (j).getBounds()));
        }
        CHECK (panel.getAzimuthLabel().getY() == tabs + 8);
    }
}

TEST_CASE ("ObjectPanel: 32 tabs take their object's colour", "[ui][panel][palette]")
{
    SMLLookAndFeel laf;
    ObjectPanel panel (laf, MAX_SOURCES);
    panel.isObjectEnabled = [] (int) { return true; };
    panel.setSelectedObject (0);
    panel.updateButtonColours();

    for (int i = 1; i < MAX_SOURCES; ++i)
    {
        CAPTURE (i);
        CHECK (panel.getObjectButton (i).findColour (juce::TextButton::textColourOffId) == getObjectColour (i));
    }

    panel.setSelectedObject (MAX_SOURCES - 1);
    CHECK (panel.getSelectedObject() == MAX_SOURCES - 1);
    CHECK (panel.getObjectButton (MAX_SOURCES - 1).getToggleState());
}
