// ADR-3343: what size the live target is while Perform is on screen.

#include "ui/studio/perform_target.hpp"

#include <catch2/catch_test_macros.hpp>

namespace st = avgen::ui::studio;

TEST_CASE("Perform's live target is the output frame's shape at the panel's pixels", "[ui][perform][target]") {
    const st::TargetSize frame{1920, 1080};
    CHECK(st::performTargetSize(frame, 3500.0, 2400.0, false) == frame); // never above the frame
    CHECK(st::performTargetSize(frame, 1280.0, 900.0, false) == st::TargetSize{1280, 720});
    CHECK(st::performTargetSize(frame, 1600.0, 450.0, false) == st::TargetSize{800, 450});
    CHECK(st::performTargetSize({1080, 1920}, 1600.0, 960.0, false) == st::TargetSize{540, 960});
    CHECK(st::performTargetSize(frame, 640.0, 360.0, true) == frame); // somebody outside is shown it
    CHECK(st::performTargetSize(frame, 0.0, 0.0, false) == st::TargetSize{});
    CHECK(st::performTargetSize({0, 1080}, 640.0, 360.0, false) == st::TargetSize{});
}

TEST_CASE("a panel that changes a little keeps the live target", "[ui][perform][target]") {
    CHECK(st::keepTarget({1280, 720}, {1280, 720}));
    CHECK(st::keepTarget({1280, 720}, {1200, 675}));
    CHECK_FALSE(st::keepTarget({1280, 720}, {1400, 788})); // grown: sharper is due
    CHECK_FALSE(st::keepTarget({1920, 1080}, {960, 540}));
    CHECK_FALSE(st::keepTarget({1280, 664}, {1280, 720})); // the editor canvas's shape
    CHECK_FALSE(st::keepTarget({0, 0}, {1280, 720}));
}

TEST_CASE("frame times summarise to a median, a 99th percentile and a maximum", "[ui][perform][target]") {
    std::vector<double> v;
    for (int i = 100; i >= 1; --i) {
        v.push_back(i * 0.001);
    }
    const st::CostSummary s = st::summarise(v);
    CHECK(s.samples == 100);
    CHECK(s.median == (0.050 + 0.051) / 2.0);
    CHECK(s.p99 == 0.099);
    CHECK(s.max == 0.100);
    CHECK(st::summarise({}).samples == 0);
}
