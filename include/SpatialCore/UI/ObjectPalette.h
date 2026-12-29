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
// them. Entries 13-32 were chosen by distance in OKLab: each is at least 0.10 away from every
// other entry (the closest pair among the first 12, green and teal, is 0.07 apart), each is light
// enough for the map's dark object number, and neighbours in object order are far apart.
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
    0xff9BFAAA,  // 13 mint
    0xff4B825A,  // 14 forest
    0xffAFC3F5,  // 15 periwinkle
    0xffBE46AA,  // 16 plum
    0xffEBEB46,  // 17 yellow
    0xff3CA53C,  // 18 leaf green
    0xffFAA0F5,  // 19 orchid
    0xff8C69A0,  // 20 dusk purple
    0xffF0E6AF,  // 21 cream
    0xffA5AA3C,  // 22 olive
    0xffFA8C96,  // 23 coral pink
    0xff3C82A5,  // 24 steel blue
    0xffB4F0FA,  // 25 ice
    0xffB496FA,  // 26 lavender
    0xffC8823C,  // 27 copper
    0xff64A591,  // 28 sea green
    0xffFABEC3,  // 29 blush
    0xffB48CAA,  // 30 mauve
    0xff966E55,  // 31 umber
    0xffB4C89B,  // 32 sage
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
