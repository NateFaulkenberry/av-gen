#include "ui/studio/perform_preview.hpp"

#include <algorithm>
#include <cmath>
#include <fmt/format.h>

namespace avgen::ui::studio {

CostSummary summarise(std::vector<double> samples) {
    CostSummary s;
    s.samples = samples.size();
    if (samples.empty()) {
        return s;
    }
    std::sort(samples.begin(), samples.end());
    const std::size_t n = samples.size();
    s.median = (n % 2 == 1) ? samples[n / 2] : 0.5 * (samples[n / 2 - 1] + samples[n / 2]);
    // The nearest-rank 99th percentile.
    const std::size_t rank = static_cast<std::size_t>(std::ceil(0.99 * static_cast<double>(n)));
    s.p99 = samples[std::min(n - 1, rank == 0 ? 0 : rank - 1)];
    s.max = samples.back();
    return s;
}

void PreviewBudget::add(double ms, bool latch) {
    if (!(ms >= 0.0)) {
        return; // a cost that could not be measured is not a sample
    }
    if (ring_.size() < window_) {
        ring_.push_back(ms);
    } else {
        ring_[next_] = ms;
    }
    next_ = (next_ + 1) % window_;
    if (latch && ring_.size() >= window_ && summarise(ring_).median > budgetMs_) {
        over_ = true;
    }
}

CostSummary PreviewBudget::recent() const {
    return summarise(ring_);
}

void PreviewBudget::reset() {
    ring_.clear();
    next_ = 0;
    over_ = false;
}

bool PreviewDecision::shouldRefresh(std::uint64_t frameIndex) const {
    if (mode != PreviewMode::Live && mode != PreviewMode::Waiting) {
        return false;
    }
    // While waiting the first copy is taken at once.
    return mode == PreviewMode::Waiting || frameIndex % kPreviewEveryFrames == 0;
}

PreviewDecision decidePreview(const PreviewInputs& in) {
    PreviewDecision d;
    if (in.outputsOpen > 0) {
        d.mode = PreviewMode::OnOutput;
        d.output = in.firstOutputNumber == 0 ? 1 : in.firstOutputNumber;
    } else if (in.overBudget) {
        d.mode = PreviewMode::OverBudget;
    } else {
        d.mode = in.hasFrame ? PreviewMode::Live : PreviewMode::Waiting;
    }
    return d;
}

std::string previewPlaceholder(const PreviewDecision& d) {
    switch (d.mode) {
    case PreviewMode::Live: return {};
    case PreviewMode::OnOutput: return fmt::format("picture is on output {}", d.output);
    case PreviewMode::OverBudget:
        return fmt::format("preview off: it went over its {:.1f} ms budget, so the show keeps the time", kPreviewBudgetMs);
    case PreviewMode::Waiting: return "waiting for a frame";
    }
    return {};
}

PreviewSize previewSizeFor(std::uint32_t targetWidth, std::uint32_t targetHeight) {
    if (targetWidth == 0 || targetHeight == 0) {
        return {};
    }
    const double scale = std::min({1.0, static_cast<double>(kPreviewMaxWidth) / targetWidth,
                                   static_cast<double>(kPreviewMaxHeight) / targetHeight});
    const auto even = [](double v) { return std::max<std::uint32_t>(2, static_cast<std::uint32_t>(std::lround(v / 2.0)) * 2); };
    return {even(targetWidth * scale), even(targetHeight * scale)};
}

} // namespace avgen::ui::studio
