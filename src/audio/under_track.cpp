#include "audio/under_track.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace avgen::audio {

namespace {

constexpr double kHop = 0.010;     // seconds between readings of the song's level
constexpr double kAround = 0.5;    // seconds each side of one
constexpr float kSilence = -60.0f; // dBFS (RMS): under this nothing is playing
constexpr double kLoudest = 0.050; // seconds over which a sound's own level is read
constexpr double kCut = 0.050;     // seconds a sound that is cut short fades over

float toDb(double rms) { return rms > 1e-9 ? static_cast<float>(20.0 * std::log10(rms)) : -180.0f; }

// The RMS of a sound's loudest stretch.
double loudest(std::span<const float> sound, std::uint32_t rate) {
    const std::size_t window = std::max<std::size_t>(1, static_cast<std::size_t>(std::lround(rate * kLoudest)));
    double sum = 0.0;
    double most = 0.0;
    for (std::size_t i = 0; i < sound.size(); ++i) {
        sum += static_cast<double>(sound[i]) * sound[i];
        if (i >= window) {
            sum -= static_cast<double>(sound[i - window]) * sound[i - window];
        }
        most = std::max(most, sum);
    }
    return std::sqrt(most / static_cast<double>(window));
}

} // namespace

SongLevel::SongLevel(const AudioFile& song) {
    const std::span<const float> all = song.interleaved();
    const std::uint32_t channels = song.channels();
    const std::uint64_t frames = song.frameCount();
    const std::uint64_t hop = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::lround(song.sampleRate() * kHop)));
    const std::size_t hops = static_cast<std::size_t>((frames + hop - 1) / hop);
    std::vector<double> sums(hops + 1, 0.0); // of the power, up to each hop
    for (std::size_t h = 0; h < hops; ++h) {
        double sum = 0.0;
        const std::uint64_t end = std::min<std::uint64_t>((h + 1) * hop, frames);
        for (std::uint64_t s = h * hop * channels; s < end * channels; ++s) {
            sum += static_cast<double>(all[s]) * all[s];
        }
        sums[h + 1] = sums[h] + sum / channels;
    }
    const auto reach = static_cast<std::size_t>(std::lround(kAround / kHop));
    around_.resize(hops);
    double playing = 0.0;
    std::size_t count = 0;
    for (std::size_t h = 0; h < hops; ++h) {
        const std::size_t a = h > reach ? h - reach : 0;
        const std::size_t b = std::min(hops, h + reach + 1);
        const double power = (sums[b] - sums[a]) / static_cast<double>(std::min<std::uint64_t>(b * hop, frames) - a * hop);
        around_[h] = toDb(std::sqrt(std::max(0.0, power)));
        if (around_[h] > kSilence) {
            playing += power;
            ++count;
        }
    }
    if (count == 0) {
        around_.clear(); // a song of silence is no song
        return;
    }
    whole_ = toDb(std::sqrt(playing / static_cast<double>(count)));
}

float SongLevel::under(double at, const UnderLevels& levels) const {
    if (around_.empty()) {
        return levels.alone;
    }
    const auto h = static_cast<std::int64_t>(std::llround(at / kHop));
    const float now = h >= 0 && h < static_cast<std::int64_t>(around_.size()) ? around_[static_cast<std::size_t>(h)] : -180.0f;
    return std::max(now, whole_ - levels.floor) - levels.below;
}

UnderTrack::UnderTrack(std::uint32_t sampleRate, std::uint64_t frames, SongLevel song, UnderLevels levels)
    : rate_(sampleRate), samples_(frames, 0.0f), song_(std::move(song)), levels_(levels) {}

