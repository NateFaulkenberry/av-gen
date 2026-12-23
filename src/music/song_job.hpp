#pragma once

// ADR-3200: finding a song's sections with no window open, and keeping the answer (package E).
//
// `detectSections` is `analysis::detectStructure` behind the analysis cache (ADR-3071). It is what a background job's
// worker runs: it takes what it needs by value or shared pointer and touches no engine. `sectionsFor` decides which
// sections a reader sees: the ones a person has edited or the project already holds always win.

#include "analysis/analysis_cache.hpp"
#include "audio/audio_file.hpp"
#include "core/error.hpp"
#include "music/harmony.hpp"
#include "music/loudness.hpp"
#include "music/providers/apple_music.hpp"
#include "music/providers/beat_this.hpp"
#include "music/song_answers.hpp"
#include "music/types.hpp"
#include "seq/sequence.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace avgen::music {

// Called between stages with 0..1 and what is happening in plain words. Returning false stops the work.
using JobProgress = std::function<bool(double fraction, const std::string& phase)>;

struct SectionsResult {
    std::optional<analysis::SongStructure> structure; // absent: the song has none we can find
    std::string reason;                               // why, when absent
    bool cancelled = false;
    bool fromCache = false;
};

// `trackKey` is `Engine::trackKey()`; zero means nothing is read from or written to the cache. A song with no sections
// to find (too few beats) is an answer, not an error, and is cached as one.
[[nodiscard]] SectionsResult detectSections(std::shared_ptr<const analysis::AnalysisTrack> track,
                                            const Hash128& trackKey, analysis::AnalysisCache& cache,
                                            const JobProgress& progress = {},
                                            const analysis::StructureConfig& config = {});

// The stored answer, or nothing when it has not been worked out. Never analyses.
[[nodiscard]] std::optional<SectionsResult> cachedSections(const Hash128& trackKey, analysis::AnalysisCache& cache,
                                                           const analysis::StructureConfig& config = {});

struct SectionsForReader {
    std::vector<SectionInput> sections;
    std::string from; // "sectionTimeline", "structure", "stored", "analysis", or "none"
    std::string reason; // for "none"
};
// The project's `sectionTimeline`, else its `structure`, else `found`: the order `directing::time_ref` reads them in.
// ADR-3204: the sections the project stored come after its own and before the cache's ("stored").
[[nodiscard]] SectionsForReader sectionsFor(const seq::Sequence& sequence, const std::optional<SectionsResult>& found,
                                            const std::optional<analysis::SongStructure>& stored = std::nullopt);

// ---- the other parts of the song job (package N) ----------------------------------------------------------------------
//
// The job finds three things, each kept in the analysis cache on its own: the sections (above), the key (the small
// chroma track of harmony.hpp) and the loudness. Each part is a function of decoded audio, the cache and a progress
// callback, and touches no engine, so another source of the same answer can be slotted in beside it. A part that fails
// says why and leaves the others as they were.

enum class PartState : std::uint8_t {
    Cached,      // already in the cache: nothing was done
    Done,        // worked out and stored
    Unavailable, // could not be worked out; `reason` says why and what to do
    Cancelled,   // the job was stopped before it finished; nothing was stored for this part
};
[[nodiscard]] const char* partStateName(PartState state); // "cached", "done", "unavailable", "cancelled"

struct PartOutcome {
    PartState state = PartState::Unavailable;
    std::string reason;
};

// What the key is heard from: the stems that are not drums when their roles are known and none is shifted in time
// (`harmonicStemKeys`), else the mix. `sourceKey` is what the cache keys the chroma on ("mix", or "stems: a, b").
struct HarmonyPlan {
    std::string sourceKey = "mix";
    std::vector<std::pair<std::string, std::filesystem::path>> stems; // key, file; empty: hear the mix
};
// `stemFiles` maps each stem's key to its file. A stem with no file known is left out; a stem with an offset sends the
// plan back to the mix (its chroma frames would not line up with the others).
[[nodiscard]] HarmonyPlan planHarmony(const SongInput& song,
                                      const std::vector<std::pair<std::string, std::filesystem::path>>& stemFiles);

// The stored chroma for this plan (or the mix's, when the job fell back to it). Never analyses.
[[nodiscard]] std::optional<ChromaTrack> cachedKeyChroma(const HarmonyPlan& plan, const Hash128& trackKey,
                                                         analysis::AnalysisCache& cache);
