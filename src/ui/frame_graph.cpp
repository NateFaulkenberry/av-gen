#include "ui/frame_graph.hpp"

#include <algorithm>

namespace avgen::ui {

void FrameRing::push(double frameIntervalMs, double gpuMs, double cpuMs) {
    clock_ += std::max(frameIntervalMs, 0.0) / 1000.0;
    const FrameSample sample{clock_, frameIntervalMs, gpuMs, cpuMs};
    if (samples_.size() < capacity_) {
        samples_.push_back(sample);
    } else if (capacity_ > 0) {
        samples_[head_] = sample;
        head_ = (head_ + 1) % capacity_;
    }
}

void FrameRing::clear() {
    samples_.clear();
    head_ = 0;
    clock_ = 0.0;
}

FrameGraph FrameRing::graph(FrameSeries series, double seconds, double budgetMs) const {
    FrameGraph g;
    g.peak = budgetMs;
    const std::size_t n = samples_.size();
    std::vector<double> sorted;
    // Oldest first.
    for (std::size_t k = 0; k < n; ++k) {
        const FrameSample& s = samples_[(head_ + k) % n];
        if (s.t < clock_ - seconds) {
            continue;
        }
        const double y = series == FrameSeries::Frame ? s.frameMs : series == FrameSeries::Gpu ? s.gpuMs : s.cpuMs;
        if (y < 0.0) {
            continue;
        }
        g.xs.push_back(s.t - clock_);
        g.ys.push_back(y);
        sorted.push_back(y);
        g.peak = std::max(g.peak, y);
    }
    std::sort(sorted.begin(), sorted.end());
    g.median = sorted.empty() ? 0.0 : sorted[sorted.size() / 2];
    for (std::size_t k = 0; k < g.ys.size(); ++k) {
        if (g.ys[k] >= kLateFrame * budgetMs) {
            g.missX.push_back(g.xs[k]);
            g.missY.push_back(g.ys[k]);
        } else if (g.median > 0.0 && g.ys[k] > 1.5 * g.median) {
            g.spikeX.push_back(g.xs[k]);
            g.spikeY.push_back(g.ys[k]);
        }
    }
    return g;
}

} // namespace avgen::ui
