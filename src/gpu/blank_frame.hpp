#pragma once

// True when a read-back frame is entirely black: every red, green and blue sample is zero. A pass that wrote nothing, or
// a command buffer the OS aborted partway, raises no GPU error and reads back exactly this, so a render checks it
// rather than writing the file and saying it succeeded (ADR-2445). No GPU types here, so a unit test can reach it.
// Alpha is ignored: a frame of colour zero is not a picture whatever its alpha.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::gpu {

template <typename Sample>
[[nodiscard]] inline bool isBlackFrame(std::uint32_t width, std::uint32_t height, const std::vector<Sample>& rgba) {
    const std::size_t pixels = static_cast<std::size_t>(width) * height;
    if (pixels == 0 || rgba.size() < pixels * 4) {
        return false; // nothing was read back: that is another failure, said elsewhere
    }
    for (std::size_t i = 0; i < pixels; ++i) {
        const Sample* p = rgba.data() + i * 4;
        if (p[0] != Sample(0) || p[1] != Sample(0) || p[2] != Sample(0)) {
            return false;
        }
    }
    return true;
}

} // namespace avgen::gpu
