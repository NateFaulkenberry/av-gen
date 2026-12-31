#include "ui/e2e/e2e_logic.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>

namespace avgen::ui::e2e {

using json = nlohmann::json;

namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    return s;
}

std::vector<std::string> splitTerms(std::string_view filter) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= filter.size()) {
        const std::size_t comma = filter.find(',', start);
        const std::string_view term =
            trim(filter.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start));
        if (!term.empty()) {
            out.emplace_back(term);
        }
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

bool termSelects(std::string_view term, const TestTags& t) {
    if (term == "all" || term == t.id || term == t.category) {
        return true;
    }
    return std::find(t.tags.begin(), t.tags.end(), term) != t.tags.end();
}

} // namespace

std::string shownLabel(std::string_view label) {
    const std::size_t hash = label.find("##");
    return std::string(hash == std::string_view::npos ? label : label.substr(0, hash));
}

bool labelMatches(std::string_view submitted, const LabelQuery& q) {
    if (q.fullLabel) {
        return q.exact ? submitted == q.label : submitted.find(q.label) != std::string_view::npos;
    }
    const std::string shown = shownLabel(submitted);
    if (q.label.empty()) {
        return false;
    }
    if (q.exact) {
        return trim(shown) == trim(q.label);
    }
    return shown.find(q.label) != std::string::npos;
}

bool windowMatches(std::string_view window, std::string_view root, std::string_view wanted) {
    if (wanted.empty()) {
        return true;
    }
    if (window.find(wanted) != std::string_view::npos || root.find(wanted) != std::string_view::npos) {
        return true;
    }
    return trim(shownLabel(window)) == wanted || trim(shownLabel(root)) == wanted;
}