void UnderTrack::add(double at, std::span<const float> sound, float trim, double until, std::size_t group) {
    const double own = loudest(sound, rate_);
    if (own <= 0.0) {
        return;
    }
    const auto start = static_cast<std::int64_t>(std::llround(at * rate_));
    auto length = static_cast<std::int64_t>(sound.size());
    const auto fade = std::max<std::int64_t>(1, std::lround(kCut * rate_));
    bool cut = false;
    if (until > 0.0) {
        const auto end = static_cast<std::int64_t>(std::llround(until * rate_));
        cut = end - start < length;
        length = std::clamp<std::int64_t>(end - start, 0, length);
    }
    std::erase_if(ends_, [&](const auto& e) { return e.first <= start; });
    // The k-th at once has a k-th of the power. Sounds that are not in step then add up to 4 dB over the first for six.
    const auto others = std::count_if(ends_.begin(), ends_.end(), [&](const auto& e) { return e.second == group; });
    const double crowded = 1.0 / std::sqrt(1.0 + static_cast<double>(others));
    ends_.emplace_back(start + length, group);
    const double level = song_.under(at, levels_) + std::min(trim, 0.0f);
    const auto gain = static_cast<float>(std::pow(10.0, level / 20.0) / own * crowded);
    for (std::int64_t i = std::max<std::int64_t>(0, -start); i < length; ++i) {
        const std::int64_t f = start + i;
        if (f >= static_cast<std::int64_t>(samples_.size())) {
            break;
        }
        const float ease = cut ? std::min(1.0f, static_cast<float>(length - i) / static_cast<float>(fade)) : 1.0f;
        samples_[static_cast<std::size_t>(f)] += sound[static_cast<std::size_t>(i)] * gain * ease;
    }
}

void UnderPlayback::set(std::shared_ptr<const std::vector<float>> track) {
    const std::uint64_t mixes = mixes_.load(std::memory_order_seq_cst);
    // One replaced while no mix was under way, or before one that has ended since, is nobody's now.
    std::erase_if(before_, [&](const auto& b) { return b.first % 2 == 0 || mixes > b.first; });
    if (track == nullptr) {
        on_.store(false, std::memory_order_relaxed);
        return;
    }
    auto old = std::exchange(now_, std::move(track));
    track_.store(now_.get(), std::memory_order_seq_cst);
    on_.store(true, std::memory_order_relaxed);
    if (old != nullptr) {
        before_.emplace_back(mixes_.load(std::memory_order_seq_cst), std::move(old));
    }
}

void UnderPlayback::mix(float* stereo, std::uint32_t frames, std::uint64_t frame, float volume) noexcept {
    constexpr float kStep = 1.0f / 480.0f; // 10 ms from nothing to all of it
    mixes_.fetch_add(1, std::memory_order_seq_cst);
    const std::vector<float>* const track = track_.load(std::memory_order_seq_cst);
    if (track != playing_) {
        playing_ = track;
        level_ = 0.0f;
    }
    const float aim = on_.load(std::memory_order_relaxed) ? gain_.load(std::memory_order_relaxed) : 0.0f;
    if (track != nullptr && (aim > 0.0f || level_ > 0.0f)) {
        for (std::uint32_t f = 0; f < frames; ++f) {
            level_ = level_ < aim ? std::min(aim, level_ + kStep) : std::max(aim, level_ - kStep);
            if (const std::uint64_t at = frame + f; at < track->size()) {
                const float under = (*track)[at] * level_ * volume;
                stereo[2 * f] = addUnder(stereo[2 * f], under);
                stereo[2 * f + 1] = addUnder(stereo[2 * f + 1], under);
            }
        }
    }
    mixes_.fetch_add(1, std::memory_order_seq_cst);
}

AudioFile withUnder(const AudioFile* song, std::span<const float> under, std::uint32_t sampleRate) {
    if (song == nullptr) {
        return AudioFile::fromInterleaved({under.begin(), under.end()}, 1, sampleRate);
    }
    const std::uint32_t channels = song->channels();
    std::vector<float> out(song->interleaved().begin(), song->interleaved().end());
    out.resize(std::max<std::size_t>(out.size(), under.size() * channels), 0.0f);
    for (std::size_t f = 0; f < under.size(); ++f) {
        for (std::uint32_t c = 0; c < std::min(channels, 2u); ++c) {
            float& s = out[f * channels + c];
            s = addUnder(s, under[f]);
        }
    }
    return AudioFile::fromInterleaved(std::move(out), channels, song->sampleRate());
}

} // namespace avgen::audio
