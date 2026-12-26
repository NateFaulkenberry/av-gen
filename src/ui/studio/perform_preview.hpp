#pragma once

// The Perform Output picture, as logic (ADR-3343). ImGui-free and GPU-free.
//
// Perform draws the live target itself, so what has to be decided is whether there is a picture to draw, and what size
// the live target is while Perform is on screen: the project's output frame shape, at the pixels the panel covers, never
// above the output frame; the whole output frame when something outside Studio is shown it.

#include <cstddef>
#include <cstdint>
#include <string>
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

enum class PreviewMode : std::uint8_t {
    Live,     // the live target is the film at the right shape: draw it
    OnOutput, // an output window is open: the picture is there
    Waiting,  // no film frame of the right shape yet
};

struct PreviewInputs {
    std::size_t outputsOpen = 0;
    std::size_t firstOutputNumber = 0; // 1-based, the first open output's place in the project's list
    bool pictureReady = false;
};
struct PreviewDecision {
    PreviewMode mode = PreviewMode::Waiting;
    std::size_t output = 0;
};
[[nodiscard]] PreviewDecision decidePreview(const PreviewInputs& in);
// "picture is on output 2", "waiting for a frame"; empty for Live.
[[nodiscard]] std::string previewPlaceholder(const PreviewDecision& d);

struct PreviewSize {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    [[nodiscard]] bool operator==(const PreviewSize&) const = default;
};
// The live target's size for Perform. `published`: an output or a share is shown it, so it is the output frame. Otherwise
// the output frame's shape inside the panel's pixels, never above the frame. Zero when the frame or the panel is unknown.
[[nodiscard]] PreviewSize performTargetSize(PreviewSize frame, double panelWidth, double panelHeight, bool published);
// Whether two sizes have one shape, to within a pixel of rounding.
[[nodiscard]] bool sameShape(PreviewSize a, PreviewSize b);
// Whether a target of `current` serves for `wanted`: the same shape, not smaller, not much larger. So a panel that
// changes by a line of text does not rebuild the renderer's targets in the middle of a show.
[[nodiscard]] bool keepTarget(PreviewSize current, PreviewSize wanted);

// What Perform draws.
struct PreviewView {
    PreviewDecision decision;
    std::uint64_t texture = 0; // an ImGui texture id
    std::uint32_t width = 0;   // its texels
    std::uint32_t height = 0;
    PreviewSize frame;         // the project's output frame: the shape of the picture's place
};

} // namespace avgen::ui::studio
