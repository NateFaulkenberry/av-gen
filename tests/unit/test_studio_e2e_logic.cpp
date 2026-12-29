// ADR-2690..2693: the Studio E2E suite's ImGui-free half -- how a test finds a control by its words, which tests a
// filter runs, the layout checks, the screenshot comparison and the report.

#include "ui/e2e/e2e_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <vector>

using namespace avgen::ui::e2e;

TEST_CASE("e2e labels match what is shown, not the id after ##", "[studio][e2e]") {
    CHECK(shownLabel("Create##studio") == "Create");
    CHECK(shownLabel("###hidden").empty());
    CHECK(shownLabel("Plain") == "Plain");
    CHECK(labelMatches("Create##studio", {"Create", true, false}));
    CHECK_FALSE(labelMatches("Create##studio", {"studio", false, false}));
    // An icon glyph before the word still matches by containment, not exactly.
    CHECK(labelMatches("\xee\x80\x81 Render", {"Render", false, false}));
    CHECK_FALSE(labelMatches("\xee\x80\x81 Render", {"Render", true, false}));
    // The id form, for controls with no words.
    CHECK(labelMatches("##location", {"##location", true, true}));
    CHECK_FALSE(labelMatches("Anything", {"", false, false}));
}

TEST_CASE("e2e windows match by name, root or shown title", "[studio][e2e]") {
    CHECK(windowMatches("Settings###studio-settings", "", "###studio-settings"));
    CHECK(windowMatches("Settings###studio-settings", "", "Settings"));
    CHECK(windowMatches("##Menu_00", "##Menu_00", "##Menu_"));
    CHECK(windowMatches("Home##studio/##home-left_1234", "Home##studio", "Home##studio"));
    CHECK(windowMatches("anything", "", ""));
    CHECK_FALSE(windowMatches("Render", "Render", "Create"));
}

TEST_CASE("e2e filter selects by id, category or tag, and names its typos", "[studio][e2e]") {
    const std::vector<TestTags> all{{"nav.switcher", "nav", {"smoke"}}, {"regress.notes", "regress", {"regress"}}};
    CHECK(filterSelects("all", all[0]));
    CHECK(filterSelects("smoke", all[0]));
    CHECK_FALSE(filterSelects("smoke", all[1]));
    CHECK(filterSelects("nav, regress", all[1]));
    CHECK(filterSelects("regress.notes", all[1]));
    CHECK(unknownTerms("nav,navv", all) == std::vector<std::string>{"navv"});
    CHECK(unknownTerms("all", all).empty());
}

TEST_CASE("e2e clipping finds controls cut off at a window's right edge", "[studio][e2e]") {
    const Rect clip{0, 0, 100, 100};
    std::vector<LayoutItem> items{
        {"fits", "w", Rect{10, 10, 90, 20}, clip},
        {"cut", "w", Rect{60, 30, 140, 40}, clip},        // 40 points hidden
        {"scrolled away", "w", Rect{10, 200, 90, 210}, clip}, // out of sight vertically: elsewhere, not cut
        {"half below", "w", Rect{60, 95, 140, 115}, clip},    // mostly below the fold
    };
    const auto found = clippedAtRightEdge(items);
    REQUIRE(found.size() == 1);
    CHECK(found[0].label == "cut");
    CHECK(found[0].hidden == 40.0f);
}

TEST_CASE("e2e overlap ignores containment and finds collisions", "[studio][e2e]") {
    const Rect clip{0, 0, 500, 500};
    std::vector<LayoutItem> items{
        {"row", "w", Rect{0, 0, 200, 20}, clip},
        {"button in row", "w", Rect{150, 2, 190, 18}, clip},
        {"a", "w", Rect{0, 40, 100, 60}, clip},
        {"b", "w", Rect{80, 40, 180, 60}, clip}, // 20x20 overlap with a
        {"other window", "v", Rect{0, 40, 100, 60}, clip},
    };
    const auto found = overlappingItems(items);
    REQUIRE(found.size() == 1);
    CHECK(found[0].a == "a");
    CHECK(found[0].b == "b");
}