[[nodiscard]] PartOutcome findKeyPart(const HarmonyPlan& plan, const std::shared_ptr<const audio::AudioFile>& mix,
                                      const Hash128& trackKey, analysis::AnalysisCache& cache,
                                      const JobProgress& progress = {});
[[nodiscard]] PartOutcome measureLoudnessPart(const std::shared_ptr<const audio::AudioFile>& mix,
                                              const Hash128& trackKey, analysis::AnalysisCache& cache,
                                              const JobProgress& progress = {});

// ---- the providers' step (ADR-3204) ----------------------------------------------------------------------------------
//
// Beat This! and Apple's analysis are optional sources of the song's beats, sections and key. Each is a function the job
// calls once with the decoded song, plus a version string; the real ones are built in one small file of the app, and the
// tests pass fakes. A provider's raw answer is kept in the analysis cache by the song's content hash and the provider's
// version, so a second analysis of the same audio asks nobody. A failure, a timeout or a cancel is never kept.

template <typename T>
struct ProviderSlot {
    // What answers: "beat_this 1.1.0 final0, Core ML float32 (cpu), <checksum>" or the helper's version and the macOS
    // build. Fails, with the reason, when the provider cannot answer on this machine at all (not installed, macOS too
    // old); then `run` is never called and nothing is cached. Cheap: no model is loaded and no audio is read.
    std::function<providers::Outcome<std::string>()> version;
    std::function<providers::Outcome<T>(const audio::AudioFile&, const providers::RunControl&)> run;
};

struct SongProviders {
    ProviderSlot<providers::beat_this::BeatThisResult> beatThis;
    ProviderSlot<providers::apple::AppleAnalysis> apple;
};

template <typename T>
struct ProviderAnswer {
    providers::Outcome<T> outcome = providers::unavailable("it was not asked");
    std::string version;
    bool fromCache = false; // the answer was in the cache; nothing ran
    bool unavailableHere = false; // the version could not be had: nothing is left to try on this machine
};

// The song's identity for keys: `analysis::songContentHash(audio)`.
[[nodiscard]] Hash128 providerCacheKey(std::string_view kind, const Hash128& songHash, std::string_view version);

// Asks the provider, or reads its kept answer. With `allowRun` false nothing is run: a missing answer is "not kept".
// `audio` may be null (the song is not loaded): then only a kept answer can be had.
[[nodiscard]] ProviderAnswer<providers::beat_this::BeatThisResult>
askBeatThis(const ProviderSlot<providers::beat_this::BeatThisResult>& slot, const Hash128& songHash,
            const std::shared_ptr<const audio::AudioFile>& audio, analysis::AnalysisCache& cache,
            const providers::RunControl& control, bool allowRun = true);
[[nodiscard]] ProviderAnswer<providers::apple::AppleAnalysis>
askApple(const ProviderSlot<providers::apple::AppleAnalysis>& slot, const Hash128& songHash,
         const std::shared_ptr<const audio::AudioFile>& audio, analysis::AnalysisCache& cache,
         const providers::RunControl& control, bool allowRun = true);

// What `chooseAnswers` needs, read from the cache alone (nothing runs). `sectionsFound` is false when the engine's own
// sections were never looked for in this song: `audio.analyze_song` has not run.
struct SongAnalysisContext {
    std::shared_ptr<const analysis::AnalysisTrack> track;
    Hash128 trackKey;
    Hash128 songHash;
    double durationSeconds = 0.0;
    HarmonyPlan harmony;
    std::string engineVersion;
};
struct Gathered {
    ChooseInputs inputs;
    bool sectionsFound = false;
    // Nothing is left to try: the answer is kept, or the provider cannot answer on this machine at all. A provider that
    // failed last time, or was never asked, is not settled: asking again may work.
    bool beatThisSettled = false;
    bool appleSettled = false;
    bool sectionsOverAppleSettled = true; // false: Apple answered and its starts have not been given labels yet
};
[[nodiscard]] Gathered gatherFromCache(const SongAnalysisContext& context, const SongProviders& providers,
                                       analysis::AnalysisCache& cache);

// The engine's own key as a stored answer: one range over the whole song (its per-section guesses are not a key change
// anyone should build on). Absent, with the reason in `why`, when the song has no clear key.
[[nodiscard]] std::optional<StoredKey> engineKeyAnswer(const KeyEstimate& whole, const std::string& engineVersion,
                                                       double durationSeconds, std::string& why);

} // namespace avgen::music
