#include "take/replay_input.hpp"

#include <algorithm>

namespace avgen::take {

std::int64_t frameNanos(std::uint64_t frame, FrameRate rate) {
    // Split so that hours of frames cannot overflow.
    const std::uint64_t numerator = std::max(rate.numerator, 1u);
    const std::uint64_t perUnit = std::uint64_t{rate.denominator} * 1'000'000'000ull;
    return static_cast<std::int64_t>(frame / numerator * perUnit + frame % numerator * perUnit / numerator);
}

std::uint64_t samplesAt(std::int64_t nanos, std::uint32_t sampleRate) {
    if (nanos <= 0) {
        return 0;
    }
    const auto n = static_cast<std::uint64_t>(nanos);
    return n / 1'000'000'000ull * sampleRate + n % 1'000'000'000ull * sampleRate / 1'000'000'000ull;
}

TakeCapture::TakeCapture(std::uint32_t sampleRate, std::uint32_t channels)
    : sampleRate_(sampleRate), channels_(channels) {}

Result<audio::CaptureFormat> TakeCapture::open(audio::CaptureSink& sink) {
    if (sampleRate_ == 0 || channels_ == 0) {
        return fail("the take has no audio");
    }
    sink_ = &sink;
    planes_.assign(channels_, std::vector<float>(kBlockFrames, 0.0f));
    pointers_.resize(channels_);
    for (std::uint32_t c = 0; c < channels_; ++c) {
        pointers_[c] = planes_[c].data();
    }
    return audio::CaptureFormat{sampleRate_, channels_};
}

Result<void> TakeCapture::start() {
    if (sink_ == nullptr) {
        return fail("the take's audio is not open");
    }
    running_ = true;
    return {};
}

void TakeCapture::deliver(const float* interleaved, std::uint32_t frames) {
    if (!running_ || frames == 0 || frames > kBlockFrames) {
        return;
    }
    for (std::uint32_t c = 0; c < channels_; ++c) {
        for (std::uint32_t f = 0; f < frames; ++f) {
            planes_[c][f] = interleaved[static_cast<std::size_t>(f) * channels_ + c];
        }
    }
    sink_->onBlock(pointers_.data(), channels_, frames, audio::CaptureBlockTiming{});
}

AudioFeeder::AudioFeeder(WavReader& wav, TakeCapture& capture)
    : wav_(wav), capture_(capture), block_(std::size_t{TakeCapture::kBlockFrames} * wav.channels(), 0.0f) {}

void AudioFeeder::advanceTo(std::uint64_t sample, const std::function<void()>& analyse) {
    const std::uint64_t target = std::min(sample, wav_.frames());
    while (position_ < target) {
        const auto want = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(TakeCapture::kBlockFrames, target - position_));
        const std::size_t got =
            wav_.read(position_, std::span<float>(block_.data(), std::size_t{want} * wav_.channels()));
        if (got == 0) {
            break; // unreadable: the rest of the take is silent to the analysis
        }
        capture_.deliver(block_.data(), static_cast<std::uint32_t>(got));
        position_ += got;
        analyse();
    }
}

} // namespace avgen::take
