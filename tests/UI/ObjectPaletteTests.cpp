// Object colours and the object panel at MAX_SOURCES objects (SC-21, SpatialCore#31).

#include <catch2/catch_test_macros.hpp>

#include "UITestSupport.h"
#include <SpatialCore/UI/ObjectPalette.h>
#include <SpatialCore/UI/ObjectPanel.h>

#include <iterator>
#include <set>

using namespace spatialcore;
using namespace spatialcore::test;

namespace
{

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

// SC-21: the literals are the contract, so all 32 are written out here a second time.
TEST_CASE ("Palette: all 32 colours are the SC-21 literals, opaque and distinct", "[ui][palette]")
{
    const juce::uint32 contract[] = {
        0xffED5E5E, 0xffEDA65E, 0xffACD435, 0xff3BCE6C, 0xff3CDDA7, 0xff52E0E0,
        0xff4DB3E6, 0xff6390E9, 0xff6767E4, 0xffA667E4, 0xffE467E4, 0xffE963A6,
        0xffA64242, 0xffA67442, 0xff789425, 0xff29904C, 0xff2A9B75, 0xff399D9D,
        0xff367DA1, 0xff4565A3, 0xff4848A0, 0xff7448A0, 0xffA048A0, 0xffA34574,
        0xffEDADAD, 0xffEDCDAD, 0xffC2D48C, 0xff8CCEA2, 0xff95DDC5, 0xffA0E0E0,
        0xffA1CFE6, 0xffADC1E9,
    };
    static_assert (std::size (contract) == (size_t) MAX_SOURCES);

    std::set<juce::uint32> seen;
    for (int i = 0; i < MAX_SOURCES; ++i)
    {
        CAPTURE (i);
        CHECK (kObjectPaletteArgb[(size_t) i] == contract[i]);
        CHECK (getObjectColour (i).getARGB() == contract[i]);
        CHECK (SpatialMapComponent::objectColours[i].getARGB() == contract[i]);
        CHECK (getObjectColour (i).isOpaque());
        CHECK (seen.insert (contract[i]).second);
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

namespace
{

// The single-row formula: 3 px gaps, and the remainder spread one pixel at a time.
void checkSingleRow (ObjectPanel& panel, int count, int width)
{
    CAPTURE (count, width);
    CHECK (panel.getNumTabRows (width) == 1);
    CHECK (panel.getTabAreaHeight (width) == 22);

    const int tabs = width - 3 * (count - 1);
    int x = 0;
    for (int i = 0; i < count; ++i)
    {
        const int w = tabs / count + (i < tabs % count ? 1 : 0);
        CAPTURE (i);
        CHECK (panel.getObjectButton (i).getBounds() == juce::Rectangle<int> (x, 0, w, 22));
        x += w + 3;
    }
    CHECK (panel.getAzimuthLabel().getY() == 30);
}

} // namespace

TEST_CASE ("ObjectPanel: 12 tabs keep the single-row layout at any width", "[ui][panel]")
{
    SMLLookAndFeel laf;
    ObjectPanel panel (laf, 12);
    for (int width : { 300, 368, 500, 800, 820 })
    {
        panel.setSize (width, 120);
        checkSingleRow (panel, 12, width);
    }
}

TEST_CASE ("ObjectPanel: setNumObjects re-lays the tabs out for the new count", "[ui][panel]")
{
    SMLLookAndFeel laf;
    ObjectPanel panel (laf, 12);
    panel.setSize (820, 150);
    panel.setSelectedObject (11);

    panel.setNumObjects (MAX_SOURCES);   // two rows of 16 at this width
    CHECK (panel.getNumObjects() == MAX_SOURCES);
    CHECK (panel.getNumTabRows (820) == 2);
    CHECK (panel.getSelectedObject() == 11);
    CHECK (panel.getObjectButton (15).getY() == 0);
    CHECK (panel.getObjectButton (16).getPosition() == juce::Point<int> (0, 25));
    CHECK (panel.getAzimuthLabel().getY() == panel.getTabAreaHeight (820) + 8);
    for (int i = 0; i < MAX_SOURCES; ++i)
        CHECK (panel.getObjectButton (i).isVisible());

    panel.setNumObjects (8);
    checkSingleRow (panel, 8, 820);
    CHECK (panel.getSelectedObject() == 7);
    for (int i = 0; i < MAX_SOURCES; ++i)
        CHECK (panel.getObjectButton (i).isVisible() == (i < 8));

    panel.setNumObjects (MAX_SOURCES + 5);
    CHECK (panel.getNumObjects() == MAX_SOURCES);
    panel.setNumObjects (-1);
    CHECK (panel.getNumObjects() == 0);
    CHECK (panel.getTabAreaHeight (820) == 22);
}

TEST_CASE ("ObjectPanel: hiding the trajectory controls works below wrapped tabs", "[ui][panel]")
{
    SMLLookAndFeel laf;
    ObjectPanel panel (laf, MAX_SOURCES);
    CHECK (panel.areTrajectoryControlsVisible());
    panel.setSize (820, panel.getTabAreaHeight (820) + 90);
    const int withTrajectory = panel.getAzimuthLabel().getWidth();

    panel.setTrajectoryControlsVisible (false);
    CHECK_FALSE (panel.areTrajectoryControlsVisible());
    CHECK_FALSE (panel.getTrajectoryBox().isVisible());
    CHECK_FALSE (panel.getDopplerSlider().isVisible());
    CHECK_FALSE (panel.getTrajectorySpeedSlider().isVisible());
    CHECK (panel.getAzimuthLabel().getWidth() > withTrajectory);
    CHECK (panel.getAzimuthLabel().getY() == panel.getTabAreaHeight (820) + 8);
    CHECK (panel.getDistanceLabel().getRight() == 820);

    panel.setTrajectoryControlsVisible (true);
    CHECK (panel.getTrajectoryBox().isVisible());
    CHECK (panel.getAzimuthLabel().getWidth() == withTrajectory);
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
