#pragma once

// The frame-time history and its classification (ADR-1100; shared with Perform's monitor, ADR-2407 piece F-5).
//
// Both the legacy Performance panel and Perform's monitor plot the same thing: the last N seconds of one series
// (frame interval, GPU or CPU), the budget line, the late frames and the spikes. The arithmetic lives here once,
// ImGui-free, so the two cannot disagree about what a spike or a miss is:
//
//   late          a frame that took 1.5x the budget or more, so that the screen showed the one before it again. One a
//                 little over the budget still makes its refresh: it is not counted.
//   spike         a frame longer than 1.5x the window's median that is not late
//
// A sample below zero (no GPU timing yet) is skipped.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::ui {

// How many times its budget a late frame took, at least.
inline constexpr double kLateFrame = 1.5;

enum class FrameSeries : std::uint8_t { Frame, Gpu, Cpu };

struct FrameSample {
    double t = 0.0, frameMs = 0.0, gpuMs = -1.0, cpuMs = 0.0;
};

struct FrameGraph {
    std::vector<double> xs, ys;           // x = seconds relative to now (<= 0), oldest first
    std::vector<double> spikeX, spikeY;
    std::vector<double> missX, missY;     // late
    double median = 0.0;
    double peak = 0.0;                    // at least the budget, for the y axis
};

class FrameRing {
public:
    // 30 s at well over 240 fps.
    static constexpr std::size_t kDefaultCapacity = 8192;
    explicit FrameRing(std::size_t capacity = kDefaultCapacity) : capacity_(capacity) {}

    // One presented frame. The ring keeps its own clock, advanced by the frame interval.
    void push(double frameIntervalMs, double gpuMs, double cpuMs);
    [[nodiscard]] double clock() const { return clock_; }
    [[nodiscard]] std::size_t size() const { return samples_.size(); }
    void clear();

    // The last `seconds` of `series`, classified against `budgetMs`.
    [[nodiscard]] FrameGraph graph(FrameSeries series, double seconds, double budgetMs) const;

private:
    std::size_t capacity_;
    std::vector<FrameSample> samples_;
    std::size_t head_ = 0; // the oldest sample once full
    double clock_ = 0.0;
};

} // namespace avgen::ui
