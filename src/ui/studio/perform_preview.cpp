#include "ui/studio/perform_preview.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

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

PreviewDecision decidePreview(const PreviewInputs& in) {
    PreviewDecision d;
    if (in.outputsOpen > 0) {
        d.mode = PreviewMode::OnOutput;
        d.output = in.firstOutputNumber == 0 ? 1 : in.firstOutputNumber;
    } else {
        d.mode = in.pictureReady ? PreviewMode::Live : PreviewMode::Waiting;
    }
    return d;
}

std::string previewPlaceholder(const PreviewDecision& d) {
    switch (d.mode) {
    case PreviewMode::Live: return {};
    case PreviewMode::OnOutput: return fmt::format("picture is on output {}", d.output);
    case PreviewMode::Waiting: return "waiting for a frame";
    }
    return {};
}

PreviewSize performTargetSize(PreviewSize frame, double panelWidth, double panelHeight, bool published) {
    if (frame.width == 0 || frame.height == 0) {
        return {};
    }
    if (published) {
        return frame;
    }
    if (panelWidth < 1.0 || panelHeight < 1.0) {
        return {};
    }
    const double scale = std::min({1.0, panelWidth / frame.width, panelHeight / frame.height});
    const auto side = [scale](std::uint32_t v) {
        return std::max<std::uint32_t>(16, static_cast<std::uint32_t>(std::lround(v * scale)));
    };
    return {side(frame.width), side(frame.height)};
}

bool sameShape(PreviewSize a, PreviewSize b) {
    if (a.width == 0 || a.height == 0 || b.width == 0 || b.height == 0) {
        return false;
    }
    const auto x = static_cast<std::int64_t>(a.width) * b.height;
    const auto y = static_cast<std::int64_t>(a.height) * b.width;
    return std::llabs(x - y) <= static_cast<std::int64_t>(std::max({a.width, a.height, b.width, b.height}));
}

bool keepTarget(PreviewSize current, PreviewSize wanted) {
    return sameShape(current, wanted) && current.width + 2 >= wanted.width &&
           current.width <= wanted.width + wanted.width / 4;
}

} // namespace avgen::ui::studio