bool filterSelects(std::string_view filter, const TestTags& t) {
    for (const std::string& term : splitTerms(filter)) {
        if (termSelects(term, t)) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> unknownTerms(std::string_view filter, const std::vector<TestTags>& all) {
    std::vector<std::string> out;
    for (const std::string& term : splitTerms(filter)) {
        const bool any = std::any_of(all.begin(), all.end(), [&](const TestTags& t) { return termSelects(term, t); });
        if (!any) {
            out.push_back(term);
        }
    }
    return out;
}

Rect intersect(const Rect& a, const Rect& b) {
    return Rect{std::max(a.x0, b.x0), std::max(a.y0, b.y0), std::min(a.x1, b.x1), std::min(a.y1, b.y1)};
}

std::vector<ClipFinding> clippedAtRightEdge(const std::vector<LayoutItem>& items, float tolerance) {
    std::vector<ClipFinding> out;
    for (const LayoutItem& it : items) {
        if (it.rect.empty() || it.clip.empty()) {
            continue;
        }
        const Rect seen = intersect(it.rect, it.clip);
        if (seen.empty()) {
            continue; // wholly out of sight: scrolled away, not cut
        }
        // Vertically in view (at least half of it), so a row half scrolled out at the bottom is not counted.
        if (seen.h() < it.rect.h() * 0.5f) {
            continue;
        }
        const float hidden = it.rect.x1 - it.clip.x1;
        if (hidden > tolerance) {
            out.push_back(ClipFinding{it.label, it.window, hidden});
        }
    }
    return out;
}

std::vector<OverlapFinding> overlappingItems(const std::vector<LayoutItem>& items, float minArea) {
    std::vector<OverlapFinding> out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        for (std::size_t j = i + 1; j < items.size(); ++j) {
            const LayoutItem& a = items[i];
            const LayoutItem& b = items[j];
            if (a.window != b.window || a.rect.empty() || b.rect.empty()) {
                continue;
            }
            const Rect both = intersect(a.rect, b.rect);
            if (both.empty()) {
                continue;
            }
            // An item inside another (a button in a selectable row, a chip on a card) is a composite, not a collision.
            const float area = both.w() * both.h();
            const bool contained = (std::abs(both.w() - a.rect.w()) < 0.5f && std::abs(both.h() - a.rect.h()) < 0.5f) ||
                                   (std::abs(both.w() - b.rect.w()) < 0.5f && std::abs(both.h() - b.rect.h()) < 0.5f);
            if (!contained && area > minArea) {
                out.push_back(OverlapFinding{a.label, b.label, a.window, area});
            }
        }
    }
    return out;
}

ImageDiff compareImages(int w0, int h0, const std::uint8_t* a, int w1, int h1, const std::uint8_t* b,
                        int channelTolerance, std::vector<std::uint8_t>* heatmap) {
    ImageDiff d;
    d.sizeMatches = w0 == w1 && h0 == h1 && w0 > 0 && h0 > 0 && a != nullptr && b != nullptr;
    if (!d.sizeMatches) {
        return d;
    }
    d.pixels = static_cast<std::size_t>(w0) * static_cast<std::size_t>(h0);
    if (heatmap != nullptr) {
        heatmap->assign(d.pixels * 4, 0);
    }
    double sum = 0.0;
    for (std::size_t p = 0; p < d.pixels; ++p) {
        int worst = 0;
        for (int c = 0; c < 3; ++c) {
            const int diff = std::abs(static_cast<int>(a[p * 4 + c]) - static_cast<int>(b[p * 4 + c]));
            worst = std::max(worst, diff);
            sum += diff;
        }
        const bool differs = worst > channelTolerance;
        d.differing += differs ? 1 : 0;
        if (heatmap != nullptr) {
            // The new picture dimmed, with the differing pixels in red.
            const std::uint8_t grey = static_cast<std::uint8_t>((b[p * 4] + b[p * 4 + 1] + b[p * 4 + 2]) / 9);
            (*heatmap)[p * 4 + 0] = differs ? 255 : grey;
            (*heatmap)[p * 4 + 1] = differs ? 0 : grey;
            (*heatmap)[p * 4 + 2] = differs ? 0 : grey;
            (*heatmap)[p * 4 + 3] = 255;
        }
    }
    d.meanAbs = sum / (static_cast<double>(d.pixels) * 3.0);
    return d;
}

bool withinTolerance(const ImageDiff& d, const VisualTolerance& t) {
    return d.sizeMatches && d.fraction() <= t.fraction;
}

const char* verdictName(Verdict v) {
    switch (v) {
    case Verdict::Pass: return "PASS";
    case Verdict::Fail: return "FAIL";
    case Verdict::Skip: return "SKIP";
    case Verdict::NotRun: return "NOT RUN";
    case Verdict::ExpectedFail: return "EXPECTED FAIL";
    case Verdict::UnexpectedPass: return "UNEXPECTED PASS";
    }
    return "?";
}

namespace {
std::optional<Verdict> verdictFrom(std::string_view s) {
    for (Verdict v : {Verdict::Pass, Verdict::Fail, Verdict::Skip, Verdict::NotRun, Verdict::ExpectedFail,
                      Verdict::UnexpectedPass}) {
        if (s == verdictName(v)) {
            return v;
        }
    }
    return std::nullopt;
}

std::string mdCell(std::string s) {
    for (char& c : s) {
        if (c == '\n' || c == '|') {
            c = c == '|' ? '/' : ' ';
        }
    }
    return s;
}
} // namespace

int Report::count(Verdict v) const {
    return static_cast<int>(std::count_if(results.begin(), results.end(), [v](const TestResult& t) { return t.verdict == v; }));
}

int Report::failures() const {
    return count(Verdict::Fail) + count(Verdict::NotRun) + count(Verdict::UnexpectedPass);
}

std::string reportMarkdown(const Report& r) {
    std::string out;
    out += "# Studio E2E report\n\n";
    out += fmt::format("Run: `{}`  \nBuild: {}\n\n", r.run, r.build.empty() ? "unknown" : r.build);
    out += "| Total | Passed | Failed | Expected fail | Unexpected pass | Skipped | Not run |\n";
    out += "|---|---|---|---|---|---|---|\n";
    out += fmt::format("| {} | {} | {} | {} | {} | {} | {} |\n\n", r.results.size(), r.count(Verdict::Pass),
                       r.count(Verdict::Fail), r.count(Verdict::ExpectedFail), r.count(Verdict::UnexpectedPass),
                       r.count(Verdict::Skip), r.count(Verdict::NotRun));
    out += r.failures() == 0 ? "**Result: green** (expected failures are known defects with a fix in flight).\n\n"
                             : fmt::format("**Result: {} failure(s).**\n\n", r.failures());

    // Failures first: what needs fixing.
    bool anyFail = false;
    for (const TestResult& t : r.results) {
        if (t.verdict != Verdict::Fail && t.verdict != Verdict::NotRun && t.verdict != Verdict::UnexpectedPass &&
            t.verdict != Verdict::ExpectedFail) {
            continue;
        }
        if (!anyFail) {
            out += "## Failures and known defects\n\n";
            anyFail = true;
        }
        out += fmt::format("### {} `{}`: {}\n\n", verdictName(t.verdict), t.id, t.title);
        out += fmt::format("- **Screen:** {}\n- **Component:** {}\n", t.screen.empty() ? "-" : t.screen,
                           t.component.empty() ? "-" : t.component);
        out += fmt::format("- **Expected:** {}\n- **Actual:** {}\n", t.expected.empty() ? "-" : t.expected,
                           t.detail.empty() ? "-" : t.detail);
        if (!t.failedStep.empty()) {
            out += fmt::format("- **Failed at step:** {}\n", t.failedStep);
        }
        if (!t.expectedFailure.empty()) {
            out += fmt::format("- **Known defect, fix in flight on:** `{}`\n", t.expectedFailure);
        }
        if (!t.steps.empty()) {
            out += "- **Reproduction:**\n";
            for (std::size_t i = 0; i < t.steps.size(); ++i) {
                out += fmt::format("  {}. {}\n", i + 1, t.steps[i]);
            }
        }
        for (const std::string& c : t.captures) {
            out += fmt::format("- **Screenshot:** [{}]({})\n", c, c);
        }
        if (!t.logErrors.empty()) {
            out += "- **Log:**\n\n```\n";
            for (const std::string& l : t.logErrors) {
                out += l + "\n";
            }
            out += "```\n";
        }
        out += "\n";
    }

    out += "## Every test\n\n| Verdict | Test | Category | Seconds | Detail |\n|---|---|---|---|---|\n";
    for (const TestResult& t : r.results) {
        out += fmt::format("| {} | `{}` | {} | {:.1f} | {} |\n", verdictName(t.verdict), t.id, t.category, t.seconds,
                           mdCell(t.detail.size() > 160 ? t.detail.substr(0, 157) + "..." : t.detail));
    }
    out += "\n";

    if (!r.screens.empty()) {
        std::set<std::string> uniq(r.screens.begin(), r.screens.end());
        out += "## Screens and workspaces covered\n\n";
        for (const std::string& s : uniq) {
            out += "- " + s + "\n";
        }
        out += "\n";
    }

    if (!r.timings.empty()) {
        out += "## Timings\n\n| Test | Interaction | ms | frames | worst frame ms | budget ms | |\n|---|---|---|---|---|---|---|\n";
        std::vector<Timing> sorted = r.timings;
        std::sort(sorted.begin(), sorted.end(), [](const Timing& a, const Timing& b) { return a.ms > b.ms; });
        for (const Timing& t : sorted) {
            const bool outlier = t.budgetMs > 0.0 && t.ms > t.budgetMs && t.worstFrameMs > kStallFrameMs;
            out += fmt::format("| `{}` | {} | {:.1f} | {} | {:.1f} | {:.0f} | {} |\n", t.test, mdCell(t.what), t.ms,
                               t.frames, t.worstFrameMs, t.budgetMs, outlier ? "**OUTLIER**" : "");
        }
        out += "\n";
    }

    if (!r.coverage.empty()) {
        std::map<std::string, std::pair<int, int>> perScreen; // tested, untested
        for (const ElementCoverage& c : r.coverage) {
            auto& p = perScreen[c.screen];
            (c.status.rfind("untested", 0) == 0 ? p.second : p.first) += 1;
        }
        out += "## Interactive elements\n\n| Screen | Tested | Untested |\n|---|---|---|\n";
        for (const auto& [screen, p] : perScreen) {
            out += fmt::format("| {} | {} | {} |\n", screen, p.first, p.second);
        }
        out += "\n### Untested elements and why\n\n";
        bool any = false;
        for (const ElementCoverage& c : r.coverage) {
            if (c.status.rfind("untested", 0) == 0) {
                out += fmt::format("- {} / {} `{}`: {}\n", c.screen, c.kind, mdCell(c.label), c.status);
                any = true;
            }
        }
        if (!any) {
            out += "None.\n";
        }
        out += "\n";
    }
    return out;
}

std::string reportJson(const Report& r) {
    json j;
    j["run"] = r.run;
    j["build"] = r.build;
    j["results"] = json::array();
    for (const TestResult& t : r.results) {
        j["results"].push_back({{"id", t.id}, {"category", t.category}, {"title", t.title}, {"screen", t.screen},
                                {"component", t.component}, {"expected", t.expected},
                                {"verdict", verdictName(t.verdict)}, {"detail", t.detail},
                                {"failedStep", t.failedStep}, {"steps", t.steps}, {"captures", t.captures},
                                {"logErrors", t.logErrors}, {"expectedFailure", t.expectedFailure},
                                {"seconds", t.seconds}});
    }
    j["timings"] = json::array();
    for (const Timing& t : r.timings) {
        j["timings"].push_back({{"test", t.test}, {"what", t.what}, {"ms", t.ms}, {"frames", t.frames},
                                {"budgetMs", t.budgetMs}, {"worstFrameMs", t.worstFrameMs}});
    }
    j["coverage"] = json::array();
    for (const ElementCoverage& c : r.coverage) {
        j["coverage"].push_back({{"screen", c.screen}, {"kind", c.kind}, {"label", c.label}, {"status", c.status}});
    }
    j["screens"] = r.screens;
    j["counts"] = {{"total", r.results.size()},          {"pass", r.count(Verdict::Pass)},
                   {"fail", r.count(Verdict::Fail)},     {"expectedFail", r.count(Verdict::ExpectedFail)},
                   {"unexpectedPass", r.count(Verdict::UnexpectedPass)}, {"skip", r.count(Verdict::Skip)},
                   {"notRun", r.count(Verdict::NotRun)}, {"failures", r.failures()}};
    return j.dump(2);
}

std::optional<Report> reportFromJson(std::string_view text) {
    const json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return std::nullopt;
    }
    Report r;
    r.run = j.value("run", "");
    r.build = j.value("build", "");
    for (const json& t : j.value("results", json::array())) {
        TestResult x;
        x.id = t.value("id", "");
        x.category = t.value("category", "");
        x.title = t.value("title", "");
        x.screen = t.value("screen", "");
        x.component = t.value("component", "");
        x.expected = t.value("expected", "");
        x.verdict = verdictFrom(t.value("verdict", "")).value_or(Verdict::NotRun);
        x.detail = t.value("detail", "");
        x.failedStep = t.value("failedStep", "");
        x.steps = t.value("steps", std::vector<std::string>{});
        x.captures = t.value("captures", std::vector<std::string>{});
        x.logErrors = t.value("logErrors", std::vector<std::string>{});
        x.expectedFailure = t.value("expectedFailure", "");
        x.seconds = t.value("seconds", 0.0);
        r.results.push_back(std::move(x));
    }
    for (const json& t : j.value("timings", json::array())) {
        r.timings.push_back(Timing{t.value("test", ""), t.value("what", ""), t.value("ms", 0.0), t.value("frames", 0),
                                   t.value("budgetMs", 0.0), t.value("worstFrameMs", 0.0)});
    }
    for (const json& c : j.value("coverage", json::array())) {
        r.coverage.push_back(
            ElementCoverage{c.value("screen", ""), c.value("kind", ""), c.value("label", ""), c.value("status", "")});
    }
    r.screens = j.value("screens", std::vector<std::string>{});
    return r;
}

