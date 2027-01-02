#include "core/startup_progress.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::startup {

namespace {
constexpr double kMost = 0.99;     // never shown as more than this before finish()
constexpr double kPerSecond = 0.6; // the fastest the bar moves, so a burst of landings is not a jump
constexpr double kCreep = 0.002;   // of what is left, each second: never still
constexpr double kAhead = 0.05;    // the share the clock may run ahead by: a measured stretch has one pipeline ending it
} // namespace

LoadingProgress::LoadingProgress(std::span<const CurvePoint> curve, double expectedSeconds, int pipelines, double from,
                                 double to)
    : curve_(curve), expected_(expectedSeconds), step_(1.0 / pipelines), from_(from), to_(to), value_(from) {}

double LoadingProgress::expectedAt(double share) const {
    share = std::clamp(share, 0.0, 1.0);
    for (std::size_t i = 1; i < curve_.size(); ++i) {
        const CurvePoint& a = curve_[i - 1];
        const CurvePoint& b = curve_[i];
        if (share <= b.share) {
            return a.at + (b.at - a.at) * (share - a.share) / (b.share - a.share);
        }
    }
    return 1.0;
}

double LoadingProgress::update(double seconds, double share) {
    const double dt = std::max(0.0, seconds - lastSeconds_);
    lastSeconds_ = std::max(lastSeconds_, seconds);
    if (share > lastShare_) {
        lastShare_ = share;
        const double reached = expectedAt(share);
        floor_ = std::max(floor_, reached);
        if (reached > 0.05) { // before that the first landings say nothing about this Mac
            pace_ = std::clamp(seconds / (reached * expected_), 0.25, 6.0);
        }
    }
    // Where the clock says we are, coming up to the next landing expected and never past it before it happens.
    const double ceiling = share < 0.0 ? 1.0 : expectedAt(lastShare_ + std::max(step_, kAhead));
    double target = seconds / (expected_ * pace_);
    const double knee = 0.9 * ceiling;
    if (target > knee) {
        const double room = ceiling - knee;
        target = room > 0.0 ? ceiling - room * std::exp(-(target - knee) / room) : ceiling;
    }
    target = from_ + (to_ - from_) * std::max(target, floor_);
    const double stepped = std::min(target, value_ + kPerSecond * dt);
    const double crept = value_ + kCreep * dt * std::max(0.0, kMost - value_);
    value_ = std::max({value_, std::min(stepped, kMost), crept});
    return value_;
}

void LoadingProgress::atLeast(double fraction) { value_ = std::max(value_, std::min(fraction, kMost)); }
void LoadingProgress::finish() { value_ = 1.0; }

} // namespace avgen::startup
