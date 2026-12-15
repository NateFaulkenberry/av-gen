#include "ui/kit/clip_player.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::ui::kit {

namespace {
constexpr std::size_t kAhead = 4;        // frames decoded beyond the clock while playing
constexpr std::size_t kQueueCap = 6;     // decoded frames held at most
constexpr std::uint64_t kSeekGap = 8;    // further behind than this, a seek is cheaper than decoding up to the clock
} // namespace

ClipPlayer::ClipPlayer(std::filesystem::path file, SinkFactory makeSink)
    : file_(std::move(file)), makeSink_(std::move(makeSink)) {
    thread_ = std::thread([this] { work(); });
}

ClipPlayer::~ClipPlayer() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    thread_.join();
}

std::string ClipPlayer::error() const {
    std::lock_guard lock(mutex_);
    return error_;
}

void ClipPlayer::work() {
    auto opened = assets::openVideoReader(file_);
    {
        std::lock_guard lock(mutex_);
        if (!opened) {
            error_ = opened.error().message;
        } else {
            workerInfo_ = (*opened)->info();
        }
        openDone_ = true;
    }
    if (!opened) {
        return;
    }
    assets::VideoReader& reader = **opened;
    const std::uint64_t frames = workerInfo_.frames;
    std::uint64_t next = 0;           // the frame the reader returns next
    bool positioned = false;          // the reader is where `next` says (false after a jump: seek first)
    std::uint64_t lastGeneration = 0; // the generation the worker last served
    bool served = false;              // standing: the playhead's frame of `lastGeneration` was delivered
    std::uint64_t servedWant = 0;
    for (;;) {
        std::uint64_t want = 0;
        std::uint64_t generation = 0;
        bool playing = false;
        {
            std::unique_lock lock(mutex_);
            const auto pending = [&] {
                if (stopping_) {
                    return true;
                }
                if (generation_ != lastGeneration) {
                    return true;
                }
                if (!wantPlaying_) {
                    return !(served && servedWant == want_); // standing: the playhead's frame, once
                }
                // Playing: ahead of the clock, while the queue has room.
                return queue_.size() < kQueueCap && (!positioned || next <= std::min<std::uint64_t>(want_ + kAhead, frames - 1));
            };
            wake_.wait(lock, pending);
            if (stopping_) {
                return;
            }
            want = want_;
            generation = generation_;
            playing = wantPlaying_;
        }
        if (generation != lastGeneration) {
            lastGeneration = generation;
            positioned = false;
            served = false;
        }
        // Standing, exactly the wanted frame; playing, on from where the reader is unless it is far behind the clock or
        // past it.
        const bool inPlace = positioned && (playing ? next + kSeekGap >= want && next <= want + kAhead + 1 : next == want);
        if (!inPlace) {
            if (auto s = reader.seek(want); !s) {
                std::lock_guard lock(mutex_);
                error_ = s.error().message;
                return;
            }
            next = std::min<std::uint64_t>(want, frames - 1);
            positioned = true;
        }
        auto frame = reader.readNext();
        if (!frame) {
            std::lock_guard lock(mutex_);
            error_ = frame.error().message;
            return;
        }
        if (!frame->has_value()) {
            // The file ended before its last counted frame: nothing more to decode until a jump.
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return stopping_ || generation_ != lastGeneration; });
            if (stopping_) {
                return;
            }
            continue;
        }
        next = (*frame)->index + 1;
        if (!playing) {
            served = true;
            servedWant = want;
        }
        {
            std::lock_guard lock(mutex_);
            if (generation == generation_) {
                queue_.push_back(Queued{generation, std::move(**frame)});
            }
        }
    }
}

void ClipPlayer::jump(std::uint64_t frame) {
    playhead_ = std::min<std::uint64_t>(frame, info_.frames > 0 ? info_.frames - 1 : 0);
    playFrom_ = playhead_;
    playClock_ = clock_;
    {
        std::lock_guard lock(mutex_);
        want_ = playhead_;
        ++generation_;
        queue_.clear();
        wantPlaying_ = playing_;
    }
    wake_.notify_all();
}

void ClipPlayer::seek(std::uint64_t frame) {
    if (opened_) {
        jump(frame);
    }
}

void ClipPlayer::step(int delta) {
    if (!opened_) {
        return;
    }
    playing_ = false;
    const std::int64_t to = std::clamp<std::int64_t>(static_cast<std::int64_t>(playhead_) + delta, 0,
                                                     static_cast<std::int64_t>(info_.frames) - 1);
    jump(static_cast<std::uint64_t>(to));
}

void ClipPlayer::play() {
    if (!opened_) {
        return;
    }
    playing_ = true;
    jump(playhead_ + 1 >= info_.frames ? 0 : playhead_);
}

void ClipPlayer::pause() {
    if (!playing_) {
        return;
    }
    playing_ = false;
    jump(playhead_); // the decoded-ahead frames are not the playhead's: decode it standing
}

void ClipPlayer::pump(double now) {
    clock_ = now;
    if (!opened_) {
        std::lock_guard lock(mutex_);
        if (!openDone_ || !error_.empty()) {
            return;
        }
        info_ = workerInfo_;
        opened_ = true;
    }
    if (sink_ == nullptr && makeSink_) {
        sink_ = makeSink_();
        texture_ = sink_ != nullptr ? sink_->create(info_.width, info_.height) : 0;
    }
    if (playing_) {
        const auto elapsed = static_cast<std::uint64_t>(std::max(0.0, std::floor((now - playClock_) * info_.fps)));
        const std::uint64_t to = std::min<std::uint64_t>(playFrom_ + elapsed, info_.frames - 1);
        if (to != playhead_) {
            playhead_ = to;
            {
                std::lock_guard lock(mutex_);
                want_ = playhead_;
            }
            wake_.notify_all();
        }
        if (playhead_ + 1 >= info_.frames) {
            // The last frame: it is shown once decoded, and the clip stops there.
            playing_ = false;
        }
    }
    // The newest decoded frame the clock has reached (while standing: the playhead's frame, exactly).
    assets::VideoFrame pick;
    bool have = false;
    {
        std::lock_guard lock(mutex_);
        while (!queue_.empty()) {
            Queued& q = queue_.front();
            if (q.generation != generation_) {
                queue_.pop_front();
            } else if (q.frame.index <= playhead_) {
                pick = std::move(q.frame);
                have = true;
                queue_.pop_front();
            } else {
                break;
            }
        }
        if (!playing_ && wantPlaying_) {
            wantPlaying_ = false; // it stopped on the last frame
        }
    }
    wake_.notify_all();
    if (have && sink_ != nullptr && texture_ != 0) {
        sink_->write(0, 0, pick.width, pick.height, pick.rgba.data());
        hasPicture_ = true;
        shown_ = pick.index;
    }
}

} // namespace avgen::ui::kit
