#pragma once

// The timeline's track layout, without a window (ADR-3010): how tall a track row is at each density, where every row
// starts, and what a clip block has room to say. The strip draws from these and the hit test reads the same offsets,
// so a row cannot be drawn in one place and clicked in another (the ADR-103 rule).

#include "seq/timeline_groups.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui {

// ---- density ------------------------------------------------------------------------------------------------------

enum class TrackDensity : std::uint8_t { Compact, Normal, Expanded };
inline constexpr std::array<TrackDensity, 3> kTrackDensities{TrackDensity::Compact, TrackDensity::Normal,
                                                             TrackDensity::Expanded};

// A track row's height at each density, in points before the vertical zoom.
[[nodiscard]] float densityHeight(TrackDensity d);
// A group's header row never grows past this: a header is a label and a fold arrow, and the overview lane it carries
// reads at this height. At Compact it is the Compact height.
inline constexpr float kGroupHeaderMax = 26.0f;
[[nodiscard]] float groupHeaderHeight(TrackDensity d);

// "compact", "normal", "expanded": what the project and the Studio setting save.
[[nodiscard]] std::string_view densityName(TrackDensity d);
// "Compact", "Normal", "Expanded": what the menus show.
[[nodiscard]] const char* densityLabel(TrackDensity d);
[[nodiscard]] std::optional<TrackDensity> densityFromName(std::string_view name);
// The project's density when it names one this build knows, else the Studio setting.
[[nodiscard]] TrackDensity effectiveDensity(std::string_view projectDensity, TrackDensity studioDefault);

// Where each row starts below the first and the total (`rows.size() + 1` entries; see `StripLanes::rowOffsets`). A group
// or section row, and a parameter track or route row (ADR-3050), is a header high; an actor row is its own height when `perTrack` names one for its id, else the density's. Every
// height takes the vertical zoom; `gap` follows each row.
void rowOffsetsFor(std::span<const seq::GroupRow> rows, TrackDensity density,
                   const std::map<std::string, std::string>& perTrack, float zoom, float gap, std::vector<float>& out);

// ---- clip labels --------------------------------------------------------------------------------------------------
//
// A clip block says as much as fits and no more (spec 6.4): the name and its speed when there is room, the name, a
// shortened name ending in an ellipsis, or nothing. The label is measured against the block's own width, which ends
// where the next clip starts, so a label can never run over its neighbour.
enum class ClipLabelTier : std::uint8_t { None, Short, Name, Full };
struct ClipLabel {
    ClipLabelTier tier = ClipLabelTier::None;
    std::string text;
};
inline constexpr std::string_view kEllipsis = "\xe2\x80\xa6";
// `room` is the width the text may take; `measure` gives a string's width.
[[nodiscard]] ClipLabel clipLabelFor(std::string_view clip, float speed, float room,
                                     const std::function<float(std::string_view)>& measure);

} // namespace avgen::ui
