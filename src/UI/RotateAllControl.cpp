#include <SpatialCore/UI/RotateAllControl.h>
#include <SpatialCore/Core/SceneRotation.h>
#include "../Core/FloatSemanticsGuard.h"
#include <cmath>

namespace spatialcore
{

RotateAllControl::RotateAllControl (SMLLookAndFeel& lf)
{
    // The same knob as ObjectPanel's azimuth: 0 at the top, clockwise = clockwise on the map.
    knob.setLookAndFeel (&lf);
    knob.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
    knob.setRotaryParameters (juce::MathConstants<float>::pi, 3.0f * juce::MathConstants<float>::pi, false);
    knob.setReversed (true);
    knob.setRange (-180.0, 180.0, 0.1);
    knob.setValue (0.0, juce::dontSendNotification);
    knob.setDoubleClickReturnValue (true, 0.0);
    knob.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 56, 12);
    knob.setTextValueSuffix (juce::String::charToString (0x00B0));
    knob.setWantsKeyboardFocus (true);
    knob.setMouseClickGrabsKeyboardFocus (true);
    knob.setScrollWheelEnabled (false);
    knob.setTitle ("Rotate all objects");
    knob.onDragStart   = [this] { gestureStarted(); };
    knob.onValueChange = [this] { valueChanged(); };
    knob.onDragEnd     = [this] { gestureEnded(); };
    addAndMakeVisible (knob);

    label.setText ("ROTATE ALL", juce::dontSendNotification);
    label.setFont (juce::Font (juce::FontOptions (lf.jetbrainsMedium).withHeight (10.0f).withKerningFactor (0.12f)));
    label.setJustificationType (juce::Justification::centred);
    label.setBorderSize (juce::BorderSize<int> (0));
    label.setInterceptsMouseClicks (false, false);
    addAndMakeVisible (label);

    setSize (kPreferredWidth, kPreferredHeight);
}

RotateAllControl::~RotateAllControl()
{
    knob.setLookAndFeel (nullptr);
}

void RotateAllControl::resized()
{
    label.setBounds (0, 0, getWidth(), 12);
    knob.setBounds (0, 12, getWidth(), 58);
}

void RotateAllControl::setRotation (float rotationDeg)
{
    if (gestureDepth > 0 || ! std::isfinite (rotationDeg))
        return;

    knob.setValue (rotationDeg, juce::dontSendNotification);
    lastValue = knob.getValue();
}

void RotateAllControl::gestureStarted()
{
    // A double-click on the knob nests one gesture in another. Only the outer one is reported,
    // so a consumer's begin / end calls stay balanced.
    if (gestureDepth++ > 0)
        return;

    gestureStartValue = lastValue;
    if (onDragStarted)
        onDragStarted();
}

void RotateAllControl::valueChanged()
{
    // A change with no gesture around it (getKnob().setValue, accessibility) gets its own.
    const bool lone = gestureDepth == 0;
    if (lone)
        gestureStarted();

    lastValue = knob.getValue();
    const float rotation = wrapAzimuth ((float) (lastValue - gestureStartValue));
    listeners.call ([rotation] (Listener& l) { l.sceneRotationChanged (rotation); });

    if (lone)
        gestureEnded();
}

void RotateAllControl::gestureEnded()
{
    if (gestureDepth == 0 || --gestureDepth > 0)
        return;

    if (onDragEnded)
        onDragEnded();
}

} // namespace spatialcore
