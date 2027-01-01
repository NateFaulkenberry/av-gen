#pragma once

// ADR-3454: how far a loading bar has got. A plain count of pipelines cannot be shown: a fifth of the way through a first
// start a quarter of the time has gone, and one stretch of 20 s lands nothing. So a bar here is a share of the expected
// TIME: a build ships when each share of the pipelines is expected to have landed, and the bar follows the clock between
// real landings, rescaled to how fast this Mac is. It never goes back, never stands still, and is full only when the
// caller says the work is done. Nothing here knows what is being loaded: the projection's bar can use it too.

#include <array>
#include <span>

namespace avgen::startup {

struct CurvePoint {
    double share; // of the pipelines landed, 0..1
    double at;    // of the expected time, 0..1
};

// Measured on a cold start (M2 Max, 160 pipelines) and on one with everything cached.
inline constexpr std::array<CurvePoint, 11> kColdCurve{{{0.0, 0.0},
                                                        {0.05, 0.022},
                                                        {0.10, 0.19},
                                                        {0.20, 0.27},
                                                        {0.25, 0.28},
                                                        {0.30, 0.57},
                                                        {0.40, 0.75},
                                                        {0.50, 0.833},
                                                        {0.60, 0.935},
                                                        {0.80, 0.996},
                                                        {1.0, 1.0}}};
inline constexpr double kColdSeconds = 65.0;
inline constexpr std::array<CurvePoint, 5> kWarmCurve{{{0.0, 0.0}, {0.10, 0.16}, {0.30, 0.35}, {0.60, 0.86}, {1.0, 1.0}}};
inline constexpr double kWarmSeconds = 1.0;

class LoadingProgress {
public:
    // `curve` must outlive this. `pipelines`: how many landings one step of the share is. The bar runs from `from` to
    // `to` while the pipelines land; what comes after is told with atLeast().
    LoadingProgress(std::span<const CurvePoint> curve, double expectedSeconds, int pipelines, double from = 0.0,
                    double to = 1.0);

    // `seconds` since the work began; `share` of it landed (negative: nothing is known). Returns the bar, 0..1.
    double update(double seconds, double share);
    void atLeast(double fraction); // a step after the pipelines was reached
    void finish();                 // full; only this fills it
    [[nodiscard]] double value() const { return value_; }

private:
    [[nodiscard]] double expectedAt(double share) const;

    std::span<const CurvePoint> curve_;
    double expected_;
    double step_;
    double from_;
    double to_;
    double value_ = 0.0;
    double floor_ = 0.0;
    double lastSeconds_ = 0.0;
    double lastShare_ = 0.0;
    double pace_ = 1.0; // this Mac's time over the expected time
};

} // namespace avgen::startup
