#include "audio/waveform_window.hpp"

#include "audio/audio_file.hpp"
#include "audio/stereo_history.hpp"

#include <algorithm>
#include <cmath>
#include <span>

namespace avgen::audio {

WaveformReader::WaveformReader()
    : rawLeft_(kGathered * kMaxStep), rawRight_(kGathered * kMaxStep), left_(kGathered), right_(kGathered),
      mono_(kGathered), smooth_(kGathered), sums_(kGathered + 1) {}

std::size_t WaveformReader::step(std::uint32_t sampleRate) {
    return std::clamp<std::size_t>((sampleRate + 24000) / 48000, 1, kMaxStep);
}

void WaveformReader::read(const AudioFile& file, double seconds, WaveformWindow& out) {
    const std::size_t by = step(file.sampleRate());
    const std::size_t n = kGathered * by;
    const std::span<const float> samples = file.interleaved();
    const auto frames = static_cast<std::int64_t>(file.frameCount());
    const std::size_t channels = file.channels();
    // The instant's frame, on a grid of whole steps so that the same samples are averaged together at every instant.
    const double at = std::isfinite(seconds) ? std::max(seconds, 0.0) * file.sampleRate() : 0.0;
    std::int64_t end = static_cast<std::int64_t>(std::floor(std::min(at, 9.0e15) + 1e-6));
    end -= end % static_cast<std::int64_t>(by);
    for (std::size_t i = 0; i < n; ++i) {
        const std::int64_t f = end - static_cast<std::int64_t>(n) + static_cast<std::int64_t>(i);
        if (f < 0 || f >= frames) {
            rawLeft_[i] = rawRight_[i] = 0.0f;
            continue;
        }
        const float* frame = samples.data() + static_cast<std::size_t>(f) * channels;
        foldToStereo(channels, [frame](std::size_t c) { return frame[c]; }, rawLeft_[i], rawRight_[i]);
    }
    finish(by, out);
}

void WaveformReader::read(const StereoHistory& history, std::uint32_t sampleRate, WaveformWindow& out) {
    const std::size_t by = step(sampleRate);
    const std::size_t n = kGathered * by;
    if (history.latest(std::span(rawLeft_).first(n), std::span(rawRight_).first(n), by)) {
        finish(by, out);
    }
}

void WaveformReader::finish(std::size_t by, WaveformWindow& out) {
    const float scale = 1.0f / static_cast<float>(by);
    double mid = 0.0;
    double side = 0.0;
    for (std::size_t i = 0; i < kGathered; ++i) {
        float l = 0.0f;
        float r = 0.0f;
        for (std::size_t k = 0; k < by; ++k) {
            l += rawLeft_[i * by + k];
            r += rawRight_[i * by + k];
        }
        // A sample that is not a number must not reach a texture that is blended.
        left_[i] = std::isfinite(l) ? l * scale : 0.0f;
        right_[i] = std::isfinite(r) ? r * scale : 0.0f;
        mono_[i] = 0.5f * (left_[i] + right_[i]);
        const double s = 0.5 * (static_cast<double>(left_[i]) - static_cast<double>(right_[i]));
        mid += static_cast<double>(mono_[i]) * mono_[i];
        side += s * s;
    }
    out.silent = !(mid + side > 1e-12);
    const double m = std::sqrt(mid);
    const double s = std::sqrt(side);
    out.stereo = out.silent ? 0.0f : static_cast<float>(s / (m + s));
    const std::size_t start = out.silent ? kSlack : findStart();
    const auto take = [start](const std::vector<float>& from, std::array<float, WaveformWindow::kSamples>& to) {
        std::copy_n(from.begin() + static_cast<std::ptrdiff_t>(start), to.size(), to.begin());
    };
    take(left_, out.left);
    take(right_, out.right);
    take(mono_, out.mono);
}

// The rising crossing with the largest swell after it. On a steady note that is the same point of every cycle, whichever
// cycle is picked, so the drawn line stands still; the first or the last crossing would hop between those of one cycle.
std::size_t WaveformReader::findStart() {
    // Channels that cancel leave no mono to trigger on.
    double mono = 0.0;
    double left = 0.0;
    for (std::size_t i = 0; i < kGathered; ++i) {
        mono += std::fabs(mono_[i]);
        left += std::fabs(left_[i]);
    }
    const std::vector<float>& x = mono >= 0.05 * left ? mono_ : left_;

    // Crossings are looked for in a short centred average, so hiss on a bass note does not make its own.
    constexpr std::size_t kRadius = 8;
    sums_[0] = 0.0;
    for (std::size_t i = 0; i < kGathered; ++i) {
        sums_[i + 1] = sums_[i] + x[i];
    }
    for (std::size_t i = 0; i < kGathered; ++i) {
        const std::size_t a = i >= kRadius ? i - kRadius : 0;
        const std::size_t b = std::min(i + kRadius + 1, kGathered);
        smooth_[i] = static_cast<float>((sums_[b] - sums_[a]) / static_cast<double>(b - a));
    }
    std::size_t best = kSlack;
    double bestArea = -1.0;
    for (std::size_t i = 1; i <= kSlack; ++i) {
        if (!(smooth_[i - 1] < 0.0f && smooth_[i] >= 0.0f)) {
            continue;
        }
        double area = 0.0;
        for (std::size_t j = i; j < kGathered && smooth_[j] >= 0.0f; ++j) {
            area += smooth_[j];
        }
        if (area >= bestArea) { // equal ones: the newest
            bestArea = area;
            best = i;
        }
    }
    if (bestArea < 0.0) {
        return kSlack; // no crossing in reach: the newest samples as they are
    }
    // Onto the sound's own crossing beside it.
    for (std::size_t d = 0; d <= kRadius; ++d) {
        for (const std::size_t i : {best + d, best >= d ? best - d : std::size_t{0}}) {
            if (i >= 1 && i <= kSlack && x[i - 1] < 0.0f && x[i] >= 0.0f) {
                return i;
            }
        }
    }
    return best;
}

} // namespace avgen::audio
