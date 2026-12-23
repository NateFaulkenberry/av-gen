#pragma once

// ADR-3200: song intelligence -- what the finished whole-song analysis says about the SONG, for an agent to read.
//
// Everything in `music/` reads analysis that already exists (the mix's `AnalysisTrack`, each stem's `StemTrack`, the
// beat clock's grid) and returns values. It never runs on the audio or render thread, publishes no signal, and changes
// nothing a scene plays: with this folder deleted, playback is the same.
//
// Rules every function here keeps:
//   - pure: the same input gives the same output on every run; no clock, no rng, no engine, no globals;
//   - times are PROJECT seconds. A stem frame's own time plus `StemInput::offsetSeconds` is project time;
//   - spans are half-open [start, end);
//   - nothing is invented: a value that cannot be given is absent and named in `Unavailable`, never 0;
//   - a stem is described by what it does, under the artist's own key, label and role; no function names an instrument.

#include "analysis/analysis_track.hpp"
#include "analysis/stem_analysis.hpp"
#include "analysis/structure.hpp"
#include "audio/source_role.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace avgen::music {

// ---- where a value comes from ---------------------------------------------------------------------------------------

enum class ValueKind : std::uint8_t {
    Measured,  // a defined calculation on the audio
    Estimated, // an algorithm's best answer; can be wrong
    Model,     // a trained model's output
    Stated,    // a person said so
    Default,   // nobody measured or said it: the engine's assumption
};
[[nodiscard]] const char* valueKindName(ValueKind kind); // "measured", "estimated", "model", "stated", "default"

struct Provenance {
    ValueKind kind = ValueKind::Estimated;
    std::string source = "engine";
    // 0..1 as the source reports it, or absent when the source gives none. A rule-based margin, not a probability.
    std::optional<float> confidence;
    std::vector<std::string> basis;    // the evidence, in short
    std::vector<double> alternatives;  // other plausible values, in the value's own unit (half tempo)
};

struct Unavailable {
    std::string what;   // the field's name in the result
    std::string reason; // one sentence a person can act on
};

struct TimeSpan {
    double start = 0.0;
    double end = 0.0;
    [[nodiscard]] double seconds() const { return end - start; }
    friend bool operator==(const TimeSpan&, const TimeSpan&) = default;
};

// ---- what the functions read ----------------------------------------------------------------------------------------

struct StemInput {
    std::string key;
    std::string label;
    audio::SourceRole role = audio::SourceRole::Other;
    double offsetSeconds = 0.0;
    std::shared_ptr<const analysis::StemTrack> track; // null: the stem could not be analysed
};

struct SectionInput {
    std::string id;    // stable within one result: "s1", "s2", ... in time order
    std::string label; // a person's label, else the type or function name
    double start = 0.0;
    double end = 0.0;
    std::optional<float> confidence; // of the label; absent for a section a person made
    std::optional<float> startConfidence;
    int group = -1;     // sections with the same group are the same music; -1: none found
    int occurrence = 0; // 0 for the first time that material appears
    ValueKind kind = ValueKind::Estimated;
};

struct SongInput {
    std::shared_ptr<const analysis::AnalysisTrack> mix;
    double durationSeconds = 0.0;
    analysis::TrackedGrid grid; // the project's beat clock (ADR-1581), its times in project seconds
    analysis::Meter meter;      // as the engine resolves it
    bool beatsPerBarStated = false;
    std::vector<StemInput> stems;
    std::vector<SectionInput> sections; // empty: none known
};

// ---- the overview ---------------------------------------------------------------------------------------------------

