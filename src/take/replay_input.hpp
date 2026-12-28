#pragma once

// The clock and the audio side of playing a take back (ADR-3337, ADR-3338).
//
// A take's audio goes through the same code live input does: TakeCapture is a capture backend for `audio::AudioInput`
// that opens no device and delivers the recorded blocks on the caller's thread, and the analysis is stepped there
// (`AnalysisRunner::pump`, `ChannelAnalysis::pump`) instead of on its own threads. What a video frame sees is then a
// function of the take and the frame's time, not of how fast the machine is.

#include "audio/capture_backend.hpp"
#include "take/take_format.hpp"
#include "take/wav_file.hpp"

#include <cstdint>
#include <functional>
#include <vector>

namespace avgen::take {

// The fixed-rate video clock of a replay, in whole nanoseconds so that "at or before this frame" has one answer.
struct FrameRate {
    std::uint32_t numerator = 60;
    std::uint32_t denominator = 1;
};
[[nodiscard]] std::int64_t frameNanos(std::uint64_t frame, FrameRate rate);
// The input frames that have arrived by `nanos`: a hop takes effect on the first video frame at or after its end.
[[nodiscard]] std::uint64_t samplesAt(std::int64_t nanos, std::uint32_t sampleRate);
// The host time a replay gives the live code. The origin is not zero, which live code reads as "unstamped".
inline constexpr std::uint64_t kReplayOriginNs = 1'000'000'000ull;
[[nodiscard]] inline std::uint64_t replayHostNs(std::int64_t nanos) {
    return kReplayOriginNs + static_cast<std::uint64_t>(nanos);
}

class TakeCapture final : public audio::CaptureBackend {
public:
    TakeCapture(std::uint32_t sampleRate, std::uint32_t channels);

    [[nodiscard]] Result<audio::CaptureFormat> open(audio::CaptureSink& sink) override;
    [[nodiscard]] Result<void> start() override;
    void stop() override { running_ = false; }
    [[nodiscard]] std::string deviceName() const override { return "Recorded take"; }
    [[nodiscard]] std::string deviceId() const override { return "take:replay"; }

    // One block, on the calling thread. `frames` at most kBlockFrames.
    static constexpr std::uint32_t kBlockFrames = 256;
    void deliver(const float* interleaved, std::uint32_t frames);

private:
    std::uint32_t sampleRate_;
    std::uint32_t channels_;
    audio::CaptureSink* sink_ = nullptr;
    std::vector<std::vector<float>> planes_;
    std::vector<const float*> pointers_;
    bool running_ = false;
};

// Feeds a take's audio into a TakeCapture up to a point in time, a block at a time, calling `analyse` after each one so
// that no ring between the capture and the analysis can fill however far one video frame is from the last.
class AudioFeeder {
public:
    AudioFeeder(WavReader& wav, TakeCapture& capture);
    void advanceTo(std::uint64_t sample, const std::function<void()>& analyse);
    [[nodiscard]] std::uint64_t position() const { return position_; }

private:
    WavReader& wav_;
    TakeCapture& capture_;
    std::vector<float> block_;
    std::uint64_t position_ = 0;
};

} // namespace avgen::take