TEST_CASE("e2e image comparison counts pixels beyond the tolerance", "[studio][e2e]") {
    std::vector<std::uint8_t> a(4 * 4 * 4, 100);
    std::vector<std::uint8_t> b = a;
    b[0] = 103;   // within 6
    b[4] = 200;   // pixel 1 differs
    std::vector<std::uint8_t> heat;
    const ImageDiff d = compareImages(4, 4, a.data(), 4, 4, b.data(), 6, &heat);
    CHECK(d.sizeMatches);
    CHECK(d.differing == 1);
    CHECK(heat.size() == a.size());
    CHECK(heat[4] == 255);
    CHECK_FALSE(withinTolerance(d, VisualTolerance{6, 0.01}));
    CHECK(withinTolerance(d, VisualTolerance{6, 0.1}));
    CHECK_FALSE(compareImages(4, 4, a.data(), 2, 2, b.data(), 6).sizeMatches);
}

TEST_CASE("e2e report: an expected failure is green, an unexpected pass is not", "[studio][e2e]") {
    Report r;
    r.run = "smoke";
    TestResult pass{"a", "nav", "t"};
    pass.verdict = Verdict::Pass;
    TestResult known{"b", "regress", "t"};
    known.verdict = Verdict::ExpectedFail;
    known.expectedFailure = "ui/114-review-panel";
    r.results = {pass, known};
    CHECK(r.failures() == 0);
    TestResult fixed{"c", "regress", "t"};
    fixed.verdict = Verdict::UnexpectedPass;
    r.results.push_back(fixed);
    CHECK(r.failures() == 1);
    const std::string md = reportMarkdown(r);
    CHECK(md.find("ui/114-review-panel") != std::string::npos);
    CHECK(md.find("UNEXPECTED PASS") != std::string::npos);
    // Round trip through JSON, and merge two processes' reports.
    const auto back = reportFromJson(reportJson(r));
    REQUIRE(back);
    CHECK(back->results.size() == 3);
    CHECK(back->results[1].verdict == Verdict::ExpectedFail);
    const Report merged = mergeReports({*back, *back});
    CHECK(merged.results.size() == 6);
    CHECK(merged.failures() == 2);
}

TEST_CASE("a timing is an outlier only when it is over budget and a frame in it stalled (ADR-2893)", "[studio][e2e]") {
    Report r;
    // Fourteen scripted pointer frames at the app's ordinary 15 ms: slow in total, nothing stalled.
    r.timings.push_back({"t", "menu then item", 216.0, 14, 200.0, 15.4});
    // One long frame inside a short step: a stall.
    r.timings.push_back({"t", "stalled", 260.0, 4, 200.0, 190.0});
    // A one-frame step is its own worst frame.
    r.timings.push_back({"t", "one frame", 230.0, 1, 200.0, 230.0});
    const std::string md = reportMarkdown(r);
    const auto line = [&](const std::string& what) {
        const auto at = md.find(what);
        return md.substr(at, md.find('\n', at) - at);
    };
    CHECK(line("menu then item").find("OUTLIER") == std::string::npos);
    CHECK(line("stalled").find("OUTLIER") != std::string::npos);
    CHECK(line("one frame").find("OUTLIER") != std::string::npos);
    const Report back = mergeReports({r});
    REQUIRE(back.timings.size() == 3);
    CHECK(back.timings[0].worstFrameMs > 0.0);
}

TEST_CASE("the rehearsal frame check fails a frozen window and passes a smooth one", "[studio][e2e]") {
    using namespace avgen::ui::e2e;
    CHECK(judgeFrames({.frames = 600, .worstMs = 43.1, .over33 = 1}, kRehearsalBaseline).empty());
    CHECK(judgeFrames({.frames = 2147, .worstMs = 180.0, .over33 = 300}, kRehearsalWhileRendering).empty());
    // As measured with glass pipelines built on the window's thread.
    const std::string frozen =
        judgeFrames({.frames = 2147, .worstMs = 4617.9, .over33 = 279}, kRehearsalWhileRendering);
    CHECK(frozen.find("4618 ms") != std::string::npos);
    CHECK_FALSE(
        judgeFrames({.frames = 2147, .worstMs = 180.0, .over33 = 600}, kRehearsalWhileRendering).empty());
    CHECK_FALSE(judgeFrames({.frames = 40, .worstMs = 20.0, .over33 = 0}, kRehearsalWhileRendering).empty());
}
