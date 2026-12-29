#pragma once

#include <SpatialCore/Core/Types.h>
#include <SpatialCore/Trajectory/TrajectoryEngine.h>
#include <array>

namespace spatialcore
{

//==============================================================================
// Rotating the whole scene (UI-03, SpatialCore#6): every object turns about the listener's
// vertical axis by the same angle, so the objects keep their positions relative to each other.
// Such a rotation changes azimuth only; elevation and distance are not inputs and never change.
//==============================================================================

/** The azimuth of an object after the scene turns by `rotationDeg`, wrapped to [-180, 180].
    Positive turns to the left, as positive azimuth does. A NaN stays NaN (see wrapAzimuth). */
inline float rotateAzimuth (float azimuthDeg, float rotationDeg) noexcept
{
    return wrapAzimuth (azimuthDeg + rotationDeg);
}

/** The object azimuths at the start of one rotate-all gesture.

    Rotating from the captured azimuths, not from the last result, is what keeps the scene rigid:
    a host may round a parameter (to 1 degree, say), and rounding again at every step of a drag
    would move the objects against each other. Capture when the gesture starts, then ask for each
    object's azimuth at the gesture's current angle. No allocation. */
class SceneRotationGesture
{
public:
    /** Forget the previous gesture; every slot reads 0 until captured. */
    void clear() noexcept { azimuths_.fill (0.0f); }

    /** Record one object's azimuth. An index outside 0..MAX_SOURCES-1 is ignored. */
    void capture (int index, float azimuthDeg) noexcept
    {
        if (index >= 0 && index < MAX_SOURCES)
            azimuths_[(size_t) index] = azimuthDeg;
    }

    /** The object's azimuth with the scene `rotationDeg` away from where the gesture started. */
    float getAzimuth (int index, float rotationDeg) const noexcept
    {
        return index >= 0 && index < MAX_SOURCES ? rotateAzimuth (azimuths_[(size_t) index], rotationDeg) : 0.0f;
    }

private:
    std::array<float, MAX_SOURCES> azimuths_ {};
};

} // namespace spatialcore
