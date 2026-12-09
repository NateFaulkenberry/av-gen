#pragma once

// The Perform output preview, as logic (ADR-2424; Studio UI overhaul plan Phase F, piece F-4). ImGui-free and GPU-free: the
// GPU half is `app::PerformPreview`, which blits the live target into a small texture; this file decides *whether* the
// preview may run, how big it is, how often it is refreshed, and what Perform says instead when it may not.
//
// The rule it protects is "nothing may cost the show a frame":
//   * the budget is 0.2 ms per refresh (CPU encode and submit, plus the pass's GPU time when the adapter can time it);
//   * the cost of the last 60 refreshes is kept; when their median is over budget the preview is switched off for the rest
//     of the show (latched, so it cannot flap in and out of a struggling show), and Perform shows a placeholder;
//   * with an output window open the picture is on that output and the preview does not run at all.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace avgen::ui::studio {

inline constexpr double kPreviewBudgetMs = 0.2;
inline constexpr std::size_t kPreviewWindow = 60;
// The preview refreshes on every second frame: a monitor does not need 60 Hz, and it halves the cost.
inline constexpr std::uint64_t kPreviewEveryFrames = 2;
// The largest size of the small texture; the live target's aspect is kept.
inline constexpr std::uint32_t kPreviewMaxWidth = 640;
inline constexpr std::uint32_t kPreviewMaxHeight = 360;

struct CostSummary {
    std::size_t samples = 0;
    double median = 0.0;
    double p99 = 0.0;
    double max = 0.0;
};
[[nodiscard]] CostSummary summarise(std::vector<double> samples);

// The rolling cost of the preview's refreshes, and the latch.
class PreviewBudget {
public:
    explicit PreviewBudget(double budgetMs = kPreviewBudgetMs, std::size_t window = kPreviewWindow)
        : budgetMs_(budgetMs), window_(window) {}
    // One refresh's total cost in ms.
    // `latch` false keeps the sample for the caption without ever tripping the over-budget latch (measuring runs).
    void add(double ms, bool latch = true);
    // Latched once a full window's median is over the budget; only `reset` (a new show) clears it.
    [[nodiscard]] bool over() const { return over_; }
    [[nodiscard]] CostSummary recent() const; // over the window
    [[nodiscard]] double budgetMs() const { return budgetMs_; }
    void reset();

private:
    double budgetMs_;
    std::size_t window_;
    std::vector<double> ring_;
    std::size_t next_ = 0;
    bool over_ = false;
};

enum class PreviewMode : std::uint8_t {
    Live,        // the small texture is current: draw it
    OnOutput,    // an output window is open: the picture is there
    OverBudget,  // the preview exceeded its budget and is off for this show
    Waiting,     // no frame has been copied yet
};

struct PreviewInputs {
    std::size_t outputsOpen = 0;
    std::size_t firstOutputNumber = 0; // 1-based, the first open output's place in the project's list
    bool overBudget = false;
    bool hasFrame = false;
};
struct PreviewDecision {
    PreviewMode mode = PreviewMode::Waiting;
    std::size_t output = 0;
    // Whether the GPU half should refresh the texture this frame (Live and Waiting only, and only on a due frame).
    [[nodiscard]] bool shouldRefresh(std::uint64_t frameIndex) const;
};
[[nodiscard]] PreviewDecision decidePreview(const PreviewInputs& in);
// "picture is on output 2", "preview off: over its 0.2 ms budget", "waiting for a frame"; empty for Live.
[[nodiscard]] std::string previewPlaceholder(const PreviewDecision& d);

struct PreviewSize {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    [[nodiscard]] bool operator==(const PreviewSize&) const = default;
};
// The live target's aspect inside kPreviewMaxWidth x kPreviewMaxHeight; never larger than the target itself.
[[nodiscard]] PreviewSize previewSizeFor(std::uint32_t targetWidth, std::uint32_t targetHeight);

// What Perform draws: the decision, the small texture (an ImGui texture id) and its numbers.
struct PreviewView {
    PreviewDecision decision;
    std::uint64_t texture = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    CostSummary cost; // the budget window, for the caption
};

} // namespace avgen::ui::studio
