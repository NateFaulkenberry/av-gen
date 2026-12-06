#include "core/time.hpp"

#include <algorithm>
#include <cmath>

namespace avgen {

RealtimeClock::RealtimeClock(double maxDelta) : maxDelta_(maxDelta) {}

FrameTime RealtimeClock::tick() {
    const auto now = clock::now();
    if (!started_) {
        started_ = true;
        last_ = now;
        current_.deltaTime = 0.0;
        return current_;
    }
    const double dt = std::chrono::duration<double>(now - last_).count();
    last_ = now;
    current_.deltaTime = std::clamp(dt, 0.0, maxDelta_);
    current_.renderTime += current_.deltaTime;
    current_.frameIndex += 1;
    return current_;
}

void RealtimeClock::seek(double renderTime) {
    current_.renderTime = renderTime;
    current_.deltaTime = 0.0;
    last_ = clock::now();
}

double frameInstant(double start, double fps, std::uint64_t k) {
    const double frames = start * fps;
    const double nearest = std::round(frames);
    if (std::abs(frames - nearest) <= 1.0e-6) {
        return (nearest + static_cast<double>(k)) / fps;
    }
    return start + static_cast<double>(k) / fps;
}

FixedStepClock::FixedStepClock(double fps, double startTime) : fps_(fps), startTime_(startTime) {
    current_.renderTime = startTime_;
}

FrameTime FixedStepClock::tick() {
    if (!started_) {
        started_ = true;
        current_.deltaTime = 0.0;
        current_.renderTime = startTime_; // the start itself, bit for bit; the grid snap applies from frame 1
        return current_;
    }
    current_.frameIndex += 1;
    // The delta is the fixed step itself, not the difference of two instants. Those differ in the
    // last bits, and the autonomous cast is chaotic enough to grow that into metres: a render from
    // 0 drifted up to 114 m from a seek or a trace of the same film, which all step exactly 1/fps
    // (ADR-990).
    current_.deltaTime = 1.0 / fps_;
    current_.renderTime = frameInstant(startTime_, fps_, current_.frameIndex);
    return current_;
}

void FixedStepClock::restartAt(double renderTime) {
    seek(renderTime);
    started_ = false;
}

void FixedStepClock::seek(double renderTime) {
    startTime_ = renderTime;
    current_.frameIndex = 0;
    current_.renderTime = startTime_;
    current_.deltaTime = 0.0;
    started_ = true;
}

} // namespace avgen
