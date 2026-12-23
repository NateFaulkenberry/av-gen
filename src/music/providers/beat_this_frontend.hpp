#pragma once

// Beat This! (CPJKU, MIT), front end: the audio's log-mel spectrogram exactly as the model's own code makes it
// (beat_this/preprocessing.py, torchaudio MelSpectrogram): 22.05 kHz mono, 1024-point FFT with a periodic Hann window,
// hop 441 (50 frames a second), the magnitude scaled by 1/sqrt(1024), 128 Slaney-scale triangles from 30 to 11000 Hz
// with no area normalisation, then log1p(1000 x). Pure functions, no model and no globals.

#include "core/error.hpp"

#include <cstddef>
#include <span>
#include <vector>

namespace avgen::music::providers::beat_this {

inline constexpr double kModelRate = 22050.0;
inline constexpr std::size_t kFft = 1024;
inline constexpr std::size_t kHop = 441;
inline constexpr std::size_t kMels = 128;
inline constexpr double kFramesPerSecond = kModelRate / static_cast<double>(kHop); // 50

// The reference resamples with soxr (very high quality). This is a windowed-sinc polyphase filter with its cut-off just
// under the new Nyquist and about 90 dB of rejection, exact for the ratios real files have (48000 -> 22050 is 147/320).
// `mono` is the mix averaged over its channels, as the reference does.
[[nodiscard]] std::vector<float> resampleToModelRate(std::span<const float> mono, double inRate);

struct LogMel {
    std::size_t frames = 0;
    std::vector<float> data; // frames x kMels, row-major
};

// Fails only when the audio is too short to pad (the reference pads by reflection, which needs more than 512 samples).
[[nodiscard]] Result<LogMel> logMelSpectrogram(std::span<const float> mono22k);

// The filter bank, exposed so a test can check it against the reference's: kMels rows of (kFft / 2 + 1) weights.
[[nodiscard]] std::vector<float> melFilterBank();

} // namespace avgen::music::providers::beat_this
