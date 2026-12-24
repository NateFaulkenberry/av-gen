#pragma once

// ADR-3204: the answers a project keeps about its song, and the pure rules that choose them.
//
// Three sources can say where the beats, bars, sections and key are: the engine, Beat This! and Apple's analysis. The
// job `audio.analyze_song` asks them and keeps each raw answer in the analysis cache; `chooseAnswers` picks one source per
// answer by the ADR's order; `audio.use_analysis` writes the choice into the project as the `songAnalysis` block. With a
// block whose song hash is the loaded song's, the beat clock reads the stored beats (`gridFromStoredBeats`), so a project
// plays, seeks and renders the same on every Mac and in every future version of this program.
//
// Everything here is a pure function of its arguments: no engine, no clock, no files. Times and confidences are rounded
// once when an answer is made (`round4`), so a save and a reload give back the same values exactly.

#include "analysis/analysis_track.hpp"
#include "analysis/structure.hpp"
#include "core/error.hpp"
#include "music/providers/apple_music.hpp"
#include "music/providers/beat_this.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace avgen::music {

// Bounds on what a stored block may hold. A real song has a few thousand beats and dozens of sections; these are far
// above that and far below anything that is a problem to allocate, so a hostile file cannot make one.
inline constexpr std::size_t kMaxStoredBeats = 100000;
inline constexpr std::size_t kMaxStoredSections = 512;
inline constexpr std::size_t kMaxStoredKeyRanges = 512;
inline constexpr std::size_t kMaxStoredAlternatives = 8;
inline constexpr std::size_t kMaxStoredText = 1000; // a basis or a reason, in bytes
inline constexpr std::size_t kMaxStoredName = 200;  // a source, version, label or relation, in bytes

// What every stored answer says about itself.
struct AnswerFrom {
    std::string source;     // "beat-this", "apple" or "engine"
    std::string version;    // what made it, as the source reports it
    double confidence = 0.0; // 0..1
    std::string basis;      // what the confidence rests on, in plain words
    friend bool operator==(const AnswerFrom&, const AnswerFrom&) = default;
};

struct StoredBeats {
    AnswerFrom from;
    std::vector<double> times;     // seconds, ascending
    std::vector<double> downbeats; // seconds, ascending; empty when the source gives none (the engine)
    double bpm = 0.0;              // 60 over the median beat interval
    std::optional<int> beatsPerBar; // absent: not known, and `beatsPerBarNote` says why
    std::string beatsPerBarNote;
    friend bool operator==(const StoredBeats&, const StoredBeats&) = default;
};

struct StoredSection {
    std::string function; // `analysis::sectionFunctionName`
    std::string label;
    double start = 0.0;
    double end = 0.0;
    double labelConfidence = 0.0;
    double startConfidence = 0.0;
    int group = -1;
    int occurrence = 0;
    double energy = 0.0;
    double density = 0.0;
    friend bool operator==(const StoredSection&, const StoredSection&) = default;
};
struct StoredSections {
    AnswerFrom from;
    std::vector<StoredSection> list;
    friend bool operator==(const StoredSections&, const StoredSections&) = default;
};

struct StoredKeyRange {
    double start = 0.0;
    double end = 0.0;
    int tonic = 0; // 0 = C ... 11 = B
    bool minor = false;
    friend bool operator==(const StoredKeyRange&, const StoredKeyRange&) = default;
};
struct StoredKeyAlternative {
    int tonic = 0;
    bool minor = false;
    std::string relation;
    friend bool operator==(const StoredKeyAlternative&, const StoredKeyAlternative&) = default;
};
struct StoredKey {
    AnswerFrom from;
    std::vector<StoredKeyRange> ranges; // in time order; more than one means the key changes
    std::vector<StoredKeyAlternative> alternatives;
    friend bool operator==(const StoredKey&, const StoredKey&) = default;
};

// One answer, or the reason there is none. Exactly one of the two is set.
template <typename T>
struct Answer {
    std::optional<T> value;
    std::string reason;
    friend bool operator==(const Answer&, const Answer&) = default;
};

struct SongAnswers {
    std::string song;             // `analysis::songContentHash(...).hex()`
    double durationSeconds = 0.0; // of the song these answers are about; every time below is inside it
    Answer<StoredBeats> beats;
    Answer<StoredSections> sections;
    Answer<StoredKey> key;
    friend bool operator==(const SongAnswers&, const SongAnswers&) = default;

