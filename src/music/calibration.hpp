#pragma once
// ADR-3211: the confidence a reader is told. The detectors' own numbers are margins (how far the winner stood over the
// runner-up), and a large margin is not often enough a right answer. Here a margin becomes the share of answers that were
// right on annotated songs when the detector gave that margin, so 0.8 means "right four times in five".
//
// This is applied where an answer is told (the agent tools), never where one is used: playback, the signals and the
// stored project keep the detectors' own numbers.

#include "analysis/analysis_track.hpp"

#include <string_view>

namespace avgen::music {

enum class Claim {
    Beats,           // the engine's beat times and its tempo
    BarLines,        // which of the engine's beats starts a bar
    SectionStart,    // a section's start, within half a second
    SectionLabel,    // "chorus", "drop": no annotated set tests these
    Key,             // the engine's exact key
    StructuralEvent, // a build, a drop or a break: tested on generated songs only
    StemRelation,    // "together", "alternating": tested on generated songs only
};

// At or above this an answer was right at least four times in five on songs that had no part in setting it.
inline constexpr double kHighConfidence = 0.8;

// The engine's own margin `raw` (0..1), as the share right. Never reaches kHighConfidence for a claim that has not
// earned it on annotated songs. Not a number: 0.
[[nodiscard]] double toldConfidence(Claim claim, double raw);

// A section start from Apple's analysis: it gives no margin, so the one measured share.
[[nodiscard]] double toldAppleSectionStart();

// Apple gives a key no margin either: the engine's own reading names the same key, or it does not. Agreement was right
// 85% of the time over every annotated song and 76% on the held ones, so it stops short of "high".
inline constexpr double kAppleKeyAgreed = 0.75;
inline constexpr double kAppleKeyAlone = 0.6;

// The project's beat clock: Beat This!'s own probabilities passed the test as they are, and a beat a person marked is
// certain; the engine's go through toldConfidence.
[[nodiscard]] double toldBeats(const analysis::TrackedGrid& grid, double raw);
[[nodiscard]] double toldBarLines(const analysis::TrackedGrid& grid, double raw);

} // namespace avgen::music
