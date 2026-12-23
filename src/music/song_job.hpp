#pragma once

// ADR-3200: finding a song's sections with no window open, and keeping the answer (package E).
//
// `detectSections` is `analysis::detectStructure` behind the analysis cache (ADR-3071). It is what a background job's
// worker runs: it takes what it needs by value or shared pointer and touches no engine. `sectionsFor` decides which
// sections a reader sees: the ones a person has edited or the project already holds always win.

#include "analysis/analysis_cache.hpp"
#include "core/error.hpp"
#include "music/types.hpp"
#include "seq/sequence.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>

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

} // namespace avgen::music
