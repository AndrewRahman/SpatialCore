#pragma once

#include <juce_graphics/juce_graphics.h>
#include <SpatialCore/Core/Types.h>
#include <array>

namespace spatialcore
{

//==============================================================================
// The object colours (SC-21, SpatialCore#31): one per object slot, in object order. This is the
// only place they are written. SpatialMapComponent::objectColours, ObjectPanel and consumers all
// read it.
//
// Entries 1-12 are the original colours and never change: saved sessions and screenshots depend on
// them. 13-24 are hues 1-12 at brightness x 0.70, 25-32 are hues 1-8 at saturation x 0.45. The
// literals are the contract.
//
// Raising MAX_SOURCES without adding colours is a compile error, not a transparent object.
//==============================================================================
inline constexpr std::array kObjectPaletteArgb {   // the size is counted from the entries
    0xffED5E5E,  //  1 red        - hsl(0, 80%, 65%)
    0xffEDA65E,  //  2 orange     - hsl(30, 80%, 65%)
    0xffACD435,  //  3 lime       - hsl(75, 65%, 52%)
    0xff3BCE6C,  //  4 green      - hsl(140, 60%, 52%)
    0xff3CDDA7,  //  5 teal       - hsl(160, 70%, 55%)
    0xff52E0E0,  //  6 cyan       - hsl(180, 70%, 60%)
    0xff4DB3E6,  //  7 light blue - hsl(200, 75%, 60%)
    0xff6390E9,  //  8 blue       - hsl(220, 75%, 65%)
    0xff6767E4,  //  9 indigo     - hsl(240, 70%, 65%)
    0xffA667E4,  // 10 violet     - hsl(270, 70%, 65%)
    0xffE467E4,  // 11 magenta    - hsl(300, 70%, 65%)
    0xffE963A6,  // 12 rose       - hsl(330, 75%, 65%)
    0xffA64242,  // 13 red, darker
    0xffA67442,  // 14 orange, darker
    0xff789425,  // 15 lime, darker
    0xff29904C,  // 16 green, darker
    0xff2A9B75,  // 17 teal, darker
    0xff399D9D,  // 18 cyan, darker
    0xff367DA1,  // 19 light blue, darker
    0xff4565A3,  // 20 blue, darker
    0xff4848A0,  // 21 indigo, darker
    0xff7448A0,  // 22 violet, darker
    0xffA048A0,  // 23 magenta, darker
    0xffA34574,  // 24 rose, darker
    0xffEDADAD,  // 25 red, paler
    0xffEDCDAD,  // 26 orange, paler
    0xffC2D48C,  // 27 lime, paler
    0xff8CCEA2,  // 28 green, paler
    0xff95DDC5,  // 29 teal, paler
    0xffA0E0E0,  // 30 cyan, paler
    0xffA1CFE6,  // 31 light blue, paler
    0xffADC1E9,  // 32 blue, paler
};

static_assert (kObjectPaletteArgb.size() == (size_t) MAX_SOURCES,
               "one colour per object slot: add colours to kObjectPaletteArgb when MAX_SOURCES grows");

/** The colour of object `index` (0-based). An index outside 0..MAX_SOURCES-1 wraps, so the result
    is always one of the palette colours. */
inline juce::Colour getObjectColour (int index) noexcept
{
    const int wrapped = ((index % MAX_SOURCES) + MAX_SOURCES) % MAX_SOURCES;
    return juce::Colour (kObjectPaletteArgb[(size_t) wrapped]);
}

} // namespace spatialcore
