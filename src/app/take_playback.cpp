#include "app/take_playback.hpp"

#include "audio/audio_file.hpp"
#include "core/log.hpp"
#include "take/take_reader.hpp"

#include <algorithm>
#include <chrono>

namespace avgen::app {

namespace {
constexpr std::uint32_t kFps = 60;
}

double TakePlayback::clock() const {
    if (options_.now) {
        return options_.now();
    }
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

Result<std::unique_ptr<TakePlayback>> TakePlayback::start(Engine& engine, const std::filesystem::path& takeDir,
                                                          TakePlaybackOptions options) {
    auto taken = take::loadTake(takeDir);
    if (!taken) {
        return std::unexpected(taken.error());
    }
    TakePlayerOptions rate;
    rate.rate = {kFps, 1};
    auto player = TakePlayer::open(engine, takeDir, rate);
    if (!player) {
        return std::unexpected(player.error());
    }
    std::unique_ptr<TakePlayback> p(new TakePlayback);
    p->options_ = std::move(options);
    p->player_ = std::move(*player);
    p->name_ = takeDir.filename().string();
    p->length_ = taken->header.seconds();
    p->startAt_ = std::clamp(taken->header.setup.value("startAt", 0.0), 0.0, p->length_);
    // The count-in is played unseen, so that the analysis has heard what it had heard that night.
    if (auto r = p->player_->seek(static_cast<std::uint64_t>(p->startAt_ * kFps)); !r) {
        return std::unexpected(r.error());
    }
    p->time_ = p->player_->time();
    if (taken->header.hasAudio()) {
        auto file = audio::AudioFile::load(takeDir / take::kAudioFile);
        auto sound = std::make_unique<audio::AudioPlayer>(p->options_.output);
        Result<void> r = file ? sound->setSource(std::make_shared<audio::AudioFile>(std::move(*file)))
                              : Result<void>(std::unexpected(file.error()));
        if (r) {
            sound->seekSeconds(p->startAt_);
            r = sound->play();
        }
        if (r) {
            p->audio_ = std::move(sound);
        } else {
            log::warn("take: it plays without its sound: {}", r.error().message);
        }
    }
    p->began_ = p->clock();
    return p;
}

TakePlayback::~TakePlayback() { stop(); }

bool TakePlayback::service() {
    if (player_ == nullptr) {
        return false;
    }
    // The sound is the clock while it plays, as it is for a project's song.
    double at = startAt_ + (clock() - began_);
    if (audio_ != nullptr && audio_->isPlaying()) {
        audio_->followDefaultOutput();
        at = audio_->positionSeconds();
    } else if (audio_ != nullptr && audio_->atEnd()) {
        at = length_;
    }
    if (at >= length_) {
        stop();
        return false;
    }
    const auto frame = static_cast<std::uint64_t>(std::max(at, startAt_) * kFps);
    if (frame > player_->frame()) {
        if (auto r = player_->seek(frame); !r) {
            problem_ = r.error().message;
            stop();
            return false;
        }
        time_ = player_->time();
    }
    return true;
}

void TakePlayback::stop() {
    audio_.reset();
    player_.reset(); // puts the project back
}

double TakePlayback::seconds() const {
    return player_ == nullptr ? 0.0 : std::max(0.0, static_cast<double>(player_->frame()) / kFps - startAt_);
}

double TakePlayback::length() const { return std::max(0.0, length_ - startAt_); }

FrameTime TakePlayback::time() const { return time_; }

} // namespace avgen::app
