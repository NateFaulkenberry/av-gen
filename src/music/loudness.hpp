#pragma once

// ADR-3200 package G: how loud a song is, by the standard measure (ITU-R BS.1770-4 / EBU R128, through libebur128).
//
// Background only: it reads decoded audio, never runs in playback, and publishes no signal. `measureLoudness` is pure:
// the same samples give the same numbers on every run.

#include "analysis/analysis_cache.hpp"
#include "audio/audio_file.hpp"
#include "core/error.hpp"
#include "music/types.hpp"

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::music {

struct LoudnessResult {
    // Each is absent when the audio is too short or too quiet for the measure to exist (integrated needs 400 ms above
    // -70 LUFS; short-term needs 3 s; range needs 3 s of gated blocks). Never 0 in their place.
    std::optional<double> integratedLufs;
    std::optional<double> shortTermMaxLufs; // the loudest 3 s window, read every 100 ms
    std::optional<double> rangeLu;          // EBU Tech 3342 loudness range
    // The highest sample, after 4x oversampling (BS.1770-4 Annex 2), over all channels, in dBTP. Absent for silence.
    std::optional<double> truePeakDbtp;
    double durationSeconds = 0.0;
    Provenance provenance;
    std::vector<Unavailable> unavailable;
};

// Called with 0..1 between blocks; returning false stops the work (the result is then an error "cancelled").
using LoudnessProgress = std::function<bool(double fraction)>;

// Interleaved float samples, `channels` 1 to 6. One channel is counted on both speakers, as BS.1770 says of a mono
// programme. An error names what was wrong (no samples, no sample rate, more channels than the standard weights).
[[nodiscard]] Result<LoudnessResult> measureLoudness(std::span<const float> interleaved, std::uint32_t channels,
                                                     std::uint32_t sampleRate,
                                                     const LoudnessProgress& progress = {});

[[nodiscard]] Result<LoudnessResult> measureLoudness(const audio::AudioFile& file,
                                                     const LoudnessProgress& progress = {});

// The small form for the analysis cache (ADR-3071), keyed on the song's own key and the measuring library's version, so
// a reading is made once per song. Never measures: a read of the cache.
[[nodiscard]] std::string serialiseLoudness(const LoudnessResult& result);
[[nodiscard]] std::optional<LoudnessResult> deserialiseLoudness(std::string_view bytes);
[[nodiscard]] Hash128 loudnessCacheKey(const Hash128& trackKey);
[[nodiscard]] std::optional<LoudnessResult> cachedLoudness(const Hash128& trackKey, analysis::AnalysisCache& cache);
void storeLoudness(const Hash128& trackKey, analysis::AnalysisCache& cache, const LoudnessResult& result);

} // namespace avgen::music
