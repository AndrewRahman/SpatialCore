#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <SpatialCore/Core/Types.h>
#include <SpatialCore/Core/ObjectLevelMeter.h>
#include <SpatialCore/Trajectory/TrajectoryEngine.h>
#include <array>
#include <vector>
#include <utility>

namespace spatialcore
{

//==============================================================================
// 2D top-down spatial map showing object positions.
// Generic N-object component (Phase 9 Plan 09-03 / CUI-02): the object count is
// supplied via the constructor, not hardcoded to any DSP-side constant. Storage
// is capped at spatialcore::MAX_SOURCES (the SpatialCore-wide per-source
// ceiling used for backing-array sizing across the library), but only the
// first numObjects entries are ever iterated/rendered — a future consumer may
// pass a smaller N.
//==============================================================================
class SpatialMapComponent : public juce::Component
{
public:
    struct Listener
    {
        virtual ~Listener() = default;
        virtual void objectPositionChanged (int objectIndex, float azimuthDeg, float distance) = 0;
        virtual void objectSelected (int objectIndex) = 0;
    };

    explicit SpatialMapComponent (int numObjects);

    /** Change the active object count at runtime. Must be <= MAX_SOURCES. */
    void setNumObjects (int numObjects) { numObjects_ = juce::jlimit (0, MAX_SOURCES, numObjects); }
    int getNumObjects() const { return numObjects_; }

    /** Provides random-trajectory look-ahead evaluation for the Random shape's
        trail rendering. Optional — if unset, Random-trajectory trails are
        simply not drawn (no crash). Owned by the caller; not retained beyond
        the pointer (matches OpenSpatialDelayProcessor* lifetime pattern this
        replaces — set once at construction, lives for the app's lifetime). */
    void setTrajectoryEngine (const TrajectoryEngine* engine) { trajectoryEngine = engine; }

    /** Draws each enabled object's level as a glow and a ring around its dot: larger and brighter
        when louder, nothing at or below -60 dBFS (UI-04, SpatialCore#7). A ring near the edge
        of the map grows less, so it stays inside. The audio thread writes
        the meter and paint() reads it, so repaint on a timer. Optional: with no meter (the
        default) the map looks as it always did. Owned by the caller, normally the processor, and
        must outlive the map; pass nullptr to turn the display off. Independent of
        setObjectActivityLevel. */
    void setLevelMeter (const ObjectLevelMeter* meter) { levelMeter = meter; repaint(); }

    /** The metre label of a ring at this normalised distance, for example "2.5 m" or "10 m"
        (distanceToMetres, SpatialCore#16). At most one decimal, none for a whole number. */
    static juce::String metresLabel (float distance);

    void paint (juce::Graphics& g) override;
    void mouseDown (const juce::MouseEvent& e) override;
    void mouseDrag (const juce::MouseEvent& e) override;
    void mouseUp (const juce::MouseEvent& e) override;

    void setObjectState (int index, float azimuthDeg, float elevationDeg,
                         float distance, bool enabled);
    void setOscOverride (int index, bool active) { if (index >= 0 && index < numObjects_) oscOverride[(size_t)index] = active; }
    void setSelectedObject (int index) { selectedObject = index; repaint(); }

    /** Round-2 screenshot hook (Spatial-Media-Lab/OpenSpatialDelay#168): when true, the elevation-readout label
        is drawn next to every enabled tap rather than only the selected one.
        Used by the screenshot tool's elevation-map mode so the spiral of
        taps all display their in-plugin elevation label in the tap's colour. */
    void setLabelAllEnabledObjectsForScreenshot (bool enabled) { labelAllEnabledForScreenshot = enabled; }

    /** Round-3 screenshot hook (Spatial-Media-Lab/OpenSpatialDelay#168): when true, the selected tap's
        trajectory trail is drawn at full brightness along the entire
        sampled path instead of fading based on proximity to the moving
        dot. Used by the hero screenshot so the Infinity path is visible
        as a complete figure-∞ on the map. */
    void setDrawFullTrajectoryForScreenshot (bool enabled) { drawFullTrajectoryForScreenshot = enabled; }

    void addListener (Listener* l)    { listeners.add (l); }
    void removeListener (Listener* l) { listeners.remove (l); }

    // Callbacks: fired on object drag start/end — used for gesture wrapping (issue E15)
    std::function<void (int objectIndex)> onDragStarted;
    std::function<void (int objectIndex)> onDragEnded;

    static constexpr int MAX_SOURCES = spatialcore::MAX_SOURCES;
    /** One colour per object slot, the same values as getObjectColour (ObjectPalette.h). */
    static const juce::Colour objectColours[MAX_SOURCES];

