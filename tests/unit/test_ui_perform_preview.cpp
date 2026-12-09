// ADR-2424 (Studio UI overhaul, Phase F, piece F-4): the Perform output preview's logic, at CPU level. The GPU half (the
// blit, its cost) is tests/rendering/test_perform_preview_gpu.cpp.
//
//   * the budget is 0.2 ms; a full window of 60 refreshes whose median is over it switches the preview off, latched
//   * a single hitch does not switch it off
//   * an open output wins: the picture is on output N and nothing is refreshed
//   * the placeholder texts, the refresh cadence and the texture's size

#include "ui/studio/perform_preview.hpp"

#include <catch2/catch_test_macros.hpp>

namespace st = avgen::ui::studio;

TEST_CASE("the preview budget is 0.2 ms and the window is 60 refreshes", "[ui][perform][preview]") {
    CHECK(st::kPreviewBudgetMs == 0.2);
    CHECK(st::kPreviewWindow == 60);
}

TEST_CASE("a preview inside its budget stays on", "[ui][perform][preview]") {
    st::PreviewBudget b;
    for (int i = 0; i < 600; ++i) {
        b.add(0.08);
    }
    CHECK_FALSE(b.over());
    CHECK(b.recent().median == 0.08);
}

TEST_CASE("one hitch does not switch the preview off, a run over budget does", "[ui][perform][preview]") {
    st::PreviewBudget b;
    for (int i = 0; i < 59; ++i) {
        b.add(0.08);
    }
    b.add(4.0); // one stall
    CHECK_FALSE(b.over());
    for (int i = 0; i < 60; ++i) {
        b.add(0.35);
    }
    CHECK(b.over());
    CHECK(b.recent().median > st::kPreviewBudgetMs);
}

TEST_CASE("the switch-off is latched until a new show", "[ui][perform][preview]") {
    st::PreviewBudget b;
    for (int i = 0; i < 60; ++i) {
        b.add(0.5);
    }
    REQUIRE(b.over());
    for (int i = 0; i < 600; ++i) {
        b.add(0.01); // cheap again: it does not come back by itself
    }
    CHECK(b.over());
    b.reset();
    CHECK_FALSE(b.over());
    CHECK(b.recent().samples == 0);
}

TEST_CASE("nothing is decided on a part-filled window", "[ui][perform][preview]") {
    st::PreviewBudget b;
    for (int i = 0; i < 59; ++i) {
        b.add(9.0);
    }
    CHECK_FALSE(b.over());
}

TEST_CASE("a cost that could not be measured is not a sample", "[ui][perform][preview]") {
    st::PreviewBudget b;
    b.add(-1.0);
    CHECK(b.recent().samples == 0);
}

TEST_CASE("median and p99", "[ui][perform][preview]") {
    std::vector<double> v;
    for (int i = 1; i <= 100; ++i) {
        v.push_back(i * 0.001);
    }
    const st::CostSummary s = st::summarise(v);
    CHECK(s.samples == 100);
    CHECK(s.median == (0.050 + 0.051) / 2.0);
    CHECK(s.p99 == 0.099);
    CHECK(s.max == 0.100);
    CHECK(st::summarise({}).samples == 0);
}

TEST_CASE("an open output wins: the picture is on output N", "[ui][perform][preview]") {
    st::PreviewInputs in;
    in.outputsOpen = 1;
    in.firstOutputNumber = 2;
    in.hasFrame = true;
    const st::PreviewDecision d = st::decidePreview(in);
    CHECK(d.mode == st::PreviewMode::OnOutput);
    CHECK(st::previewPlaceholder(d) == "picture is on output 2");
    CHECK_FALSE(d.shouldRefresh(0));
    CHECK_FALSE(d.shouldRefresh(1));
    in.overBudget = true; // the output still decides what the person is told
    CHECK(st::decidePreview(in).mode == st::PreviewMode::OnOutput);
}

TEST_CASE("over budget shows a placeholder and refreshes nothing", "[ui][perform][preview]") {
    st::PreviewInputs in;
    in.overBudget = true;
    in.hasFrame = true;
    const st::PreviewDecision d = st::decidePreview(in);
    CHECK(d.mode == st::PreviewMode::OverBudget);
    CHECK_FALSE(st::previewPlaceholder(d).empty());
    for (std::uint64_t f = 0; f < 10; ++f) {
        CHECK_FALSE(d.shouldRefresh(f));
    }
}

TEST_CASE("a live preview refreshes every second frame; the first copy is taken at once", "[ui][perform][preview]") {
    st::PreviewInputs in;
    in.hasFrame = false;
    const st::PreviewDecision waiting = st::decidePreview(in);
    CHECK(waiting.mode == st::PreviewMode::Waiting);
    CHECK(waiting.shouldRefresh(1)); // an odd frame, but nothing has been copied yet
    in.hasFrame = true;
    const st::PreviewDecision live = st::decidePreview(in);
    CHECK(live.mode == st::PreviewMode::Live);
    CHECK(st::previewPlaceholder(live).empty());
    int due = 0;
    for (std::uint64_t f = 0; f < 60; ++f) {
        due += live.shouldRefresh(f) ? 1 : 0;
    }
    CHECK(due == 30);
}

TEST_CASE("the small texture keeps the target's aspect and is never larger than the target", "[ui][perform][preview]") {
    CHECK(st::previewSizeFor(1920, 1080) == st::PreviewSize{640, 360});
    CHECK(st::previewSizeFor(3840, 2160) == st::PreviewSize{640, 360});
    CHECK(st::previewSizeFor(1080, 1920) == st::PreviewSize{202, 360}); // portrait: height decides
    CHECK(st::previewSizeFor(320, 180) == st::PreviewSize{320, 180});   // already small: not enlarged
    CHECK(st::previewSizeFor(0, 1080) == st::PreviewSize{});
}

TEST_CASE("a measuring run's samples reach the caption's window without latching the preview off", "[ui][perform][preview]") {
    st::PreviewBudget b;
    for (int i = 0; i < 100; ++i) {
        b.add(st::kPreviewBudgetMs * 5.0, false); // well over budget, but only being measured
    }
    CHECK(b.recent().median > 0.0);
    CHECK_FALSE(b.over());
}
