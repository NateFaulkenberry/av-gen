#pragma once

// ADR-3200: the whole song in one answer (package D).

#include "music/types.hpp"

namespace avgen::music {

struct ActivityConfig {
    // Active: the RMS is within `belowPeakDb` of the stem's own loudest hop AND above `floorDb`. Leaving needs
    // `hysteresisDb` lower, so a stem at the edge does not flicker.
    float belowPeakDb = 40.0f;
    float floorDb = -66.0f;
    float hysteresisDb = 6.0f;
    double joinGapSeconds = 1.0;  // a shorter rest is part of the phrase
    double minSpanSeconds = 0.25; // a shorter burst is not a phrase
};

// The spans a stem is playing in, project seconds, ordered and not overlapping.
[[nodiscard]] std::vector<TimeSpan> activitySpans(const StemInput& stem, const ActivityConfig& config = {});

[[nodiscard]] SongOverview songOverview(const SongInput& song, const ActivityConfig& activity = {});

} // namespace avgen::music
