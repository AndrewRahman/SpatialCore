#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <SpatialCore/UI/ReverseSlider.h>
#include <SpatialCore/UI/SMLLookAndFeel.h>
#include <functional>

namespace spatialcore
{

//==============================================================================
// RotateAllControl -- the global master rotation (UI-03, SpatialCore#6): one labelled knob that
// turns the whole scene. It reports like SpatialMapComponent does: a Listener for the change and
// onDragStarted / onDragEnded around it for gesture wrapping. It owns no object position; the
// consumer applies the angle to its own parameters:
//
//   control.addListener (this);   // and control.removeListener (this) before `this` goes away
//   control.onDragStarted = [this] { for each object i: beginChangeGesture; gesture.capture (i, azimuth of i); };
//   void sceneRotationChanged (float deg) override { for each object i: set azimuth to gesture.getAzimuth (i, deg); }
//   control.onDragEnded   = [this] { for each object i: endChangeGesture; };
//
// where `gesture` is a SceneRotationGesture (Core/SceneRotation.h). Include disabled objects, so
// they are still in place when they are switched on. For an object on a trajectory, rotate its
// origin. Turning the knob clockwise turns the scene clockwise on the map. Message thread only.
//
// The knob's own value is the rotation since it last read 0 and is display state, not a scene
// parameter: call setRotation (0) after loading a preset or session. Double-click returns it to
// 0, which turns the scene back.
//==============================================================================
class RotateAllControl : public juce::Component
{
public:
    struct Listener
    {
        virtual ~Listener() = default;

        /** The scene is now `rotationDeg` away from where it was at the last onDragStarted, in
            [-180, 180]; positive is to the left, as azimuth. Always between onDragStarted and
            onDragEnded, however the knob was moved (drag, double-click, keyboard, typed
            value). The mouse wheel is off, as on ObjectPanel's knobs. */
        virtual void sceneRotationChanged (float rotationDeg) = 0;
    };

    explicit RotateAllControl (SMLLookAndFeel& lookAndFeel);
    ~RotateAllControl() override;

    void resized() override;

    void addListener (Listener* l)    { listeners.add (l); }
    void removeListener (Listener* l) { listeners.remove (l); }

    // Fired around every change -- capture the azimuths and wrap host gestures here.
    std::function<void()> onDragStarted;
    std::function<void()> onDragEnded;

    /** Set what the knob shows, in [-180, 180]. Moves no object and calls nobody. Ignored while the
        user is turning the knob (between onDragStarted and onDragEnded), because the angles being
        reported are measured from where that gesture started, and ignored when not finite. */
    void setRotation (float rotationDeg);
    float getRotation() const { return (float) knob.getValue(); }

    ReverseSlider& getKnob() { return knob; }
    juce::Label& getLabel()  { return label; }

    /** The size that fits the label, the knob and its value; the shape of an
        ObjectPanel::addExtraColumn column. */
    static constexpr int kPreferredWidth  = 76;
    static constexpr int kPreferredHeight = 70;

private:
    // The knob's onDragStart, onValueChange and onDragEnd call these. A consumer sets the control's
    // callbacks and leaves the knob's alone.
    void gestureStarted();
    void valueChanged();
    void gestureEnded();

    ReverseSlider knob;
    juce::Label label;
    juce::ListenerList<Listener> listeners;
    int gestureDepth = 0;
    double gestureStartValue = 0.0;
    double lastValue = 0.0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (RotateAllControl)
};

} // namespace spatialcore
