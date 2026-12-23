#pragma once

// ADR-3200 package G: the mix as short windows of a few plain numbers (level, low band, brightness, onset rate, width),
// read from the finished analysis. Shared by the event finder and the section comparison, which both ask "how did this
// change" and want the same answer to "how much does it ordinarily move".

#include "music/types.hpp"

#include <vector>

namespace avgen::music::detail {

struct MixSeries {
    double windowSeconds = 0.5;
    std::size_t count = 0;
    // One value per window. `levelDb` is 10 log10 of the mean squared rms (dBFS for a full-scale sine of amplitude 1
    // taken as 0 dB after the 1/sqrt 2 of its rms: a sine reads -3 dB). A silent window reads `kFloorDb`.
    std::vector<double> levelDb;
    std::vector<double> bassDb;       // 30-150 Hz power in dBFS
    std::vector<double> brightnessHz; // 0 where the window has no sound to have a brightness
    std::vector<double> onsetRate;    // onsets per second
    std::vector<double> width;        // side/mid; 0 for a mono mix
    std::vector<bool> silent;         // the whole window is under the silence floor
    bool stereo = false;
    static constexpr double kFloorDb = -120.0;

    [[nodiscard]] double start(std::size_t i) const { return static_cast<double>(i) * windowSeconds; }
    // Window index of a time, clamped to the series.
    [[nodiscard]] std::size_t indexAt(double seconds) const;
};

// `silenceFloorDb`: a window whose loudest frame is under this is silent.
[[nodiscard]] MixSeries buildMixSeries(const analysis::AnalysisTrack& mix, double windowSeconds, double silenceFloorDb);

// Seconds per bar when the song has a usable beat grid (at least 16 beats, a tempo of 40-240 BPM, a tracker confidence
// of at least `minConfidence`), else `fallback`. `grid` says which.
[[nodiscard]] double barSecondsOf(const SongInput& song, double fallback, double minConfidence, bool& grid);

[[nodiscard]] double medianOf(std::vector<double> v);
// The `p`th percentile (0..1) of v, by linear interpolation. v need not be sorted.
[[nodiscard]] double percentileOf(std::vector<double> v, double p);

} // namespace avgen::music::detail
