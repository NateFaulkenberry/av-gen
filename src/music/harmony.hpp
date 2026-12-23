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
// profile with a published key profile. Modal, atonal and modulating music has no one key; the answer then is "no clear
// key", never the least bad guess.

#include "analysis/analysis_cache.hpp"
#include "audio/audio_file.hpp"
#include "music/types.hpp"

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::music {

// ---- chroma ---------------------------------------------------------------------------------------------------------

struct ChromaConfig {
    double hopSeconds = 0.5;     // one output frame per this
    double windowSeconds = 0.34; // the FFT window, rounded up to a power of two samples
    double subHopSeconds = 0.125;// windows are taken this often; the output frame is their per-class median, so a
                                 // drum hit inside half a second does not decide what that half second was
    double minHz = 80.0;         // spectral peaks outside this range are not counted (E2 .. about F6); a kick's thump sits under it
    double maxHz = 1400.0;
    double peakFloor = 3e-4;     // a peak under this sine amplitude is noise
    double peakRangeDb = 35.0;   // and so is one this far under the window's strongest
};

struct ChromaTrack {
    double hopSeconds = 0.5;
    // How far the music's tuning sits from A = 440 Hz, in cents (-50..+50), as found over the whole song and already
    // removed from the frames.
    double tuningCents = 0.0;
    // Frame i covers [i * hopSeconds, (i + 1) * hopSeconds). Pitch classes C, C#, ... B. Raw weights, not normalised: a
    // frame of silence is all zero, and two tracks add (`mergeChroma`) with louder music counting for more.
    std::vector<std::array<float, 12>> frames;
    std::string source; // "mix", or "stems: a, b" -- what was heard

    [[nodiscard]] double durationSeconds() const { return hopSeconds * static_cast<double>(frames.size()); }
    friend bool operator==(const ChromaTrack&, const ChromaTrack&) = default;
};

// Background only. `mono` is one channel of decoded audio; an empty or too short input gives an empty track.
[[nodiscard]] ChromaTrack computeChroma(std::span<const float> mono, std::uint32_t sampleRate,
                                        const ChromaConfig& config = {});
[[nodiscard]] ChromaTrack computeChroma(const audio::AudioFile& file, const ChromaConfig& config = {});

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

enum class KeyProfile : std::uint8_t {
    Krumhansl, // Krumhansl and Kessler (1982), from probe-tone ratings
    Temperley, // Temperley (2001), fitted to a corpus of notated music
    Diatonic,  // the scale's seven notes, with the tonic and the dominant counting more: no corpus behind it
};
[[nodiscard]] const char* keyProfileName(KeyProfile p);

struct KeyConfig {
    KeyProfile profile = KeyProfile::Diatonic; // chosen on the aam and generated tune sets only (see ADR)
    // Under this correlation with the best key, or this flat a pitch-class profile, the answer is "no clear key".
    float minCorrelation = 0.4f;
    float maxEntropy = 0.99f; // entropy of the profile over log(12): 1 is every pitch class equally present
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