struct StemSummary {
    std::string key;
    std::string label;
    audio::SourceRole role = audio::SourceRole::Other;
    // The spans the stem is playing in, by `activitySpans`' rule. `activeShare` is their total over the song's length.
    std::vector<TimeSpan> active;
    float activeShare = 0.0f;
    std::optional<double> firstEntry;
    std::optional<double> lastExit;
    // Over the active spans only: a stem that plays for a minute is not "quiet and sparse" for the three it rests.
    std::optional<float> onsetsPerSecond;
    std::optional<float> brightnessHz;
    std::optional<float> meanRmsDb;
    std::optional<float> peakRmsDb;
    std::string note; // why nothing was measured, when nothing was
};

struct SectionSummary {
    SectionInput section;
    float energy = 0.0f;       // `SpanProfile::energy`, not rescaled
    float onsetsPerSecond = 0.0f;
    float brightnessHz = 0.0f;
    std::optional<double> bars; // absent without a beat grid
    std::vector<std::string> activeStems; // stems active for at least half the section, in project order
    std::vector<std::string> entering;    // active here, not in the section before
    std::vector<std::string> leaving;     // active in the section before, not here
};

struct SongOverview {
    double durationSeconds = 0.0;
    std::optional<double> tempoBpm;
    Provenance tempo;
    int beatsPerBar = 4;
    Provenance meter; // `Default` unless a person set it: the engine does not detect it
    std::vector<SectionSummary> sections;
    std::vector<StemSummary> stems;
    std::vector<Unavailable> unavailable;
};

// ---- timelines ------------------------------------------------------------------------------------------------------

enum class Resolution : std::uint8_t { Seconds, Beat, Bar, Section };

struct TimelineRequest {
    std::vector<std::string> sources;  // "mix" or "stem.<key>"
    std::vector<std::string> features; // `timelineFeatures()`
    double start = 0.0;
    double end = 0.0;                  // 0 with start 0: the whole song
    Resolution resolution = Resolution::Seconds;
    double stepSeconds = 1.0;          // `Seconds` only
    std::size_t maxPoints = 400;       // over all series together
};

struct TimelineSeries {
    std::string source;
    std::string feature;
    std::string unit;
    // One per window. A window with no frames, or where the feature means nothing (brightness of silence), is absent.
    std::vector<std::optional<float>> mean;
    std::vector<std::optional<float>> max; // so a short peak inside a long window is not hidden
};

struct Timeline {
    std::vector<TimeSpan> windows; // shared by every series
    Resolution resolution = Resolution::Seconds; // what was used
    // Set when the request asked for more than `maxPoints`: the windows were joined in groups of `joined`, so the whole
    // span is still covered. A caller that wants detail asks for a shorter span.
    std::size_t joined = 1;
    std::vector<TimelineSeries> series;
    std::vector<Unavailable> unavailable;
};

// ---- stems against each other ---------------------------------------------------------------------------------------

struct StemPair {
    std::string a;
    std::string b;
    double overlapSeconds = 0.0; // both active
    // Of the onsets of the stem with fewer of them, the share with an onset of the other within the match window, after
    // the pair's typical lag is removed; and the same share when one stem's onsets are moved to other places on the
    // same rhythmic grid. The gap between the two is the finding: two parts on one grid line up without either
    // following the other.
    std::optional<float> together;
    std::optional<float> expectedByChance;
    std::optional<double> lagMs;       // b after a; the median over matched onsets
    std::optional<double> lagSpreadMs; // half the interquartile range
    // How often one starts as the other stops: the share of `a`'s and `b`'s activity that is alternating phrases.
    std::optional<float> alternation;
    std::vector<std::string> sharedBands; // bands where both carry a large share of their energy at the same time
    std::string relation; // "together", "alternating", "same grid", "unrelated", "too little to say"
    Provenance provenance;
};

struct StemContrast {
    std::string stem;
    std::string what; // "enters", "exits", "gets busier", "gets sparser", "gets brighter", "gets darker"
    double at = 0.0;
};

struct StemComparison {
    TimeSpan span;
    std::vector<StemPair> pairs;
    std::vector<StemContrast> contrasts;
    std::vector<Unavailable> unavailable;
};

} // namespace avgen::music
