#pragma once

// ADR-3200 package F: the tools that let an agent see a whole song.
//
//   audio.analyze_song      finds the song's sections as a CPU job (never on the audio or render thread)
//   audio.get_song_overview tempo, sections, and what each stem does, from finished analysis; starts nothing
//   audio.get_timeline      named features over a range, for the mix or stems
//   audio.compare_stems     how stems line up, against the chance level
//   audio.set_feeds         which source drives the beat, hits, levels and history (checked, undoable)
//   audio.apply_sections    writes the found sections into the project as one undoable step
//
// The reads change nothing, publish no signal and start no job: with these tools deleted, playback is the same.

#include "ai/tool_api.hpp"
#include "analysis/analysis_cache.hpp"
#include "analysis/analysis_track.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <string>

namespace avgen::ai {

void registerMusicTools(ToolRegistry& registry);

// What the section-finding job's worker does. It takes shared pointers and a cache by reference and touches no engine,
// so it is safe on any thread. `value` is the job's result; `cancelled` means nothing was stored.
struct SectionsJobResult {
    nlohmann::json value;
    bool cancelled = false;
};
[[nodiscard]] SectionsJobResult runSectionsJob(std::shared_ptr<const analysis::AnalysisTrack> track, const Hash128& trackKey,
                                               analysis::AnalysisCache& cache, const std::function<bool()>& cancelled,
                                               const std::function<void(double, const std::string&)>& progress);

} // namespace avgen::ai