Report mergeReports(const std::vector<Report>& parts) {
    Report out;
    std::vector<std::string> runs;
    for (const Report& p : parts) {
        runs.push_back(p.run);
        if (out.build.empty()) {
            out.build = p.build;
        }
        out.results.insert(out.results.end(), p.results.begin(), p.results.end());
        out.timings.insert(out.timings.end(), p.timings.begin(), p.timings.end());
        out.coverage.insert(out.coverage.end(), p.coverage.begin(), p.coverage.end());
        out.screens.insert(out.screens.end(), p.screens.begin(), p.screens.end());
    }
    for (const std::string& s : runs) {
        out.run += (out.run.empty() ? "" : ", ") + s;
    }
    return out;
}

std::string judgeFrames(const FrameRun& run, const FrameLimits& limits) {
    std::string over;
    const auto add = [&](const std::string& what) { over += (over.empty() ? "" : "; ") + what; };
    if (run.frames < limits.minFrames) {
        add(fmt::format("only {} frames, at least {} expected", run.frames, limits.minFrames));
    }
    if (run.worstMs > limits.worstMs) {
        add(fmt::format("the worst frame took {:.0f} ms, limit {:.0f}", run.worstMs, limits.worstMs));
    }
    if (run.over33 > limits.over33Share * static_cast<double>(run.frames)) {
        add(fmt::format("{} of {} frames over 33 ms, limit {:.0f}%", run.over33, run.frames, limits.over33Share * 100.0));
    }
    return over;
}

} // namespace avgen::ui::e2e
