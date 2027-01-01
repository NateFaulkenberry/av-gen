#pragma once

// The Audio tab's logic half, ImGui-free (ADR-2427; plan Phase E, E-7).
//
// Reads: `audio.list_stems` (the stems), `audio.get_analysis` (the meters, polled at 10 Hz), `sequence.get_state` (the
// main track) and `document.get {project}` (the feeds, the tempo override and its anchor: no lighter read has them).
// Writes: `document.patch {project}` block by block (ADR-2397), built here as RFC 6902 operations that open with a
// `test` of the value being replaced, so an edit made from a stale read is refused whole instead of landing on
// another row. The index of a stem is its place in `assets.stems`, which is the order `audio.list_stems` answers in.
//
// Nothing here talks to the engine; document_edit.hpp does.

#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::edit {

// ---- stems -----------------------------------------------------------------------------------------------------------

inline constexpr std::array<const char*, 5> kStemRoles = {"drums", "bass", "synth", "vocal", "other"};
inline constexpr double kMinGainDb = -24.0; // analysis::kMinTrimDb
inline constexpr double kMaxGainDb = 24.0;
inline constexpr double kMinTempoBpm = 20.0; // audio::kMinPlausibleBpm .. kMaxPlausibleBpm; the engine's refusal is the rule
inline constexpr double kMaxTempoBpm = 400.0;

struct StemRow {
    std::size_t index = 0; // its place in `assets.stems`
    std::string key;
    std::string label;
    std::string role = "other";
    double offsetSeconds = 0.0;
    double gainDb = 0.0;
    std::string file; // the file's name, for the row
    bool analysed = false;
    bool silent = false;
    double durationSeconds = 0.0;
    int signalCount = 0;
    std::string diagnostic; // the first warning or error the analysis found, else empty
    friend bool operator==(const StemRow&, const StemRow&) = default;
};

[[nodiscard]] std::vector<StemRow> parseStems(const nlohmann::json& listStemsResult);

// A stem key from a file name: lower case, [a-z0-9_]+, unique among `taken` ("Kick Drum.wav" -> "kick_drum", then
// "kick_drum_2"). "stem" when nothing usable is left.
[[nodiscard]] std::string stemKeyFromFile(const std::string& path, const std::vector<StemRow>& taken);

[[nodiscard]] double clampGainDb(double db);

// ---- meters ----------------------------------------------------------------------------------------------------------

inline constexpr std::array<const char*, 5> kBandNames = {"bass", "low mid", "mid", "high mid", "treble"};

struct Meters {
    bool hasAudio = false;
    bool hasFrame = false;
    std::array<float, 5> bands{};
    float rms = 0.0f;
    float peak = 0.0f;
    double peakHold = 0.0; // ADR-3445: seconds the shown peak stays where it is
    double tempoBpm = 0.0;
    double beatPhase = 0.0;
    double timeSeconds = 0.0;
    // Where the playhead is in musical time (the analysis's `musical` block): what "detect" resolved the meter to.
    int beatsPerBar = 0;
    int phraseBars = 0;
    int downbeatBeat = 0;
    bool downbeatDetected = false; // from the analysis, rather than pinned or the default
    bool phraseDetected = false;
};
// "meter 4 beats a bar, 8-bar phrases (detected), downbeat on beat 1 (not detected)"; empty when the analysis has no meter yet.
[[nodiscard]] std::string meterText(const Meters& m);
[[nodiscard]] Meters parseMeters(const nlohmann::json& analysisResult);

// A meter bar: rises at once, falls at `fallPerSecond` (a bar that follows a 10 Hz poll without flicker).
[[nodiscard]] float meterStep(float shown, float target, double dtSeconds);
[[nodiscard]] Meters meterStep(const Meters& shown, const Meters& target, double dtSeconds);

// ---- the main track, the feeds and the tempo --------------------------------------------------------------------------

struct MainTrack {
    bool hasAudio = false;
    std::string file;
    double durationSeconds = 0.0;
    int beatCount = 0;
    double tempoBpm = 0.0;
    std::string tempoSource;
    std::string setAside; // the project's song while a live input has set it aside (its file name)
};
[[nodiscard]] MainTrack parseMainTrack(const nlohmann::json& sequenceStateResult);

// The feeds the project names, by feed name ("beat", "levels"...), the tempo override and the beat anchor: what
// `audio.get_feeds` says (ADR-2434), not the whole document.
struct AudioDocument {
    std::map<std::string, std::string, std::less<>> feeds; // value as written: "stem.<key>" or "role.<role>"
    bool hasTempo = false;
    double tempoBpm = 0.0;
    std::optional<double> anchor;
};
[[nodiscard]] AudioDocument parseAudioFeeds(const nlohmann::json& audioGetFeedsResult);

// The feeds, in the order the tab lists them, with what each one drives.
struct FeedInfo {
    const char* name;
    const char* label;
    const char* what;
};
inline constexpr std::array<FeedInfo, 8> kFeeds = {{
    {"beat", "Beat", "the beat clock and its events"},
    {"hits", "Hits", "the onsets that become hits"},
    {"low", "Low hits", "the low-register hits"},
    {"onset", "Onsets", "the onset hits"},
    {"levels", "Levels", "the level signals and the response"},
    {"history", "History", "the audio history trail"},
    {"historySpectrum", "Spectrum history", "the spectrum trail"},
    {"historyOnsets", "Onset history", "the onset trail"},
}};

// A feed's choices: "audio" (the mix), each stem, each role. The value is what the document writes ("audio" is never
// written: choosing it removes the feed).
struct FeedChoice {
    std::string value; // "audio", "stem.<key>", "role.<role>"
    std::string label; // "Mix", "Drums (drums)", "Any drums"
};
[[nodiscard]] std::vector<FeedChoice> feedChoices(const std::vector<StemRow>& stems);
// The label of a document value among the choices ("Mix" for an absent feed, the raw value if it names nothing known).
[[nodiscard]] std::string feedLabel(const std::string& value, const std::vector<StemRow>& stems);
// The feeds that name a stem, for the stem's row ("beat, levels").
[[nodiscard]] std::string feedsOfStem(const AudioDocument& doc, const std::string& key);

// ---- the writes: RFC 6902 operations ---------------------------------------------------------------------------------

// One field of one stem: "gainDb", "offset", "role" or "label". The `test` operation first pins the key at that place,
// so a stale index is refused rather than written onto another stem.
[[nodiscard]] nlohmann::json stemFieldPatch(std::size_t index, const std::string& key, const std::string& field,
                                            const nlohmann::json& value);
// A feed: `value` "audio" (or empty) removes it when it is there, anything else sets it.
[[nodiscard]] nlohmann::json feedPatch(const AudioDocument& doc, const std::string& feed, const std::string& value);
// The tempo override. `bpm` sets it (source "user", the anchor kept); `useDetected` clears the override and its anchor.
[[nodiscard]] nlohmann::json tempoPatch(const AudioDocument& doc, double bpm);
[[nodiscard]] nlohmann::json clearTempoPatch(const AudioDocument& doc);
// The beat anchor (seconds, 0 or more); the override must already exist (the engine refuses an anchor without one).
[[nodiscard]] nlohmann::json anchorPatch(const AudioDocument& doc, double seconds);

[[nodiscard]] std::string fileName(const std::string& path);

} // namespace avgen::ui::edit