    /** Return the object's centre position within this component, in local
        pixel coordinates. Used by the screenshot tool to overlay labels. */
    juce::Point<float> getObjectScreenPos (int index) const
    {
        if (index < 0 || index >= numObjects_) return {};
        const auto& o = objects[(size_t)index];
        return spatialToPixel (o.azimuthDeg, o.distance);
    }
    float getObjectElevation (int index) const
    {
        if (index < 0 || index >= numObjects_) return 0.0f;
        return objects[(size_t)index].elevationDeg;
    }
    bool isObjectEnabled (int index) const
    {
        if (index < 0 || index >= numObjects_) return false;
        return objects[(size_t)index].enabled;
    }
    /** TEST-ONLY, read-only. Not part of the consumer API: a plugin must never call it.
        Identity of the shared regular typeface this map draws with, for
        SpatialCore's multi-instance regression test (Spatial-Media-Lab/OpenSpatialDelay#131, D-06).
        Every live map returns the same pointer. Changes nothing. */
    const juce::Typeface* getSharedFaceIdentityForTesting() const noexcept { return monoFaces_->regular.get(); }

    /** TEST-ONLY, read-only. Not part of the consumer API: a plugin must never call it.
        How many times the shared face set has been constructed in this
        process (once per "no map alive" to "a map alive" transition). For the same regression test. */
    static int getSharedFaceConstructionCountForTesting() noexcept;

    void setTrajectoryState (int index, const TrajectoryEngine::TrajectoryState& ts) { if (index >= 0 && index < numObjects_) trajectoryStates[(size_t)index] = ts; }
    void advanceStarAnimation (float dt) { starTime += dt; }
    void setObjectActivityLevel (int index, float level) { if (index >= 0 && index < numObjects_) activityLevel[(size_t)index] = level; }
    void advancePulsePhases (float dt)
    {
        for (int i = 0; i < numObjects_; ++i)
        {
            if (activityLevel[(size_t)i] > 0.01f)
            {
                pulsePhase[(size_t)i] += dt / 3.0f;  // 3-second cycle
                if (pulsePhase[(size_t)i] >= 1.0f) pulsePhase[(size_t)i] -= 1.0f;
            }
            else
            {
                pulsePhase[(size_t)i] = 0.0f;
            }
        }
    }

private:
    struct ObjectInfo
    {
        float azimuthDeg  = 0.0f;
        float elevationDeg = 0.0f;
        float distance    = 0.5f;
        bool  enabled     = false;
    };

    int numObjects_ = 0;

    // The map owns its embedded JetBrains Mono so it renders the SML fonts under any look-and-feel
    // (D-06). JUCE resolves a typeface-less Font through the default look-and-feel, which a
    // component-level setLookAndFeel does not change, so without these the labels would fall back
    // to the system sans. The bytes are the same ones SMLLookAndFeel loads, so the render under
    // SML is unchanged.
    //
    // The three faces are parsed once and shared by every live map (IN-05), not once per instance;
    // they are released when the last map is destroyed. The constructor asserts none is null, because
    // a null typeface would make FontOptions fall back to the default look-and-feel, which is exactly
    // what D-06 exists to prevent. The `[ui][multi]` tests (Spatial-Media-Lab/OpenSpatialDelay#131) prove the sharing with sixteen
    // live maps and fail if this goes back to a per-instance face set.
    struct MonoFaces
    {
        MonoFaces();
        juce::Typeface::Ptr regular, medium, bold;
    };
    juce::SharedResourcePointer<MonoFaces> monoFaces_;

    std::array<ObjectInfo, MAX_SOURCES> objects = {};
    std::array<TrajectoryEngine::TrajectoryState, MAX_SOURCES> trajectoryStates = {};  // v0.9: trajectory origin + state
    std::array<bool, MAX_SOURCES> oscOverride = {};  // v0.6: per-object OSC override indicator
    int selectedObject = -1;
    int draggedObject  = -1;
    bool labelAllEnabledForScreenshot = false;  // issue Spatial-Media-Lab/OpenSpatialDelay#168 round 2: elevation-map mode
    bool drawFullTrajectoryForScreenshot = false;  // issue Spatial-Media-Lab/OpenSpatialDelay#168 round 3: hero screenshot
    const TrajectoryEngine* trajectoryEngine = nullptr;  // for Random trail look-ahead
    const ObjectLevelMeter* levelMeter = nullptr;        // per-object levels, read in paint()

    juce::ListenerList<Listener> listeners;

    // Coordinate conversion
    juce::Point<float> spatialToPixel (float azimuthDeg, float distance) const;
    std::pair<float, float> pixelToSpatial (juce::Point<float> pixel) const;
    int findObjectAt (juce::Point<float> pos) const;
    void paintLevels (juce::Graphics& g) const;
    float dotSizeFor (int index) const;  // diameter in px: selection and elevation

    // v0.7: Star field — deterministic twinkling dots
    struct Star { float x, y, phase, speed, size; juce::Colour colour; };
    std::vector<Star> stars;
    float starTime = 0.0f;
    void generateStars();

    // v0.7: Per-object activity level (0..1) for glow animation
    std::array<float, MAX_SOURCES> activityLevel = {};
    // v0.7: Per-object pulse phase (0..1, cycles at ~3s) for expanding ring effect
    std::array<float, MAX_SOURCES> pulsePhase = {};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (SpatialMapComponent)
};

} // namespace spatialcore
