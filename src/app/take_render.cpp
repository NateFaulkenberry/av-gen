#include "app/take_render.hpp"

#include "take/replay_input.hpp"
#include "take/wav_file.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace avgen::app {

namespace {

// Where the take's transport was playing the song: from `from` (take seconds), at `song` seconds of it.
struct Span {
    double from = 0.0;
    double song = 0.0;
    bool playing = false;
};

std::vector<Span> transportOf(const take::Take& taken) {
    const take::TakeClock clock(taken.header, taken.events);
    std::vector<std::pair<std::int64_t, const take::TakeEvent*>> lines;
    for (const take::TakeEvent& e : taken.events) {
        if (e.kind == take::TakeEventKind::Transport) {
            lines.emplace_back(clock.nanos(e.hostNs), &e);
        }
    }
    std::stable_sort(lines.begin(), lines.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<Span> spans;
    bool playing = false;
    for (const auto& [nanos, e] : lines) {
        if (e->action == take::TransportAction::LoopOn || e->action == take::TransportAction::LoopOff) {
            continue;
        }
        if (e->action != take::TransportAction::Seek) {
            playing = e->action == take::TransportAction::Play;
        }
        spans.push_back({static_cast<double>(nanos) * 1e-9, e->position, playing});
    }
    return spans;
}

} // namespace

Result<std::unique_ptr<TakeRender>> TakeRender::open(const std::filesystem::path& takeDir, double fps) {
    auto taken = take::loadTake(takeDir);
    if (!taken) {
        return fail("take '{}': {}", takeDir.filename().string(), taken.error().message);
    }
    std::unique_ptr<TakeRender> r(new TakeRender);
    r->dir_ = takeDir;
    r->take_ = std::move(*taken);
    r->fps_ = fps;
    r->rate_ = std::abs(fps - std::round(fps)) < 1e-9
                   ? take::FrameRate{static_cast<std::uint32_t>(std::round(fps)), 1}
                   : take::FrameRate{static_cast<std::uint32_t>(std::round(fps * 1001.0)), 1001};
    r->startAt_ = std::clamp(r->take_.header.setup.value("startAt", 0.0), 0.0, r->take_.header.seconds());
    return r;
}

TakeRender::~TakeRender() = default;

double TakeRender::length() const { return std::max(0.0, take_.header.seconds() - startAt_); }

std::uint64_t TakeRender::framesBefore(double seconds) const {
    return static_cast<std::uint64_t>(std::floor((startAt_ + std::max(0.0, seconds)) * fps_ + 1e-6));
}

Result<FrameTime> TakeRender::next(Engine& engine) {
    if (player_ == nullptr) {
        TakePlayerOptions options;
        options.rate = rate_;
        auto made = TakePlayer::open(engine, dir_, options);
        if (!made) {
            return std::unexpected(made.error());
        }
        player_ = std::move(*made);
    }
    if (auto r = player_->seek(frame_); !r) {
        return std::unexpected(r.error());
    }
    ++frame_;
    return player_->time();
}

Result<bool> TakeRender::writeSound(const audio::AudioFile* song, double offsetMs,
                                    const std::filesystem::path& out) const {
    const bool recorded = take_.header.hasAudio();
    // A take sounds as the performance did: with a live input open nobody heard the project's song (ADR-3375).
    if (song != nullptr && (recorded || song->frameCount() == 0)) {
        song = nullptr;
    }
    if (!recorded && song == nullptr) {
        return false;
    }
    take::WavReader wav;
    if (recorded) {
        if (auto r = wav.open(dir_ / take::kAudioFile); !r) {
            return std::unexpected(r.error());
        }
    }
    const std::uint32_t rate = recorded ? wav.sampleRate() : song->sampleRate();
    const auto frames = static_cast<std::uint64_t>(length() * rate);
    std::vector<float> mixed(static_cast<std::size_t>(frames) * 2, 0.0f);

    if (recorded) {
        const std::uint32_t channels = wav.channels();
        std::vector<std::uint32_t> main =
            take_.header.setup.value("main", std::vector<std::uint32_t>{});
        const std::uint32_t left = !main.empty() && main[0] < channels ? main[0] : 0;
        const std::uint32_t right = main.size() > 1 && main[1] < channels ? main[1]
                                    : main.empty() && channels > 1      ? 1
                                                                        : left;
        // The take's frame heard with the performance's first: the count-in, and the instrument's lateness.
        const auto first = static_cast<std::int64_t>(std::llround((startAt_ + offsetMs * 1e-3) * rate));
        std::vector<float> block(static_cast<std::size_t>(channels) * 4096);
        for (std::uint64_t at = 0; at < frames;) {
            const std::int64_t from = first + static_cast<std::int64_t>(at);
            std::uint64_t n = std::min<std::uint64_t>(4096, frames - at);
            if (from < 0) { // before the take began: silence
                at += std::min<std::uint64_t>(n, static_cast<std::uint64_t>(-from));
                continue;
            }
            const std::size_t got = wav.read(static_cast<std::uint64_t>(from),
                                             std::span(block).first(static_cast<std::size_t>(n) * channels));
            if (got == 0) {
                break;
            }
            for (std::size_t i = 0; i < got; ++i) {
                mixed[(at + i) * 2] = block[i * channels + left];
                mixed[(at + i) * 2 + 1] = block[i * channels + right];
            }
            at += got;
        }
    }

    if (song != nullptr) {
        const std::vector<Span> spans = transportOf(take_);
        const std::span<const float> samples = song->interleaved();
        const std::uint32_t channels = song->channels();
        const std::uint64_t songFrames = song->frameCount();
        std::size_t span = 0;
        for (std::uint64_t i = 0; i < frames; ++i) {
            const double t = startAt_ + static_cast<double>(i) / rate;
            while (span + 1 < spans.size() && spans[span + 1].from <= t) {
                ++span;
            }
            if (spans.empty() || !spans[span].playing || spans[span].from > t) {
                continue;
            }
            const double at = (spans[span].song + (t - spans[span].from)) * song->sampleRate();
            if (at < 0.0 || at >= static_cast<double>(songFrames)) {
                continue;
            }
            const auto a = static_cast<std::uint64_t>(at);
            const std::uint64_t b = std::min(a + 1, songFrames - 1);
            const auto frac = static_cast<float>(at - static_cast<double>(a));
            for (std::uint32_t c = 0; c < 2; ++c) {
                const std::uint32_t from = std::min(c, channels - 1);
                const float v = samples[a * channels + from];
                mixed[i * 2 + c] += v + (samples[b * channels + from] - v) * frac;
            }
        }
    }
    if (auto r = audio::AudioFile::fromInterleaved(std::move(mixed), 2, rate).writeWav(out); !r) {
        return std::unexpected(r.error());
    }
    return true;
}

} // namespace avgen::app
