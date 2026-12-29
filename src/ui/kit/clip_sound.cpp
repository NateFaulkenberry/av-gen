#include "ui/kit/clip_sound.hpp"

#include "assets/video_reader.hpp"
#include "core/log.hpp"

#ifdef __APPLE__
#include <pthread/qos.h>
#endif

namespace avgen::ui::kit {

namespace {
constexpr double kStalled = 0.25; // an output that has not moved for this long is not followed
}

ClipSound::Track::~Track() {
    cancel = true;
    if (thread.joinable()) {
        thread.join();
    }
}

ClipSound::~ClipSound() = default;

ClipSound::Track& ClipSound::trackFor(const std::filesystem::path& file) {
    auto& slot = tracks_[file];
    if (slot == nullptr) {
        slot = std::make_unique<Track>();
        slot->thread = std::thread([track = slot.get(), file] {
#ifdef __APPLE__
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
            if (auto decoded = assets::readClipAudio(file, track->cancel)) {
                track->file = std::make_shared<const audio::AudioFile>(std::move(*decoded));
            } else if (!track->cancel) {
                log::warn("clip sound: {}", decoded.error().message);
            }
            track->done = true;
        });
    }
    return *slot;
}

bool ClipSound::ready(const std::filesystem::path& file) const {
    const auto it = tracks_.find(file);
    return it != tracks_.end() && it->second->done;
}

std::shared_ptr<const audio::AudioFile> ClipSound::track(const std::filesystem::path& file) const {
    return ready(file) ? tracks_.at(file)->file : nullptr;
}

void ClipSound::silence() {
    if (output_ != nullptr) {
        output_->pause();
    }
    placed_ = nullptr;
}

void ClipSound::stop() {
    silence();
    if (output_ != nullptr && output_->hasSource()) {
        (void)output_->setSource(nullptr); // releases the device
    }
}

void ClipSound::forget(const std::filesystem::path& file) {
    const auto it = tracks_.find(file);
    if (it == tracks_.end()) {
        return;
    }
    if (output_ != nullptr && output_->source() != nullptr && output_->source() == it->second->file) {
        stop();
    }
    tracks_.erase(it);
}

void ClipSound::clear() {
    stop();
    tracks_.clear();
}

void ClipSound::sync(ClipPlayer* clip, bool audible, double now) {
    if (clip == nullptr) {
        stop();
        return;
    }
    if (!makeOutput || !clip->opened() || !clip->hasAudio()) {
        silence();
        return;
    }
    Track& track = trackFor(clip->file()); // from the first sight of the clip, so Play finds it ready
    if (output_ != nullptr) {
        output_->followDefaultOutput();
    }
    if (!audible || !clip->clockRunning() || !track.done || track.file == nullptr || track.file->frameCount() == 0) {
        silence();
        return;
    }
    if (now < retryAt_) {
        return;
    }
    if (output_ == nullptr) {
        output_ = makeOutput();
        if (output_ == nullptr) {
            return;
        }
    }
    if (output_->source() != track.file) {
        // Opening the device can take a moment: the sound is placed on the next pump, against a clock read after it.
        placed_ = nullptr;
        if (auto r = output_->setSource(track.file); !r) {
            log::warn("clip sound: {}", r.error().message);
            retryAt_ = now + 2.0; // no output now: not tried again every frame
        }
        return;
    }
    if (placed_ != clip || placedJumps_ != clip->jumps()) {
        placed_ = clip;
        placedJumps_ = clip->jumps();
        output_->pause();
        const double at = clip->playSeconds() + output_->latencySeconds();
        if (at < track.file->durationSeconds()) { // past the end of a short track there is nothing to start
            output_->seekSeconds(at);
            if (auto r = output_->play(); !r) {
                log::warn("clip sound: {}", r.error().message);
            }
        }
        lastPosition_ = output_->positionFrames();
        movedAt_ = now - kStalled; // followed once it has been seen to move
        return;
    }
    if (const std::uint64_t position = output_->positionFrames(); position != lastPosition_) {
        lastPosition_ = position;
        movedAt_ = now;
    }
    if (output_->isPlaying() && now - movedAt_ < kStalled) {
        clip->followSound(output_->positionSeconds() - output_->latencySeconds());
    }
}

} // namespace avgen::ui::kit
