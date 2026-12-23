#pragma once

// ADR-3200 package G: the things that happen in a song, found by rules and not by a model.
//
// Entrances and exits (a stem starts or stops playing), silences, builds, drops and breaks. Every event carries what it
// was found from, in plain words, and how sure the rule is; none is named by an instrument.
//
// The rules, in short (each number is in `EventsConfig`):
//   entrance / exit  a stem's activity spans (`activitySpans`) start or end; not at the very start or end of the song,
//                    and not when every stem goes quiet together (that is a silence);
//   silence          the whole mix stays under a floor for at least a second, inside the song;
//   build            several bars of RISING evidence from at least two independent readings -- onset rate, brightness,
//                    level, the low band leaving, a riser-like stem -- and it ends where the rise ends;
//   break            the low band and the level fall well under the song's usual and come back, for at least two bars.
//                    A fall that does not come back (a fade-out, an ending) is not a break;
//   drop             a build or a break comes before it, and then the low band and the level step up together and
//                    stay up for bars. A build that ends in nothing is a build with no drop: that drop is never reported.
//
// Works from the mix alone, and better with stems (entrances and exits, and the stems named inside a build or break,
// need them). Works in seconds when there is no usable beat: a "bar" is then `fallbackBarSeconds`.

#include "music/overview.hpp"
#include "music/types.hpp"

#include <string>
#include <vector>

namespace avgen::music {

enum class EventType : std::uint8_t { Entrance, Exit, Silence, Build, Drop, Break };
[[nodiscard]] const char* eventTypeName(EventType type); // "entrance", "exit", "silence", "build", "drop", "break"

struct MusicEvent {
    EventType type = EventType::Silence;
    TimeSpan span;                  // an instant (start == end) for an entrance, an exit and a drop
    std::vector<std::string> stems; // the stems it is about, by key
    Provenance provenance;          // kind Estimated (Measured for a silence); `basis` says what was seen
};

struct EventsConfig {
    ActivityConfig activity;       // what "a stem is playing" means
    double windowSeconds = 0.5;    // the mix is read in windows this long
    double fallbackBarSeconds = 2.0; // a bar, when there is no usable beat (a 4/4 bar at 120 BPM)
    double minGridConfidence = 0.4;  // the tracker's confidence under which its grid is not used for bars

    double edgeGraceSeconds = 0.25;  // an entrance this near the start, or an exit this near the end, is not one
    double silenceFloorDb = -60.0;   // the mix is silent under this ...
    double minSilenceSeconds = 1.0;  // ... for at least this long

    // A reading counts as rising when its smoothed slope (a straight line through 2.5 s of windows) is at least this.
    double levelRiseDbPerS = 0.30;
    double brightnessRisePerS = 0.03;  // fraction of itself per second (3 %/s)
    double onsetRiseRelative = 0.03;   // fraction of itself per second, and ...
    double onsetRiseMinPerS = 0.30;    // ... at least this many onsets per second per second
    double bassFallDbPerS = 0.30;      // the low band leaving, counted only while the level is not falling
    double riserStemDbPerS = 0.25;     // a stem that swells: its level and brightness both rising, and few onsets
    double riserStemMaxOnsetsPerS = 2.0;
    int minReadings = 2;               // independent readings that must agree
    double minBuildBars = 3.0;
    double minBuildRiseDb = 3.0;       // the level at the end of a build is this far over the level at its start
    double maxBuildStepShare = 0.6;    // no one second may hold more than this share of the rise: a ramp, not a step
    double maxBuildBars = 16.0;        // a longer rise is looked into for the build inside it; a build is rarely longer
    double mergeGapSeconds = 1.5;      // rises closer than this are one build

    double breakBassDb = 9.0;          // the low band this far under its usual (the 75th percentile) ...
    double breakLevelDb = 3.0;         // ... with the level falling by this much as it goes
    double minBreakBars = 2.0;
    double returnWithinDb = 5.0;       // "comes back": within this of the usual low band for the bars after

    double dropBassStepDb = 6.0;       // the low band steps up by this ...
    double dropLevelStepDb = 2.0;      // ... and the level by this ...
    double dropSustainBars = 2.0;      // ... and holds for this many bars
    double dropSearchBars = 1.0;       // the step may come this close either side of where the build or break ends
};

struct EventsResult {
    std::vector<MusicEvent> events; // in time order; at one time, by type
    double barSeconds = 0.0;        // what a "bar" was taken to be
    bool barsFromBeatGrid = false;
    std::vector<Unavailable> unavailable;
};

// Only the silences, from a scan of the mix's frames (cheap: no stems, no windows). `findEvents` starts from these, then
// folds the entrances and exits at their edges into them.
[[nodiscard]] std::vector<MusicEvent> findSilences(const SongInput& song, const EventsConfig& config = {});

[[nodiscard]] EventsResult findEvents(const SongInput& song, const EventsConfig& config = {});

} // namespace avgen::music
