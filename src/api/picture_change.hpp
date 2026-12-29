#pragma once

// ADR-3209: how much of the picture changes, for an agent that cannot watch the film. Two questions: does any single frame
// change a large part of the picture at once, and which passages of this render have the most going on. Both are read
// from a 320-wide copy of each frame. Pure: pixels in, numbers out.

#include "api/light_repeats.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace avgen::api {

// What a render's frames gave. Shares are percent of the picture.
struct PictureChange {
    // Per frame after the first: the share of the picture's blocks (32 across) whose mean colour moved by more than
    // kBlockStep of 255 since the frame before. Small moving things stay inside a block; a flash, a cut or a jump does not.
    std::vector<float> oneFrame;
    // Per sample, `sampleFrames` frames apart: the share of the picture that moved since the sample before, with changes
    // of the light taken off first (each place against its surroundings), so a pulsing light is not movement.
    std::vector<float> moving;
    std::size_t sampleFrames = 1;
    // Every frame's brightness in blocks, for how often the light repeats (light_repeats.hpp).
    LightGrid grid;
};

inline constexpr float kBlockStep = 16.5f; // over 16 whole steps
inline constexpr double kMovingStep = 6.0;
inline constexpr std::size_t kLargestPictureSteps = 5;

// Fed every frame of a render, in order. Only the last frames' reduced copies are kept.
class PictureChangeMeter {
public:
    explicit PictureChangeMeter(double fps = 30.0);
    // 8-bit RGBA as it is written (display-encoded), `width` x `height`. A frame of another size starts over.
    void add(std::span<const std::uint8_t> rgba, std::size_t width, std::size_t height);
    [[nodiscard]] const PictureChange& result() const { return result_; }

private:
    PictureChange result_;
    std::size_t frames_ = 0;
    std::size_t width_ = 0;
    std::size_t height_ = 0;
    std::vector<std::uint16_t> rowSum_;
    std::vector<float> small_;         // the reduced copy, rgb
    std::vector<float> blocks_;        // rgb means of its blocks
    std::vector<float> lastBlocks_;
    std::vector<float> lastLuma_;      // of the last sample
    std::vector<double> integral_;
    std::vector<float> difference_;
};

// {oneFrame: {p99, max, largest: [{time, share}]}, passageSeconds, passages: [{start, end, moving}]}: shares in percent;
// `time` the second of the frame the change arrives at, on the song's clock; passages in order of how much moves in them,
// most first, all of them. A passage is 10 s, or longer in a film of more than 400 s, so that there are at most 40; a last
// piece under half a passage belongs to the one before. Null with fewer than two frames.
[[nodiscard]] nlohmann::json pictureChangeJson(const PictureChange& change, double startSeconds, double fps);

// One line for a job's summary, "" for null.
[[nodiscard]] std::string pictureChangeLine(const nlohmann::json& pictureChange);

} // namespace avgen::api
