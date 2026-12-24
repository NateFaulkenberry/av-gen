#pragma once

// ADR-3200 package G: how two sections of one song differ, and how they do not.
//
// A change is reported only when it is larger than the ordinary variation inside the two sections themselves (the
// spread of the same measure over short windows, the larger of the two sections'), and larger than a small floor for
// a measure that is steady all through. Everything else is listed as unchanged, so "nothing changed in brightness" is an
// answer, not an omission. Every value carries its unit.

#include "core/error.hpp"
#include "music/overview.hpp"
#include "music/types.hpp"

#include <optional>
#include <string>
#include <vector>

namespace avgen::music {

struct SectionChange {
    std::string what;     // "stem", "level", "brightness", "onset rate", "width", "low band", "mid band", "high band", "length"
    std::string subject;  // the stem's key for "stem", else empty
    std::string change;   // "enters", "leaves" for a stem; "up", "down", "same" otherwise
    std::optional<double> from; // absent for a stem
    std::optional<double> to;
    std::string unit;     // "dBFS", "Hz", "onsets/s", "side/mid", "dB", "s", "bars"
    // How much this measure moves inside the two sections on its own, in the same unit: the larger of the two sections'
    // spread over 2 s windows, and no less than the floor. A change is `|to - from|` over this.
    std::optional<double> ordinaryVariation;
    std::string text;     // one sentence, with the numbers
};

struct SectionsComparison {
    SectionInput a;
    SectionInput b;
    std::vector<SectionChange> changed;   // larger than the ordinary variation
    std::vector<SectionChange> unchanged; // measured, and not
    std::vector<Unavailable> unavailable; // not measured, and why
    Provenance provenance;
};

struct SectionsCompareConfig {
    ActivityConfig activity;
    double windowSeconds = 2.0; // the windows the ordinary variation is read over
    // The least a measure's variation is taken to be, so a section that is constant all through (a test tone) does not
    // make every difference a change.
    double minLevelDb = 1.0;
    double minBrightnessRatio = 0.10;   // of the brightness, as a fraction
    double minOnsetRate = 0.5;          // onsets per second
    double minWidth = 0.03;
    double minBandDb = 2.0;
    double minLengthRatio = 0.10;       // of the longer section, and at least one bar
    double stemShare = 0.5;             // a stem is "in" a section when it plays for at least this share of it
    double changeFactor = 1.0;          // a change is at least this many times the ordinary variation
    double fallbackBarSeconds = 2.0;
    double minGridConfidence = 0.4;
};

// Errors: no mix analysis, an unknown section id (naming those that exist), the same section twice, or a section of no length.
[[nodiscard]] Result<SectionsComparison> compareSections(const SongInput& song, const std::string& idA,
                                                         const std::string& idB,
                                                         const SectionsCompareConfig& config = {});

} // namespace avgen::music
