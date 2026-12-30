#include "ui/kit/clip_player.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

#ifdef __APPLE__
#include <pthread/qos.h>
#endif

namespace avgen::ui::kit {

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

ClipPlayer::Stats ClipPlayer::stats() const {
    std::lock_guard lock(mutex_);
    return stats_;
}

void ClipPlayer::work() {
#ifdef __APPLE__
    // The picture someone is watching: the decode keeps its pace while builds and renders load every core.
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    auto opened = assets::openClipReader(file_);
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
    const double fps = workerInfo_.fps;
    std::uint64_t next = 0;           // the frame the reader returns next
    bool positioned = false;          // the reader has been positioned and returns `next` next
    std::uint64_t lastGeneration = 0; // the generation the worker last served
    bool served = false;              // standing: the playhead's frame of `lastGeneration` was delivered
    std::uint64_t servedWant = 0;
    assets::VideoFrame frame;         // the reader writes here; its buffer is swapped with a ring slot's
    clip::DecoderCosts costs;         // measured: a frame read on, and a reposition
    for (;;) {
        std::uint64_t want = 0;
        std::uint64_t generation = 0;
        bool playing = false;
        int slot = -1;
        clip::DecodeStep plan;
        {
            std::unique_lock lock(mutex_);
            const auto pending = [&] {
                if (stopping_) {
                    return true;
                }
                if (generation_ != lastGeneration) {
                    return ring_.hasFree();
                }
                if (!wantPlaying_) {
                    return !(served && servedWant == want_) && ring_.hasFree(); // standing: the playhead's frame, once
                }
                // Playing: ahead of the clock, while the ring has room.
                return ring_.hasFree() &&
                       (!positioned || next <= std::min<std::uint64_t>(want_ + clip::kAhead, frames - 1));
            };
            wake_.wait(lock, pending);
            if (stopping_) {
                return;
            }
            want = want_;
            generation = generation_;
            playing = wantPlaying_;
            if (generation != lastGeneration) {
                // A jump. The reader is still where `next` says: a step forward, or play from the frame just shown,
                // reads on instead of restarting at a keyframe.
                lastGeneration = generation;
                served = false;
            }
            if (positioned && playing) {
                plan = clip::planPlaying(next, want, fps, costs, reader.info().keyframes, frames);
            } else {
                plan.seek = !positioned || next != want; // standing: exactly the wanted frame
                plan.seekTo = want;
            }
            slot = ring_.acquire();
            std::swap(frame.rgba, ring_.slot(slot).pixels);
        }
        const auto giveBack = [&] {
            if (slot >= 0) {
                std::lock_guard lock(mutex_);
                std::swap(frame.rgba, ring_.slot(slot).pixels);
                ring_.abandon(slot);
            }
        };
        const auto readStart = std::chrono::steady_clock::now();
        if (plan.seek) {
            if (auto s = reader.seek(plan.seekTo); !s) {
                giveBack();
                std::lock_guard lock(mutex_);
                error_ = s.error().message;
                return;
            }
            next = std::min<std::uint64_t>(plan.seekTo, frames - 1);
            positioned = true;
        }
        const std::uint64_t from = next;
        auto read = reader.readNext(frame, plan.dropDisposable);
        if (!read) {
            giveBack();
            std::lock_guard lock(mutex_);
            error_ = read.error().message;
            return;
        }
        if (!*read) {
            giveBack();
            // The file ended before its last counted frame: nothing more to decode until a jump, which repositions.
            positioned = false;
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return stopping_ || generation_ != lastGeneration; });
            if (stopping_) {
                return;
            }
            continue;
        }
        next = frame.index + 1;
        const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - readStart).count();
        if (plan.seek) {
            costs.seekSeconds = took; // what a reposition costs here: the lead the next one takes
        } else {
            // Per clip frame the reader moved on (dropping, one read can pass several).
            const double per = took / static_cast<double>(std::max<std::uint64_t>(1, frame.index + 1 - from));
            double& cost = plan.dropDisposable ? costs.dropSeconds : costs.frameSeconds;
            cost = cost > 0.0 ? cost + (per - cost) * 0.2 : per;
        }
        if (!playing) {
            served = true;
            servedWant = want;
        }
        std::lock_guard lock(mutex_);
        ++stats_.decoded;
        if (frame.index > from && !plan.seek) {
            stats_.dropped += frame.index - from; // passed over undecoded, to catch up with the clock
        }
        auto& s = ring_.slot(slot);
        std::swap(frame.rgba, s.pixels);
        s.width = frame.width;
        s.height = frame.height;
        if (generation == generation_) {
            ring_.publish(slot, frame.index, generation);
        } else {
            ring_.abandon(slot);
        }
    }
}

void ClipPlayer::jump(std::uint64_t frame) {
    playhead_ = std::min<std::uint64_t>(frame, info_.frames > 0 ? info_.frames - 1 : 0);
    playFrom_ = playhead_;
    playClock_ = clock_;
    rebase_ = true; // the clip's time zero is the next pump, so later pumps fall on its grid
    ++jumps_;
    follow_.reset();
    followAt_ = 0.0;
    {
        std::lock_guard lock(mutex_);
        want_ = playhead_;
        ++generation_;
        ring_.clear();
        wantPlaying_ = playing_;
    }
    wake_.notify_all();
}

double ClipPlayer::playSeconds() const {
    if (!(info_.fps > 0.0)) {
        return 0.0;
    }
    return static_cast<double>(playFrom_) / info_.fps + (clockRunning() ? std::max(0.0, clock_ - playClock_) : 0.0);
}

void ClipPlayer::followSound(double seconds) {
    if (!clockRunning()) {
        return;
    }
    const double dt = followAt_ > 0.0 ? clock_ - followAt_ : period_.seconds();
    followAt_ = clock_;
    playClock_ -= follow_.update(seconds - playSeconds(), dt, period_.seconds());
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
    if (clock_ > 0.0) {
        period_.add(now - clock_);
    }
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
    if (playing_ && rebase_) {
        playClock_ = now;
    }
    rebase_ = false;
    if (playing_) {
        const std::uint64_t to = clip::frameAt(playFrom_, now - playClock_, info_.fps, period_.seconds(), info_.frames);
        if (to > playhead_) { // forward only: a correction toward the sound may step the clock back by a pump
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
    int slot = -1;
    {
        std::lock_guard lock(mutex_);
        std::size_t dropped = 0;
        slot = ring_.take(playhead_, generation_, &dropped);
        stats_.dropped += dropped;
        if (!playing_ && wantPlaying_) {
            wantPlaying_ = false; // it stopped on the last frame
        }
    }
    if (slot >= 0) {
        // The slot is this thread's until released: the decoder never writes a held slot.
        const auto& s = ring_.slot(slot);
        if (sink_ != nullptr && texture_ != 0) {
            sink_->write(0, 0, s.width, s.height, s.pixels.data());
            hasPicture_ = true;
            shown_ = s.index;
        }
        std::lock_guard lock(mutex_);
        ++stats_.shown;
        ring_.release(slot);
    }
    wake_.notify_all();
}

} // namespace avgen::ui::kit
