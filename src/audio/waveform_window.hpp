#pragma once

// The sound itself, for drawing (ADR-3395): the latest window of samples, left, right and mono, starting on a rising
// zero crossing so that a line drawn from it stands still on a steady note.
//
// It has no memory: a window is a function of the samples before its instant, so a song's is a function of the song
// position (play, scrub and an offline render agree) and a take's of what the take had delivered.

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::audio {

class AudioFile;
class StereoHistory;

struct WaveformWindow {
    static constexpr std::size_t kSamples = 2048;
    std::array<float, kSamples> left{};
    std::array<float, kSamples> right{};
    std::array<float, kSamples> mono{}; // (left + right) / 2
    // How much of the sound is in the sides: 0 mono, 0.5 unrelated channels, 1 only the difference. 0 in silence.
    float stereo = 0.0f;
    bool silent = true;

    void clear() { *this = WaveformWindow{}; }
};

class WaveformReader {
public:
    // How far before the newest sample the window may end, to start on a crossing.
    static constexpr std::size_t kSlack = 1024;

    WaveformReader();
    // The window of a song at `seconds`; silence before its start and after its end.
    void read(const AudioFile& file, double seconds, WaveformWindow& out);
    // The window of the newest frames of a live input. Leaves `out` as it was if the writer never stood still for it.
    void read(const StereoHistory& history, std::uint32_t sampleRate, WaveformWindow& out);

    // Input frames per sample of the window: 1 up to 48 kHz and a little over, 2 at 96 kHz, 4 at 192 kHz.
    [[nodiscard]] static std::size_t step(std::uint32_t sampleRate);

private:
    static constexpr std::size_t kGathered = WaveformWindow::kSamples + kSlack;
    static constexpr std::size_t kMaxStep = 8;
    void finish(std::size_t step, WaveformWindow& out);
    [[nodiscard]] std::size_t findStart();

    std::vector<float> rawLeft_, rawRight_; // kGathered * kMaxStep
    std::vector<float> left_, right_, mono_, smooth_;
    std::vector<double> sums_;
};

} // namespace avgen::audio
