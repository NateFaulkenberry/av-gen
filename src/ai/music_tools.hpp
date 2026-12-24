#pragma once

// ADR-3200 package F: the tools that let an agent see a whole song.
//
//   audio.analyze_song      finds the beats, sections, key and loudness as a CPU job (never on the audio or render thread)
//   audio.get_song_overview tempo, sections, and what each stem does, from finished analysis; starts nothing
//   audio.get_timeline      named features over a range, for the mix or stems
//   audio.find_events       entrances, exits, silences, builds, drops and breaks, by rules
//   audio.compare_sections  what changed between two sections, and what did not
//   audio.compare_stems     how stems line up, against the chance level
//   audio.set_feeds         which source drives the beat, hits, levels and history (checked, undoable)
//   audio.apply_sections    writes the found sections into the project as one undoable step
//   audio.use_analysis      stores the chosen beats, sections and key in the project as one undoable step (ADR-3204)
//
// The reads change nothing, publish no signal and start no job: with these tools deleted, playback is the same.

#include "ai/tool_api.hpp"
#include "analysis/analysis_cache.hpp"
#include "analysis/analysis_track.hpp"
#include "audio/audio_file.hpp"
#include "music/song_job.hpp"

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


// The whole job: the sections, the key and the loudness, each only if it is not already in the cache (a part that
// fails is reported with its reason and the others are kept). `value` has the sections' answer and `parts`.
// `audio` is the decoded mix (null: the key and loudness are unavailable, and say why).
//
// ADR-3204: it also asks the providers (Beat This!, Apple's analysis; fakes in tests), keeps their raw answers in the
// cache, and says in `parts` which source answered each part and why another did not. `songHash` zero: a provider's
// answer is used but not kept.
struct SongJobInput {
    std::shared_ptr<const analysis::AnalysisTrack> track;
    Hash128 trackKey;
    std::shared_ptr<const audio::AudioFile> audio;
    music::HarmonyPlan harmony;
    Hash128 songHash;
    music::SongProviders providers;
    std::string engineVersion;
};
[[nodiscard]] SectionsJobResult runSongJob(const SongJobInput& input, analysis::AnalysisCache& cache,
                                           const std::function<bool()>& cancelled,
                                           const std::function<void(double, const std::string&)>& progress);

} // namespace avgen::ai
