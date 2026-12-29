#pragma once

// Filmed footage as the character tools need it (ADR-3296): a person's own video, straight from a phone or a camera, read
// upright, at a steady rate and at a size worth working on, and the person in each picture found on this Mac.
//
// The clip player's reader (assets/video_reader.hpp) shows what this project rendered: one rate, no rotation. A phone's file
// has a rotation to apply, HEVC in ten bits, and a frame rate that varies, so this one goes by the time of each picture and
// never by its number. Everything here runs on the processor, on the caller's thread, and can take minutes: never the UI's.
//
// The file is somebody's and is not trusted: its size, length, rate and picture size are checked before anything is
// decoded, and a damaged file is an error in words.

#include "core/error.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace avgen::footage {

inline constexpr std::uint32_t kMostSide = 8192;
inline constexpr double kLongestSeconds = 4.0 * 3600.0;
inline constexpr double kFastestRate = 480.0;

struct Info {
    std::uint32_t width = 0; // as it is seen, after the rotation
    std::uint32_t height = 0;
    int rotation = 0;      // the quarter turn the file asks for, clockwise: 0, 90, 180, 270
    bool mirrored = false;
    double seconds = 0.0;
    double fps = 0.0;      // the average
    bool steady = true;    // false: the time between pictures varies
    std::string codec;     // "HEVC", "H.264", "ProRes 422", or its four letters
    bool hdr = false;
    bool hasAudio = false;
};

struct Picture {
    double seconds = 0.0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba; // top left first, tightly packed
};

[[nodiscard]] Result<Info> inspect(const std::filesystem::path& file);

// The pictures at `times`, each no larger than `side` on its longer side. For a few pictures far apart.
[[nodiscard]] Result<std::vector<Picture>> stills(const std::filesystem::path& file, const std::vector<double>& times,
                                                  std::uint32_t side);

// Every picture from `from` to `to` at a steady `fps`: picture k is what was on screen at from + k / fps. `each` returns
// false to stop. An error when the file ends or breaks before anything was read.
[[nodiscard]] Result<std::size_t> read(const std::filesystem::path& file, double from, double to, double fps, std::uint32_t side,
                                       const std::function<bool(std::size_t, const Picture&)>& each);

// The pictures on screen at `times`, which never go back. A time past the end shows the last picture.
[[nodiscard]] Result<std::size_t> readAt(const std::filesystem::path& file, const std::vector<double>& times, std::uint32_t side,
                                         const std::function<bool(std::size_t, const Picture&)>& each);

// Test hook: the next `times` video readers fail, as a decoder can part way, after handing over `afterSamples` samples.
// Process-wide; `times` 0 puts it back.
void failReadersForTest(std::size_t afterSamples, int times);

// Two films as one silent H.264 .mp4, `height` high, the first on the left: picture k is what `left` shows at leftAt[k] beside
// what `right` shows at rightAt[k]. `step` is told how far it is, 0 to 1, and returns false to stop; what was written goes then,
// as it does after an error. Nothing is drawn on either picture.
[[nodiscard]] Result<void> sideBySide(const std::filesystem::path& mp4, const std::filesystem::path& left, const std::vector<double>& leftAt,
                                      const std::filesystem::path& right, const std::vector<double>& rightAt, double fps, std::uint32_t height,
                                      const std::function<bool(double)>& step);

// ---- the person in a picture ----

struct Box { // 0..1 of the picture, from the top left
    double x = 0.0, y = 0.0, w = 0.0, h = 0.0;
};
struct Joint {
    double x = 0.0, y = 0.0; // 0..1, from the top left
    double confidence = 0.0;
};
// The body's joints Vision gives, in this order in `Sighting::joints`.
enum class Part : std::uint8_t {
    Nose, Neck, Hips, ShoulderL, ShoulderR, ElbowL, ElbowR, WristL, WristR, HipL, HipR, KneeL, KneeR, AnkleL, AnkleR, Count
};
inline constexpr std::size_t kParts = static_cast<std::size_t>(Part::Count);
struct Sighting {
    double seconds = 0.0;
    bool found = false;
    Box box;                 // the tallest person's
    double confidence = 0.0;
    int people = 0;          // people at least half as tall as the tallest
    std::array<Joint, kParts> joints{};
};
[[nodiscard]] Result<Sighting> findPerson(const Picture& picture, bool withJoints);

// ---- a sheet ----

struct SheetCell {
    const Picture* picture = nullptr; // null: an empty cell
    std::string label;
};
// Pictures in a grid with their labels under them, as a PNG.
[[nodiscard]] Result<void> writeSheet(const std::filesystem::path& png, const std::vector<SheetCell>& cells, std::uint32_t columns,
                                      std::uint32_t cellWidth);

} // namespace avgen::footage
