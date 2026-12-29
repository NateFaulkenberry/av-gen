#pragma once

// How often the light of a film repeats, and where (the addition to ADR-3206). `lightSteps` and `pictureChange` measure how
// large ONE step between two frames is; a light that rises over four frames and falls again four times a second takes small
// steps and still reads as flashing. This counts the rises. Pure: brightness in, numbers out.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace avgen::api {

// The mean brightness (0-255, as written) of each block of every frame: frame after frame, row after row.
struct LightGrid {
    std::size_t across = 0;
    std::size_t down = 0;
    std::vector<float> light;
    [[nodiscard]] std::size_t blocks() const { return across * down; }
    [[nodiscard]] std::size_t frames() const { return blocks() == 0 ? 0 : light.size() / blocks(); }
};

inline constexpr std::size_t kLightBlocksAcross = 16;
inline constexpr double kRepeatWindowSeconds = 2.0;
inline constexpr double kRepeatsPerSecond = 2.0;  // a block counts from this many rises and falls a second
inline constexpr double kFlashingShare = 20.0;    // percent of the picture: above it the film reads as flashing

// The frames at which `series` (every `stride`-th value) reaches a top: it rose and then fell by at least 6 % of its own
// average over the second before and after, and by at least 2 of 255. A slow change of the light is one top or none.
[[nodiscard]] std::vector<std::size_t> lightPeaks(std::span<const float> series, std::size_t stride, double fps);

// {share, perSecond, start, end, over: [{start, end}], limit}: of all stretches of 2 s, the one in which most of the
// picture brightens and dims twice a second or more: its share in percent, how often those places do (their middle value),
// and its seconds on the song's clock. `over` lists every stretch above the limit. Null under 2 s or under 10 frames a second.
[[nodiscard]] nlohmann::json lightRepeatsJson(const LightGrid& grid, double startSeconds, double fps);
[[nodiscard]] std::string lightRepeatsLine(const nlohmann::json& lightRepeats); // "" for null
[[nodiscard]] bool lightFlashes(const nlohmann::json& lightRepeats);

struct LightArea {
    std::string name;
    std::vector<float> light; // its mean brightness, a value a frame
};

// Do places that should answer one after another do so? `areas` in the order in which they should light.
// {areas: [{name, peaks, perSecond}], runs, inTurn, together, travelSeconds, verdict, says}: a run starts at each top of the
// first area and is complete when every later area has its top after the one before it and before the first area lights
// again. `inTurn` is the percent of runs that are complete; `together` the percent of tops with one in the next area
// within 0.1 s; `verdict` "in turn", "together", "no clear order" or "too little to say".
[[nodiscard]] nlohmann::json lightInTurnJson(const std::vector<LightArea>& areas, double fps);

} // namespace avgen::api
