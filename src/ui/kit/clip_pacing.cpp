#include "ui/kit/clip_pacing.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::ui::kit::clip {

void PumpPeriod::add(double dt) {
    if (!(dt >= 1.0 / 480.0 && dt <= 1.0 / 15.0)) {
        return;
    }
    recent_[next_] = dt;
    next_ = (next_ + 1) % kKeep;
    count_ = std::min(count_ + 1, kKeep);
}

double PumpPeriod::seconds() const {
    if (count_ == 0) {
        return 1.0 / 60.0;
    }
    double sorted[kKeep];
    std::copy(recent_, recent_ + count_, sorted);
    std::nth_element(sorted, sorted + count_ / 2, sorted + count_);
    return sorted[count_ / 2];
}

std::uint64_t frameAt(std::uint64_t from, double elapsed, double fps, double pumpPeriod, std::uint64_t frames) {
    if (frames == 0) {
        return 0;
    }
    const std::uint64_t last = frames - 1;
    if (!(fps > 0.0) || !(elapsed > 0.0)) {
        return std::min(from, last);
    }
    // Half a pump late, at most half a clip frame: the pumps sit between the clip's frame changes.
    const double phase = std::clamp(0.5 * pumpPeriod * fps, 0.0, 0.5);
    const double advanced = std::floor(elapsed * fps + phase);
    if (advanced >= static_cast<double>(last)) {
        return last;
    }
    return std::min(last, from + static_cast<std::uint64_t>(advanced));
}

double SoundFollow::update(double error, double dt, double pumpPeriod) {
    if (!(dt > 0.0) || !(pumpPeriod > 0.0) || !std::isfinite(error)) {
        return 0.0;
    }
    error_ += (error - error_) * (dt / (kSoundSmoothing + dt));
    if (std::abs(error_) < std::max(pumpPeriod, kSoundSlack)) {
        return 0.0;
    }
    const double shift = std::trunc(error_ / pumpPeriod) * pumpPeriod;
    error_ -= shift;
    return shift;
}

DecodeStep planPlaying(std::uint64_t next, std::uint64_t want, double fps, const DecoderCosts& costs,
                       const std::vector<std::uint64_t>& keyframes, std::uint64_t frames) {
    DecodeStep step;
    const std::uint64_t last = frames > 0 ? frames - 1 : 0;
    if (next > want + kAhead + 1) {
        step.seek = true; // past the clock: it jumped back
        step.seekTo = std::min(last, want);
        return step;
    }
    if (next + kLate >= want || !(fps > 0.0)) {
        return step; // on time, or only a moment late: every frame
    }
    step.dropDisposable = true;
    // How long reading on (dropping) takes to catch up, if it can: it gains on the clock only by its spare time.
    const double behind = static_cast<double>(want - next);
    const double perFrame = std::max(costs.dropSeconds > 0.0 ? costs.dropSeconds : costs.frameSeconds, 0.0);
    const double spare = 1.0 - perFrame * fps;
    const double readOn = spare > 0.05 ? behind * perFrame / spare : 1e9;
    if (behind <= kMaxLag * fps || readOn <= 0.25) {
        return step;
    }
    // Too far behind to read on: land ahead of the clock, where it will be once the reposition is done.
    const double lead = (std::max(costs.seekSeconds, 0.0) + perFrame) * fps;
    const auto target = static_cast<std::uint64_t>(std::ceil(static_cast<double>(want) + lead));
    const auto key = std::lower_bound(keyframes.begin(), keyframes.end(), target);
    step.seek = true;
    step.dropDisposable = false;
    step.seekTo = key != keyframes.end() && *key <= last ? *key : std::min(last, target);
    return step;
}

FrameRing::FrameRing(std::size_t slots) : slots_(std::max<std::size_t>(slots, 2)), state_(slots_.size(), State::Free) {}

int FrameRing::acquire() {
    for (std::size_t i = 0; i < state_.size(); ++i) {
        if (state_[i] == State::Free) {
            state_[i] = State::Writing;
            return static_cast<int>(i);
        }
    }
    return -1;
}

void FrameRing::publish(int slot, std::uint64_t index, std::uint64_t generation) {
    auto& s = slots_[static_cast<std::size_t>(slot)];
    s.index = index;
    s.generation = generation;
    state_[static_cast<std::size_t>(slot)] = State::Ready;
}

void FrameRing::abandon(int slot) { state_[static_cast<std::size_t>(slot)] = State::Free; }

int FrameRing::take(std::uint64_t playhead, std::uint64_t generation, std::size_t* dropped) {
    int best = -1;
    for (std::size_t i = 0; i < state_.size(); ++i) {
        if (state_[i] != State::Ready) {
            continue;
        }
        if (slots_[i].generation != generation) {
            state_[i] = State::Free;
            continue;
        }
        if (slots_[i].index <= playhead && (best < 0 || slots_[i].index > slots_[static_cast<std::size_t>(best)].index)) {
            best = static_cast<int>(i);
        }
    }
    if (best < 0) {
        return -1;
    }
    const std::uint64_t chosen = slots_[static_cast<std::size_t>(best)].index;
    std::size_t n = 0;
    for (std::size_t i = 0; i < state_.size(); ++i) {
        if (state_[i] == State::Ready && static_cast<int>(i) != best && slots_[i].index < chosen) {
            state_[i] = State::Free;
            ++n;
        }
    }
    state_[static_cast<std::size_t>(best)] = State::Held;
    if (dropped != nullptr) {
        *dropped = n;
    }
    return best;
}

void FrameRing::release(int slot) { state_[static_cast<std::size_t>(slot)] = State::Free; }

void FrameRing::clear() {
    for (auto& st : state_) {
        if (st == State::Ready) {
            st = State::Free;
        }
    }
}

std::size_t FrameRing::ready() const { return static_cast<std::size_t>(std::count(state_.begin(), state_.end(), State::Ready)); }

std::size_t FrameRing::ready(std::uint64_t generation) const {
    std::size_t n = 0;
    for (std::size_t i = 0; i < state_.size(); ++i) {
        if (state_[i] == State::Ready && slots_[i].generation == generation) {
            ++n;
        }
    }
    return n;
}

bool FrameRing::hasFree() const { return std::find(state_.begin(), state_.end(), State::Free) != state_.end(); }

} // namespace avgen::ui::kit::clip
