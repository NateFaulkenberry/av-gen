#pragma once

// True when a read-back 8-bit RGBA picture cannot be a rendered one: every pixel is identical (including fully
// transparent black), or the alpha is 0 everywhere. A pass that wrote nothing, or a command buffer the OS aborted, raises
// no GPU error and reads back exactly this, so a capture checks it rather than writing the file and saying it captured
// (ADR-2462). No GPU types here, so a unit test can reach it.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::gpu {

[[nodiscard]] inline bool isBlankCapture(std::uint32_t width, std::uint32_t height, const std::vector<std::uint8_t>& rgba) {
    const std::size_t pixels = static_cast<std::size_t>(width) * height;
    if (pixels == 0 || rgba.size() < pixels * 4) {
        return true;
    }
    bool same = true;
    bool anyAlpha = false;
    const std::uint8_t* first = rgba.data();
    for (std::size_t i = 0; i < pixels; ++i) {
        const std::uint8_t* p = first + i * 4;
        anyAlpha = anyAlpha || p[3] != 0;
        same = same && p[0] == first[0] && p[1] == first[1] && p[2] == first[2] && p[3] == first[3];
        if (!same && anyAlpha) {
            return false;
        }
    }
    return same || !anyAlpha;
}

} // namespace avgen::gpu
