#pragma once

// ADR-3200: named features over a range, for the mix and any stems (package D).

#include "core/error.hpp"
#include "music/types.hpp"

#include <span>
#include <string_view>

namespace avgen::music {

struct FeatureInfo {
    std::string_view name;
    std::string_view unit;
    std::string_view meaning; // one sentence, for the tool's schema
    bool mix = false;
    bool stem = false;
};
// Every feature a timeline can carry. One list, read by the function, the tool's schema and the tests.
[[nodiscard]] std::span<const FeatureInfo> timelineFeatures();

// Errors: an unknown source or feature (naming what exists), an empty or inverted span, no analysis, or Beat / Bar /
// Section with no beats / bars / sections to use.
[[nodiscard]] Result<Timeline> songTimeline(const SongInput& song, const TimelineRequest& request);

} // namespace avgen::music
