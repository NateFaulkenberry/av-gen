#pragma once

// ADR-2445: the evidence that a black frame in the middle of a render is the GPU's failure and not the scene's. A scene
// may cut to black on purpose (a blackout on a beat, an end card); a frame the GPU only partly ran reads back black too,
// and then its GPU time collapses against its neighbours' (Neon Dreams hybrid, 2026-12-10: 180-210 ms against about
// 480 ms). The watch keeps each frame's GPU time and answers whether one frame's time fell under half the median of the
// last few lit frames'. Pure logic, no GPU types, so a unit test reaches it.

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <vector>

namespace avgen::app {

class GpuTimeWatch {
public:
    static constexpr std::size_t kWindow = 5;
    static constexpr double kCollapseFraction = 0.5;
    // A cheap frame's time is noise (a 96x54 test frame costs under a millisecond and varies by multiples between
    // frames), so a collapse is evidence only against a baseline that is itself heavy: the failures this guards are
    // frames of hundreds of milliseconds (Neon Dreams: about 480 ms) that came back at 180-210.
    static constexpr double kMinBaselineMs = 100.0;

    // a frame's GPU time, in ms; negative = unavailable (ignored)
    void record(std::uint64_t frame, double ms) {
        if (ms >= 0.0) {
            times_[frame] = ms;
            while (!times_.empty() && times_.begin()->first + 64 < frame) {
                times_.erase(times_.begin());
            }
        }
    }
    // a lit frame has been delivered: its time joins the baseline
    void noteLit(std::uint64_t frame) {
        if (const auto it = times_.find(frame); it != times_.end()) {
            baseline_.push_back(it->second);
            while (baseline_.size() > kWindow) {
                baseline_.pop_front();
            }
        }
    }
    // true only when `frame`'s time is known, a baseline of at least 3 lit frames exists with a median of at least
    // kMinBaselineMs, and the time is under half that median; with no time or too little history there is no evidence, and the answer is false
    [[nodiscard]] bool collapsed(std::uint64_t frame) const {
        const auto it = times_.find(frame);
        if (it == times_.end() || baseline_.size() < 3) {
            return false;
        }
        std::vector<double> sorted(baseline_.begin(), baseline_.end());
        std::sort(sorted.begin(), sorted.end());
        const double median = sorted[sorted.size() / 2];
        return median >= kMinBaselineMs && it->second < kCollapseFraction * median;
    }
    [[nodiscard]] double medianBaseline() const {
        if (baseline_.empty()) {
            return -1.0;
        }
        std::vector<double> sorted(baseline_.begin(), baseline_.end());
        std::sort(sorted.begin(), sorted.end());
        return sorted[sorted.size() / 2];
    }
    [[nodiscard]] double timeOf(std::uint64_t frame) const {
        const auto it = times_.find(frame);
        return it == times_.end() ? -1.0 : it->second;
    }

private:
    std::map<std::uint64_t, double> times_;
    std::deque<double> baseline_;
};

} // namespace avgen::app
