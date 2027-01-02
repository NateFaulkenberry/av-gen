// ADR-3454: the loading bar never goes back, never stands still, and is full only when the work is done.
#include "core/startup_progress.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen::startup;

namespace {
LoadingProgress cold() { return LoadingProgress(kColdCurve, kColdSeconds, 160, 0.02, 0.92); }

// The shares landed at each second of a cold start, as measured: a long stretch with nothing after a quarter of them.
double measuredShare(double t) {
    if (t < 13.0) return 0.10 * t / 13.0;
    if (t < 18.0) return 0.10 + 0.15 * (t - 13.0) / 5.0;
    if (t < 38.0) return 0.25; // nothing lands for 20 s
    if (t < 60.0) return 0.25 + 0.35 * (t - 38.0) / 22.0;
    return t < 65.0 ? 0.60 + 0.40 * (t - 60.0) / 5.0 : 1.0;
}
} // namespace

TEST_CASE("the loading bar always moves forward, also while nothing lands", "[adr3454][startup]") {
    auto bar = cold();
    double last = 0.0;
    for (double t = 0.5; t <= 65.0; t += 0.5) {
        const double v = bar.update(t, measuredShare(t));
        INFO("t " << t << " v " << v);
        CHECK(v > last);
        CHECK(v < 1.0);
        last = v;
    }
}

TEST_CASE("the loading bar keeps close to the time gone by", "[adr3454][startup]") {
    auto bar = cold();
    for (double t = 0.5; t <= 65.0; t += 0.5) {
        const double v = bar.update(t, measuredShare(t));
        INFO("t " << t << " v " << v);
        CHECK(v < 0.02 + 0.90 * t / 65.0 + 0.20);
        CHECK(v > 0.90 * t / 65.0 - 0.20);
    }
}

TEST_CASE("the loading bar never goes back and is not full before the end", "[adr3454][startup]") {
    auto bar = cold();
    double last = 0.0;
    // A Mac three times slower, and shares that drop (more pipelines were asked for).
    for (double t = 1.0; t <= 400.0; t += 1.0) {
        double share = measuredShare(t / 3.0);
        if (static_cast<int>(t) % 7 == 0) share *= 0.8;
        const double v = bar.update(t, share);
        CHECK(v >= last);
        CHECK(v < 1.0);
        last = v;
    }
    bar.atLeast(0.97);
    CHECK(bar.value() >= 0.97);
    bar.atLeast(0.5);
    CHECK(bar.value() >= 0.97);
    bar.finish();
    CHECK(bar.value() == 1.0);
}

TEST_CASE("the loading bar does not jump when everything lands at once", "[adr3454][startup]") {
    auto bar = cold();
    bar.update(0.5, 0.0);
    const double a = bar.update(1.0, 0.0);
    const double b = bar.update(1.03, 1.0);
    CHECK(b - a < 0.05);
}

TEST_CASE("the loading bar with nothing known still moves", "[adr3454][startup]") {
    auto bar = cold();
    double last = 0.0;
    for (double t = 1.0; t < 200.0; t += 1.0) {
        const double v = bar.update(t, -1.0);
        CHECK(v > last);
        CHECK(v < 1.0);
        last = v;
    }
}
