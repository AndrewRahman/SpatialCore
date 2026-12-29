#include <SpatialCore/Core/DistanceCurves.h>
#include <SpatialCore/Core/SpatialMath.h>
#include "FloatSemanticsGuard.h"   // WR-04: no fast-math in this TU

#include <algorithm>
#include <cmath>

namespace spatialcore
{

float distanceCurveGain (DistanceCurve curve, float distance) noexcept
{
    if (! std::isfinite (distance))
        return 0.0f;

    // The scaled distance inside distanceAttenuation(): 1 at kDistanceCurveReference,
    // kEdge at distance 1.
    constexpr float kEdge = 4.25f;
    const float r = std::max (0.1f, distance * 4.0f + 0.25f);

    switch (curve)
    {
        // The cap is Inverse's own gain at distance 0; 1 / r^2 alone would reach +24 dB there.
        case DistanceCurve::InverseSquare: return std::min (4.0f, 1.0f / (r * r));
        case DistanceCurve::Linear:        return std::max (0.0f, (kEdge - r) / (kEdge - 1.0f));
        case DistanceCurve::Exponential:   return std::exp2 (1.0f - r);
        case DistanceCurve::Inverse:       break;
    }

    return distanceAttenuation (distance);
}

} // namespace spatialcore
