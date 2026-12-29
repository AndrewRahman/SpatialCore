#include <SpatialCore/Core/AirAbsorption.h>
#include "FloatSemanticsGuard.h"   // WR-04: no fast-math in this TU

#include <algorithm>
#include <cmath>

namespace spatialcore
{

namespace
{
constexpr double kPi = 3.14159265358979323846;
constexpr float kSqrt2 = 1.41421356f;             // 1 / Q of a Butterworth section
constexpr int kRampSamples = 32;                  // control interval: one tan() per interval, only in motion
constexpr double kConvergedHz = 0.5;              // closer than this, the glide lands on its target
constexpr float kSilence = 1.0e-15f;              // -300 dB: below this the state is cleared (no denormals)
}

double AirAbsorption::cutoffForDistance (float distance) noexcept
{
    const double d = std::max (0.0, static_cast<double> (distance));
    return std::clamp (kOpenCutoffHz * std::exp (-kDistanceCoefficient * d * d), kMinCutoffHz, kOpenCutoffHz);
}

void AirAbsorption::prepare (double sampleRate) noexcept
{
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
    rampAlpha_ = 1.0 - std::exp (-static_cast<double> (kRampSamples) / (kSmoothingMs * 1.0e-3 * sampleRate_));
    reset();
}

void AirAbsorption::reset() noexcept
{
    targetHz_ = kOpenCutoffHz;
    snapToTarget();
    s1_ = s2_ = 0.0f;
}

void AirAbsorption::setDistance (float distance) noexcept
{
    if (std::isfinite (distance))
        targetHz_ = cutoffForDistance (distance);
}

void AirAbsorption::snapToTarget() noexcept
{
    cutoffHz_ = targetHz_;
    now_ = end_ = coefficientsFor (cutoffHz_);
    rampLeft_ = 0;
}

bool AirAbsorption::isTransparent() const noexcept
{
    return rampLeft_ == 0 && cutoffHz_ == kOpenCutoffHz && targetHz_ == kOpenCutoffHz;
}

AirAbsorption::Coefficients AirAbsorption::coefficientsFor (double cutoffHz) const noexcept
{
    Coefficients c;
    c.g = static_cast<float> (std::tan (kPi * std::min (cutoffHz / sampleRate_, 0.49)));
    c.r = static_cast<float> (std::clamp ((cutoffHz - kFullLowPassHz) / (kOpenCutoffHz - kFullLowPassHz), 0.0, 1.0));
    return c;
}

void AirAbsorption::startNextRamp() noexcept
{
    cutoffHz_ += rampAlpha_ * (targetHz_ - cutoffHz_);
    if (std::abs (targetHz_ - cutoffHz_) < kConvergedHz)
        cutoffHz_ = targetHz_;

    end_ = coefficientsFor (cutoffHz_);
    step_.g = (end_.g - now_.g) / static_cast<float> (kRampSamples);
    step_.r = (end_.r - now_.r) / static_cast<float> (kRampSamples);
    rampLeft_ = kRampSamples;
}

//==============================================================================
// A trapezoidal state-variable filter: the same transfer function as a bilinear biquad, but it stays
// well behaved while its coefficients move every sample. The three outputs are mixed into the
// low-pass (r = 0), the shelf, or the untouched input (r = 1).
//==============================================================================
void AirAbsorption::process (const float* in, float* out, int numSamples) noexcept
{
    for (int done = 0; done < numSamples;)
    {
        if (isTransparent())
        {
            s1_ = s2_ = 0.0f;
            if (in != out)
                std::copy (in + done, in + numSamples, out + done);
            return;
        }

        if (rampLeft_ == 0 && cutoffHz_ != targetHz_)
        {
            // Leaving the open position in the middle of a sound: start from the state a constant
            // input would have settled to. From zero, the filter's own onset would be heard.
            if (cutoffHz_ == kOpenCutoffHz)
            {
                s1_ = 0.0f;
                s2_ = std::isfinite (in[done]) ? in[done] : 0.0f;
            }
            startNextRamp();
        }

        const bool moving = rampLeft_ > 0;
        const int end = moving ? std::min (numSamples, done + rampLeft_) : numSamples;
        if (moving)
            rampLeft_ -= end - done;

        float a1 = 1.0f / (1.0f + now_.g * (now_.g + kSqrt2));

        for (; done < end; ++done)
        {
            if (moving)
            {
                now_.g += step_.g;
                now_.r += step_.r;
                a1 = 1.0f / (1.0f + now_.g * (now_.g + kSqrt2));
            }

            const float input = in[done];
            const bool finite = std::isfinite (input);
            const float x = finite ? input : 0.0f;

            const float v3 = x - s2_;
            const float band = a1 * (s1_ + now_.g * v3);
            const float low = s2_ + now_.g * band;
            s1_ = 2.0f * band - s1_;
            s2_ = 2.0f * low - s2_;
            if (std::abs (s1_) + std::abs (s2_) < kSilence)
                s1_ = s2_ = 0.0f;

            const float bandTerm = kSqrt2 * band;
            const float high = x - bandTerm - low;
            out[done] = finite ? low + now_.r * (bandTerm + now_.r * high) : input;
        }

        if (moving && rampLeft_ == 0)
            now_ = end_;   // land exactly, without the rounding of 32 additions
    }

    // A finite but enormous sample can overflow the state; never keep that.
    if (! std::isfinite (s1_) || ! std::isfinite (s2_))
        s1_ = s2_ = 0.0f;
}

} // namespace spatialcore
