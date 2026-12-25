#pragma once

// How far apart two values of a half-float picture are, in the format's own unit (ADR-3198). Two shaders that do the same
// sums in another order can round a few of them differently; one step is the least that can show.

#include <algorithm>
#include <cmath>
#include <limits>

namespace avgen::testsupport {

inline float halfFloatSteps(float x, float y) {
    if (x == y) {
        return 0.0f;
    }
    // 10 stored bits: values in [2^(e-1), 2^e) are 2^(e-11) apart, and no closer than 2^-24
    int exponent = 0;
    static_cast<void>(std::frexp(std::max(std::fabs(x), std::fabs(y)), &exponent));
    const float steps = std::fabs(x - y) / std::ldexp(1.0f, std::max(exponent, -13) - 11);
    return std::isfinite(steps) ? steps : std::numeric_limits<float>::infinity();
}

} // namespace avgen::testsupport
