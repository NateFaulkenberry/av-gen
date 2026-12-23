#pragma once

// ADR-3200: how the stems relate (package D). It reports coincidence against chance, never cause.

#include "core/error.hpp"
#include "music/types.hpp"

#include <string>
#include <vector>

namespace avgen::music {

struct CompareConfig {
    double matchWindowSeconds = 0.030; // two onsets this close, after the lag, are together
    double maxLagSeconds = 0.250;      // how late one part may follow another
    std::size_t minOnsets = 12;        // fewer in either stem: "too little to say"
    // "together" needs `together - expectedByChance` at least this; a high share with a small gap is "same grid".
    float minAboveChance = 0.20f;
};

// Errors: an unknown stem key (naming what exists), fewer than two stems, an empty span. `keys` empty: every stem.
[[nodiscard]] Result<StemComparison> compareStems(const SongInput& song, const std::vector<std::string>& keys,
                                                  TimeSpan span, const CompareConfig& config = {});

} // namespace avgen::music
