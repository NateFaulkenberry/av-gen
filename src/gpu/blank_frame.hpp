#pragma once

// True when a read-back frame is entirely black: every red, green and blue sample is at most `ceiling`. A pass that wrote
// nothing, or a command buffer the OS aborted partway, raises no GPU error and reads back black (ADR-2445), but the output
// stage then draws film grain and dither over it (the ray tracing evaluation's three silent black frames: mean 2.8/255, max
// 10/255), so "black" means "nothing above what the output stage's noise alone can reach" (ADR-2471): `noiseCeiling8`
// derives that from the frame's grain and dither, and is 0 (every sample exactly zero) with neither. No GPU types here, so
// a unit test can reach it. Alpha is ignored: a frame of colour zero is not a picture whatever its alpha.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::gpu {

// The highest 8-bit value the output stage's noise can write over a frame the scene wrote nothing into (shaders/
// tonemap.wgsl): the grain adds at most grain * 0.06 in linear light (clamped at 0 below, so only the positive half counts),
// the encode lifts that to sRGB, and the triangular dither adds at most `dither` 8-bit steps; one more step covers the
// rounding. Zero when neither is on, so an un-grained frame is black only when it is exactly zero.
[[nodiscard]] inline std::uint8_t noiseCeiling8(float grain, float dither) {
    const float g = std::clamp(grain, 0.0f, 1.0f);
    const float d = std::clamp(dither, 0.0f, 2.0f);
    if (g <= 0.0f && d <= 0.0f) {
        return 0;
    }
    const float linear = 0.06f * g;
    const float encoded = linear <= 0.0031308f ? 12.92f * linear : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
    return static_cast<std::uint8_t>(std::min(255.0f, std::ceil(encoded * 255.0f + d) + 1.0f));
}

template <typename Sample>
[[nodiscard]] inline bool isBlackFrame(std::uint32_t width, std::uint32_t height, const std::vector<Sample>& rgba,
                                       Sample ceiling = Sample(0)) {
    const std::size_t pixels = static_cast<std::size_t>(width) * height;
    if (pixels == 0 || rgba.size() < pixels * 4) {
        return false; // nothing was read back: that is another failure, said elsewhere
    }
    for (std::size_t i = 0; i < pixels; ++i) {
        const Sample* p = rgba.data() + i * 4;
        if (p[0] > ceiling || p[1] > ceiling || p[2] > ceiling) {
            return false;
        }
    }
    return true;
}

} // namespace avgen::gpu
