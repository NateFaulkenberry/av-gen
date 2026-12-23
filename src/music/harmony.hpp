#pragma once

// ADR-3200 package G: which key the music is in, for the whole song and for each section.
//
// Why a pass of its own. The analysis keeps a 2048-point spectrum per hop, whose bins are 23 Hz apart at 48 kHz. A
// semitone at A2 (110 Hz) is 6.5 Hz wide, at A3 13 Hz, so under about 400 Hz the stored spectra cannot tell one pitch
// class from its neighbour, and that is where a song's bass notes, which say the most about its key, live. So the
// chroma here is computed from the decoded audio with a window 8 times longer (about 0.34 s, bins of 3 Hz), once, in the
// background, and kept as a small track of one 12-number frame per half second. `computeChroma` must never run in
// playback; everything else here reads that small track and is pure.
//
// What it does not claim: a key is an estimate (`ValueKind::Estimated`) from correlating the song's pitch-class
// profile with a scale template, and it always names the best key when there are notes to hear; how sure it is lives in
// the confidence, and the relative and parallel keys are always listed. "No clear key" is only for no pitched sound.

#include "analysis/analysis_cache.hpp"
#include "audio/audio_file.hpp"
#include "music/types.hpp"

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::music {

// ---- chroma ---------------------------------------------------------------------------------------------------------

struct ChromaConfig {
    double hopSeconds = 0.5; // one output frame per this
    // The window is 16384 samples (8192 under 32 kHz), half overlapped: 0.34 s at 48 kHz, bins 3 Hz wide.
    int whiteningBins = 21;  // a running median over this many bins of the log-frequency spectrum (five to a semitone)
                             // is taken off, which removes drums and noise and leaves the notes
    int octaves = 4;         // C2 up this many octaves are folded into the twelve pitch classes
    double validShare = 0.05;// a window quieter than this share of the loudest (in whitened energy) does not count
};

struct ChromaTrack {
    double hopSeconds = 0.5;
    // How far the music's tuning sits from A = 440 Hz, in cents (-40..+40), as found over the whole song and already
    // removed from the frames.
    double tuningCents = 0.0;
    // Frame i covers [i * hopSeconds, (i + 1) * hopSeconds). Pitch classes C, C#, ... B: the sum of the profiles of the
    // windows in it, each profile adding to 1, so a frame of silence is all zero and a frame counts for the number of
    // windows it holds. Two tracks add (`mergeChroma`).
    std::vector<std::array<float, 12>> frames;
    // Per frame, how far the strongest note stands above the spectrum around it (the whitened peak, in log units): the
    // evidence that there is pitched sound there at all.
    std::vector<float> pitched;
    std::string source; // "mix", or "stems: a, b" -- what was heard

    [[nodiscard]] double durationSeconds() const { return hopSeconds * static_cast<double>(frames.size()); }
    friend bool operator==(const ChromaTrack&, const ChromaTrack&) = default;
};

// Background only. `mono` is one channel of decoded audio; an empty or too short input gives an empty track.
// `progress` is called with 0..1 now and then; returning false stops the work and gives an empty track.
using ChromaProgress = std::function<bool(double fraction)>;
[[nodiscard]] ChromaTrack computeChroma(std::span<const float> mono, std::uint32_t sampleRate,
                                        const ChromaConfig& config = {}, const ChromaProgress& progress = {});
[[nodiscard]] ChromaTrack computeChroma(const audio::AudioFile& file, const ChromaConfig& config = {},
                                        const ChromaProgress& progress = {});

// Several sources heard as one: the frames add. Tracks of different lengths add over the shorter overlap and keep the
// longer one's tail; tuning is the frame-weighted mean.
[[nodiscard]] ChromaTrack mergeChroma(const std::vector<ChromaTrack>& tracks, std::string source);

// Which stems to hear for harmony: every stem that is not drums, when the artist has said what the stems are (any
// role but `other`). Empty when roles are not known or there are no stems: hear the mix. A stem with no track is left out.
[[nodiscard]] std::vector<std::string> harmonicStemKeys(const SongInput& song);

// The small track for the analysis cache (ADR-3071): a few kilobytes for a four-minute song.
[[nodiscard]] std::string serialiseChroma(const ChromaTrack& track);
[[nodiscard]] std::optional<ChromaTrack> deserialiseChroma(std::string_view bytes);
// What `trackKey` and `sourceKey` (a name for what was heard: the stems chosen) and the config stored the chroma under.
[[nodiscard]] Hash128 chromaCacheKey(const Hash128& trackKey, std::string_view sourceKey, const ChromaConfig& config);
// The stored track, or nothing. Never analyses.
[[nodiscard]] std::optional<ChromaTrack> cachedChroma(const Hash128& trackKey, std::string_view sourceKey,
                                                      analysis::AnalysisCache& cache, const ChromaConfig& config = {});
void storeChroma(const Hash128& trackKey, std::string_view sourceKey, analysis::AnalysisCache& cache,
                 const ChromaTrack& track, const ChromaConfig& config = {});

// ---- keys -----------------------------------------------------------------------------------------------------------

struct KeyConfig {
    // "No clear key" only when there is no pitched sound: fewer than this share of the frames hold a note standing at
    // least this far above its surroundings (see `ChromaTrack::pitched`).
    float minPitchedPeak = 2.0f; // white noise reads 0.9, a drum kit 0.4, played notes 4 or more (generated and synthetic tests)
    double minPitchedShare = 0.1;
    // Confidence = fitWeight * (correlation - fitFloor) / fitSpan + the rest * margin over the runner-up / marginSpan,
    // each clamped to 0..1.
    double fitFloor = 0.7;
    double fitSpan = 0.4;
    double marginSpan = 0.15;
    double fitWeight = 0.5;
    double minSectionSeconds = 4.0; // a shorter section is not given a key of its own
};

struct KeyReading {
    int tonic = 0;      // 0 = C ... 11 = B
    bool minor = false;
    float correlation = 0.0f; // with the profile, -1..1
    [[nodiscard]] std::string name() const; // "A minor", "F# major"
    friend bool operator==(const KeyReading&, const KeyReading&) = default;
};

struct KeyAlternative {
    KeyReading key;
    std::string relation; // "relative", "parallel", "next best"
};

struct KeyEstimate {
    TimeSpan span;
    std::optional<KeyReading> key; // absent: no clear key
    std::string verdict;           // "A minor", or "no clear key"
    Provenance provenance;         // `confidence` is the margin, not a probability; `basis` says what was heard
    std::vector<KeyAlternative> alternatives; // the relative and parallel keys, and the next best that is neither
};

struct SectionKey {
    std::string sectionId;
    KeyEstimate key;
};

struct SongKeys {
    KeyEstimate whole;
    std::vector<SectionKey> sections; // a section too short, or with no sound, is named in `unavailable` instead
    std::vector<Unavailable> unavailable;
};

// The key over [span.start, span.end) of the chroma track. Pure.
[[nodiscard]] KeyEstimate estimateKey(const ChromaTrack& chroma, TimeSpan span, const KeyConfig& config = {});

// The whole song and each of `song.sections`.
[[nodiscard]] SongKeys findKeys(const SongInput& song, const ChromaTrack& chroma, const KeyConfig& config = {});

} // namespace avgen::music