    // The `songAnalysis` block.
    [[nodiscard]] nlohmann::json toJson() const;
    // Strict: anything out of place refuses the whole block, naming where. Used for a block a tool or a snapshot hands in.
    [[nodiscard]] static Result<SongAnswers> fromJson(const nlohmann::json& block);
    // Lenient: a project file is never refused for this block. A part that cannot be read becomes "no answer" with the
    // reason, and says so in `problems`; a block that is not readable at all gives nothing.
    [[nodiscard]] static std::optional<SongAnswers> fromJsonLenient(const nlohmann::json& block,
                                                                    std::vector<std::string>& problems);
};

[[nodiscard]] double round4(double value);

// ---- choosing ---------------------------------------------------------------------------------------------------------

inline constexpr const char* kSourceBeatThis = "beat-this";
inline constexpr const char* kSourceApple = "apple";
inline constexpr const char* kSourceEngine = "engine";

// What the engine itself says, worked out by the caller from the analysis cache.
struct EngineAnswers {
    std::string version; // for the record, e.g. "engine, analyzers 3fa9c1d2e4b5"
    analysis::OfflineBeats beats; // the mix's own grid; empty when it found none
    std::optional<analysis::SongStructure> sections; // over the engine's own boundaries
    std::string sectionsReason;
    std::optional<StoredKey> key; // `from` filled in by the caller; absent when the song has no clear key
    std::string keyReason;
};

struct ChooseInputs {
    std::string song; // hex
    double durationSeconds = 0.0;
    EngineAnswers engine;
    // What each provider said, or why it did not. A provider that was not run says so in the reason.
    // Absent: not asked.
    std::optional<providers::Outcome<providers::beat_this::BeatThisResult>> beatThis;
    std::string beatThisVersion;
    std::optional<providers::Outcome<providers::apple::AppleAnalysis>> apple;
    std::string appleVersion;
    // The detector run again over the starts Apple gave (`appleSectionStarts`); absent when it was not, or failed.
    std::optional<analysis::SongStructure> sectionsOverApple;
    std::string sectionsOverAppleReason;
};

// A source that could have answered a part and did not, and why. Reported by the job and by audio.use_analysis.
struct PassedOver {
    std::string part;   // "beats", "sections", "key"
    std::string source;
    std::string reason;
    friend bool operator==(const PassedOver&, const PassedOver&) = default;
};

struct Chosen {
    SongAnswers answers;
    std::vector<PassedOver> passedOver;
};

// The ADR's order. Beats, bar lines and beats per bar: Beat This!, else the engine. Section starts: Apple, else the
// engine; their features, labels, groups and energy are the engine's over whichever starts were chosen. Key: Apple, else
// the engine. Apple's beats are never used. A source that is missing, failed or found nothing is passed over with its
// reason and never stops the others.
[[nodiscard]] Chosen chooseAnswers(const ChooseInputs& in);

// Apple's section starts, rounded as stored, ready for `StructureConfig::boundaries`. Empty when Apple gave none beyond
// the first (a one-section answer is no answer about boundaries).
[[nodiscard]] std::vector<double> appleSectionStarts(const providers::apple::AppleAnalysis& apple, double durationSeconds);

// ---- reading the stored answers --------------------------------------------------------------------------------------

// The beat clock's grid from stored beats: the beats, and the meter. The phrase length is `estimateMeter` over the mix's
// frames on these beats. The downbeat phase is the model's own bar lines when beats per bar is known (the commonest
// index modulo beats per bar among them, its confidence the share they hold), else `estimateMeter`'s.
struct StoredGrid {
    analysis::OfflineBeats beats;
    analysis::MeterEstimate meter;
    int beatsPerBar = 0; // 0: not known (the engine's 4 is assumed)
};
[[nodiscard]] StoredGrid gridFromStoredBeats(const StoredBeats& beats, std::span<const analysis::AnalysisFrame> frames,
                                             float binHz);

// The stored sections as the detector's own type, for the readers that take one.
[[nodiscard]] analysis::SongStructure structureFromStored(const StoredSections& sections, double durationSeconds,
                                                          double bpm);

// ---- the raw answers, as the analysis cache keeps them ------------------------------------------------------------------

[[nodiscard]] std::string serialiseBeatThis(const providers::beat_this::BeatThisResult& result);
[[nodiscard]] std::optional<providers::beat_this::BeatThisResult> deserialiseBeatThis(std::string_view bytes);
[[nodiscard]] std::string serialiseApple(const providers::apple::AppleAnalysis& result);
[[nodiscard]] std::optional<providers::apple::AppleAnalysis> deserialiseApple(std::string_view bytes);

// Key names the stored block and its readers use ("C#", "minor").
[[nodiscard]] const char* tonicName(int tonic);
[[nodiscard]] std::optional<int> tonicFromName(std::string_view name);
[[nodiscard]] std::string keyName(int tonic, bool minor); // "A minor"

} // namespace avgen::music
