#pragma once

// ADR-3206: how much the brightness of the whole frame jumps from one frame of a render to the next, the measure of
// flicker an agent that cannot watch the film can read. Pure: pixels in, numbers out.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <span>
#include <string>

namespace avgen::api {

// A step above this many of 255 is counted in `over4`.
inline constexpr double kLargeLightStep = 4.0;
inline constexpr std::size_t kLargestLightSteps = 5;

// The mean brightness of an 8-bit RGBA picture as it is written (display-encoded), every pixel, Rec. 709 weights,
// 0..255. An empty picture is 0.
[[nodiscard]] double meanBrightness(std::span<const std::uint8_t> rgba);

// The steps between the frames of a render whose first frame is at `startSeconds`:
//   {median, p99, max, over4, largest: [{time, step}]}
// `time` is the second of the frame the step arrives at, on the song's clock; `largest` has at most five, largest first,
// and leaves out steps of 0. Null with fewer than two frames: there is no step to measure, and 0 would say "calm".
[[nodiscard]] nlohmann::json lightStepsJson(std::span<const double> brightness, double startSeconds, double fps);

// One line for a job's summary, "" for null: an answer too large to send keeps its summary.
[[nodiscard]] std::string lightStepsLine(const nlohmann::json& lightSteps);

} // namespace avgen::api
