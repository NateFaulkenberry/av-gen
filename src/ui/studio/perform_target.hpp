#pragma once

// The size of the live target while Perform is on screen (ADR-3343), as logic. ImGui-free and GPU-free.
//
// The project's output frame shape, at the pixels of the room Perform gives it, never above the output frame; the whole
// output frame when something outside Studio is shown it.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::ui::studio {

// Frame times in a few numbers, for the frame-time probe.
struct CostSummary {
    std::size_t samples = 0;
    double median = 0.0;
    double p99 = 0.0;
    double max = 0.0;
};
[[nodiscard]] CostSummary summarise(std::vector<double> samples);

struct TargetSize {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    [[nodiscard]] bool operator==(const TargetSize&) const = default;
};
// The live target's size for Perform. `published`: an output or a share is shown it, so it is the output frame. Otherwise
// the output frame's shape inside the room's pixels, never above the frame. Zero when the frame or the panel is unknown.
[[nodiscard]] TargetSize performTargetSize(TargetSize frame, double panelWidth, double panelHeight, bool published);
// Whether two sizes have one shape, to within a pixel of rounding.
[[nodiscard]] bool sameShape(TargetSize a, TargetSize b);
// Whether a target of `current` serves for `wanted`: the same shape, not smaller, not much larger. So a panel that
// changes by a line of text does not rebuild the renderer's targets in the middle of a show.
[[nodiscard]] bool keepTarget(TargetSize current, TargetSize wanted);

} // namespace avgen::ui::studio
