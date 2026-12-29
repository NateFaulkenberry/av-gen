#include "app/take_playback.hpp"

#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "core/log.hpp"
#include "take/take_reader.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace avgen::app {

namespace {
constexpr std::uint32_t kFps = 60;
// How far the song may sit from the take's transport before it is moved (a move is heard).
constexpr double kSongSlack = 0.1;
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
    const bool playingBefore = engine.isPlaying(); // before the take loads the project again, which stops it
    const double positionBefore = engine.positionSeconds();
    TakePlayerOptions rate;
    rate.rate = {kFps, 1};
    auto player = TakePlayer::open(engine, takeDir, rate);
    if (!player) {
        return std::unexpected(player.error());
    }
    std::unique_ptr<TakePlayback> p(new TakePlayback);
    p->options_ = std::move(options);
    p->engine_ = &engine;
    p->playingBefore_ = playingBefore;
    p->positionBefore_ = positionBefore;
    p->recorded_ = taken->header.hasAudio();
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
    p->followSong();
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
        followSong();
    }
    return true;
}

void TakePlayback::followSong() {
    if (recorded_) {
        return;
    }
    const std::shared_ptr<const audio::AudioFile> file = engine_->audioFile();
    if (file != songFile_) {
        song_.reset();
        songFile_.reset();
        if (file != nullptr && file->frameCount() > 0) {
            auto made = std::make_unique<audio::AudioPlayer>(options_.output);
            if (auto r = made->setSource(file); r) {
                song_ = std::move(made);
                songFile_ = file;
            } else {
                log::warn("take: it plays without the song: {}", r.error().message);
                songFile_ = file; // said once
            }
        }
    }
    if (song_ == nullptr) {
        return;
    }
    song_->followDefaultOutput();
    const double at = player_->transportSeconds();
    if (!player_->transportPlaying() || at < 0.0 || at >= songFile_->durationSeconds()) {
        if (song_->isPlaying()) {
            song_->pause();
        }
        return;
    }
    if (!song_->isPlaying() || std::abs(song_->positionSeconds() - at) > kSongSlack) {
        song_->seekSeconds(at);
        if (auto r = song_->play(); !r) {
            log::warn("take: the song does not play: {}", r.error().message);
        }
    }
}

void TakePlayback::stop() {
    if (player_ == nullptr) {
        return;
    }
    audio_.reset();
    song_.reset();
    songFile_.reset();
    player_.reset(); // puts the project back
    engine_->seekSeconds(positionBefore_);
    if (playingBefore_) {
        if (auto r = engine_->play(); !r) {
            log::warn("take: the project's transport did not start again: {}", r.error().message);
        }
    }
}

double TakePlayback::seconds() const {
    return player_ == nullptr ? 0.0 : std::max(0.0, static_cast<double>(player_->frame()) / kFps - startAt_);
}

double TakePlayback::length() const { return std::max(0.0, length_ - startAt_); }

FrameTime TakePlayback::time() const { return time_; }

} // namespace avgen::app
