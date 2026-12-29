#pragma once

// The Studio E2E suite's ImGui-free half (ADR-2690..2693): label and window matching for the item registry, the test
// filter, the layout checks over item rectangles, the screenshot comparison and the report. All of it is plain data so
// the CPU suite checks it (tests/unit/test_studio_e2e_logic.cpp); the half that drives Studio is app/e2e/.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::e2e {

// ---- labels and windows ----

// "Create##studio" -> "Create"; "###id" -> ""; a label with no "##" is itself.
[[nodiscard]] std::string shownLabel(std::string_view label);
struct LabelQuery {
    std::string label;
    bool exact = false;     // the shown label equals `label` (after trimming spaces); else it contains it
    bool fullLabel = false; // compare against the label as submitted, "##id" included
};
[[nodiscard]] bool labelMatches(std::string_view submitted, const LabelQuery& q);
// "" matches any window. Otherwise `wanted` must be contained in the window's name or its root window's name, or the
// window's shown title must equal it ("Settings" matches "Settings###studio-settings").
[[nodiscard]] bool windowMatches(std::string_view window, std::string_view root, std::string_view wanted);

// ---- the filter ----

// What `--e2e <filter>` selects: "all", "smoke", a category ("nav"), a test id ("nav.switch-every-workspace"), or a
// comma list of any of those. A test is selected when any term names its id, its category or one of its tags.
struct TestTags {
    std::string id;
    std::string category;
    std::vector<std::string> tags;
};
[[nodiscard]] bool filterSelects(std::string_view filter, const TestTags& t);
// The terms of a filter that select nothing in `all` (a typo must fail loudly, not run an empty suite).
[[nodiscard]] std::vector<std::string> unknownTerms(std::string_view filter, const std::vector<TestTags>& all);

// ---- layout ----

struct Rect {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    [[nodiscard]] float w() const { return x1 - x0; }
    [[nodiscard]] float h() const { return y1 - y0; }
    [[nodiscard]] bool empty() const { return w() <= 0.0f || h() <= 0.0f; }
};
[[nodiscard]] Rect intersect(const Rect& a, const Rect& b);

// An item cut off at its window's right edge: part of it shows and part does not. Items wholly out of sight (scrolled
// away) are not clipped, they are elsewhere; a window that scrolls horizontally clips nothing by design.
struct LayoutItem {
    std::string label;
    std::string window;
    Rect rect;
    Rect clip; // the window's clip rectangle when it was submitted
};
struct ClipFinding {
    std::string label;
    std::string window;
    float hidden = 0.0f; // points cut off
};
[[nodiscard]] std::vector<ClipFinding> clippedAtRightEdge(const std::vector<LayoutItem>& items, float tolerance = 1.0f);
// Two interactive items in one window whose rectangles overlap by more than `minArea` square points.
struct OverlapFinding {
    std::string a;
    std::string b;
    std::string window;
    float area = 0.0f;
};
[[nodiscard]] std::vector<OverlapFinding> overlappingItems(const std::vector<LayoutItem>& items, float minArea = 16.0f);

// ---- screenshots ----

// Two RGBA8 pictures of the same size. A pixel differs when any channel differs by more than `channelTolerance`.
struct ImageDiff {
    bool sizeMatches = false;
    std::size_t pixels = 0;
    std::size_t differing = 0;
    double meanAbs = 0.0; // mean absolute channel difference over all pixels, 0..255
    [[nodiscard]] double fraction() const { return pixels == 0 ? 1.0 : static_cast<double>(differing) / pixels; }
};
[[nodiscard]] ImageDiff compareImages(int w0, int h0, const std::uint8_t* a, int w1, int h1, const std::uint8_t* b,
                                      int channelTolerance, std::vector<std::uint8_t>* heatmap = nullptr);
struct VisualTolerance {
    int channel = 6;          // per channel, 0..255: antialiasing and the blinking caret are within this
    double fraction = 0.004;  // of pixels: a clock or an fps counter changes this many
};
[[nodiscard]] bool withinTolerance(const ImageDiff& d, const VisualTolerance& t);

