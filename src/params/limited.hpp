#pragma once

#include "params/parameter.hpp"

namespace avgen::params {

// What a component would be, set to `v`: its hard range, as `setBaseComponent` and `setFinalComponent` hold it to. For who
// works out a value without setting it, as a replay does (ADR-3254).
[[nodiscard]] inline float limited(const IParameter& param, std::size_t i, float v) {
    const float lo = param.hardMin(i);
    const float hi = param.hardMax(i);
    return v < lo ? lo : (v > hi ? hi : v);
}

} // namespace avgen::params
