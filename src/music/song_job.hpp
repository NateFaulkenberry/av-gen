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
    std::string from; // "sectionTimeline", "structure", "analysis", or "none"
    std::string reason; // for "none"
};
// The project's `sectionTimeline`, else its `structure`, else `found`: the order `directing::time_ref` reads them in.
[[nodiscard]] SectionsForReader sectionsFor(const seq::Sequence& sequence, const std::optional<SectionsResult>& found);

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

} // namespace avgen::music