// ---- the report ----

enum class Verdict : std::uint8_t { Pass, Fail, Skip, NotRun, ExpectedFail, UnexpectedPass };
[[nodiscard]] const char* verdictName(Verdict v);

struct TestResult {
    std::string id;
    std::string category;
    std::string title;
    std::string screen;     // the workspace or surface the test is about
    std::string component;  // the control or panel
    std::string expected;   // what should happen
    Verdict verdict = Verdict::NotRun;
    std::string detail;     // the actual behaviour, or why skipped
    std::string failedStep; // the step that failed
    std::vector<std::string> steps;      // reproduction: the steps run, in order
    std::vector<std::string> captures;   // file names, relative to the report
    std::vector<std::string> logErrors;  // error/warn lines the app logged during the test
    std::string expectedFailure;         // the branch that fixes a known defect ("ui/114-review-panel")
    double seconds = 0.0;
};
struct Timing {
    std::string test;
    std::string what;   // "open Settings", "switch to Render"
    double ms = 0.0;
    int frames = 0;
    double budgetMs = 0.0; // an outlier when over, and when a frame in it stalled
    // The longest single frame inside the step. A step that is several scripted pointer moves (a menu opened and an item
    // clicked) lasts frames x the frame time whatever the application does; only a stalled frame (more than
    // kStallFrameMs) makes it an outlier. One-frame steps are their own worst frame, so they are judged as before.
    double worstFrameMs = 0.0;
};
inline constexpr double kStallFrameMs = 50.0;
struct ElementCoverage {
    std::string screen;
    std::string kind;   // "button", "menu item", "combo", "input", ...
    std::string label;
    std::string status; // "tested", "hovered", "untested: <why>"
};
struct Report {
    std::string run;     // the filter
    std::string build;   // revision
    std::vector<TestResult> results;
    std::vector<Timing> timings;
    std::vector<ElementCoverage> coverage;
    std::vector<std::string> screens; // screens and workspaces visited
    [[nodiscard]] int count(Verdict v) const;
    // Exit status: 0 when nothing failed (an expected failure is not a failure; an unexpected pass IS, so a fixed
    // defect is noticed and its mark taken off).
    [[nodiscard]] int failures() const;
};
[[nodiscard]] std::string reportMarkdown(const Report& r);
[[nodiscard]] std::string reportJson(const Report& r);
// Several processes' reports (one per category) made into one.
[[nodiscard]] std::optional<Report> reportFromJson(std::string_view text);
[[nodiscard]] Report mergeReports(const std::vector<Report>& parts);

// ---- frame limits
// --------------------------------------------------------------------------------------------------
struct FrameRun {
    int frames = 0;
    double worstMs = 0.0;
    int over33 = 0; // frames that took more than 33 ms
};
// The limits of one stretch of frames.
struct FrameLimits {
    int minFrames = 0;        // fewer: the window was stalled or not being drawn
    double worstMs = 0.0;     // no frame longer than this
    double over33Share = 0.0; // no more than this share of them over 33 ms
};
// The numbers below come from runs with an empty pipeline cache only; tighten them after the first warm run.
// perf.rehearsal-frames: Studio left alone with a heavy project open. Measured with an empty pipeline cache:
// 600 frames, worst 43 ms, 1 over 33.
inline constexpr FrameLimits kRehearsalBaseline{.minFrames = 600, .worstMs = 100.0, .over33Share = 0.02};
// While a rehearsal job draws beside the window, on the same GPU. A job's frame there takes 30 to 70 ms of
// GPU time, which a window frame can have to wait out. A frame of 4.6 s, pipelines built on the window's
// thread, is what this is here to catch.
inline constexpr FrameLimits kRehearsalWhileRendering{
    .minFrames = 600, .worstMs = 250.0, .over33Share = 0.20};
// Empty when the run is within the limits, else what is over them, in words.
[[nodiscard]] std::string judgeFrames(const FrameRun& run, const FrameLimits& limits);

} // namespace avgen::ui::e2e
