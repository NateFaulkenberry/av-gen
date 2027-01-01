// C1 (ADR-2360, the result viewer): the viewer's decisions, without a window. What is checked:
//   - the rail: results are grouped by iteration newest first, a review render goes to the iteration that asked for it
//     (not the one running when it finished), moments are in time order, and a result from an earlier scene reads
//     "older version"; a reopened project (the journal's reviews and `output.list`) shows #1's results as older;
//   - the default pair: the newest iteration's first moment against the previous iteration's same moment; one
//     iteration alone is single; a new iteration clears the person's picks; picks survive otherwise;
//   - the modes (single, wipe, side by side, flip; the comparing ones need a B), flip toggling, swap;
//   - the zoom and pan: wheel zoom keeps the point under the cursor, pan never loses the image, one transform for
//     both images, the image-point mapping the notes use, and 1:1.

#include "ui/workspace/result_viewer_logic.hpp"

#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/review_set_logic.hpp"

#include <fmt/format.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using namespace avgen;
using namespace avgen::ui::workspace;
using Catch::Approx;
using nlohmann::json;

namespace {

json output(std::string job, std::string created, std::string path, bool current) {
    return json{{"manifest", "/p/" + job + ".avgen-render.json"},
                {"job", job},
                {"tool", "render.capture"},
                {"kind", "capture"},
                {"state", "completed"},
                {"created", std::move(created)},
                {"current", current},
                {"provenance", json{{"render", json{{"tier", "offline"}, {"history", "seek"}}}}},
                {"files", json::array({json{{"path", std::move(path)}, {"bytes", 10}, {"sha256", "0123456789abcdef"},
                                            {"present", true}}})}};
}

// Iteration n runs from minute 10(n-1) to minute 10(n-1)+1 of 10:00 on the 6th.
IterationLog iterations(int count) {
    app::JournalState j;
    for (int n = 1; n <= count; ++n) {
        app::JournalIteration it;
        it.id = "s-1/task-" + std::to_string(n);
        it.n = n;
        it.at = fmt::format("2026-12-06T{:02d}:{:02d}:00Z", 10 + (n - 1) / 6, (n - 1) * 10 % 60);
        app::JournalOutcome o;
        o.iteration = it.id;
        o.state = "completed";
        o.at = fmt::format("2026-12-06T{:02d}:{:02d}:00Z", 10 + (n - 1) / 6, ((n - 1) * 10 + 1) % 60);
        o.changedTargets = {"post/bloom/intensity"}; // review renders follow a change: work, not chat (ADR-2651)
        it.outcome = o;
        j.iterations.push_back(it);
    }
    IterationLog log;
    log.reset(j, "s-1");
    return log;
}
IterationLog twoIterations() { return iterations(2); }

// Each iteration's review renders finished after its outcome: the window alone would not own them.
struct World {
    IterationLog log = twoIterations();
    std::vector<ResultCard> cards;
    std::map<std::string, ResultAttachment> attached;
    World() {
        json outs = json::array();
        const auto add = [&](const std::string& job, const std::string& at, const std::string& moment, double time,
                             const std::string& iteration, bool current) {
            outs.push_back(output(job, at, "/p/renders/review/" + job + ".png", current));
            attached[job] = {iteration, moment, time};
        };
        // Newest first, as output.list returns them. #2 current, #1 not.
        add("b4", "2026-12-06T10:12:04Z", "outro", 90.0, "s-1/task-2", true);
        add("b3", "2026-12-06T10:12:03Z", "chorus", 60.0, "s-1/task-2", true);
        add("a4", "2026-12-06T10:02:04Z", "outro", 90.0, "s-1/task-1", false);
        add("a3", "2026-12-06T10:02:03Z", "chorus", 60.0, "s-1/task-1", false);
        outs.push_back(output("hand", "2026-12-06T09:00:00Z", "/p/hand.png", false));
        cards = parseOutputs(json{{"outputs", outs}});
    }
    std::vector<ResultGroup> groups() const {
        return groupResults(cards, iterationWindows(log), ResultFilter::Everything, {}, attached);
    }
};

} // namespace

TEST_CASE("The rail groups review renders by the iteration that asked for them, with older versions marked",
          "[ui][create][viewer][rail]") {
    World w;
    const auto groups = w.groups();
    REQUIRE(groups.size() == 3);
    CHECK(groups[0].title == "Iteration 2");
    CHECK(groups[1].title == "Iteration 1");
    CHECK(groups[2].title == "Other results");
    REQUIRE(groups[0].cards.size() == 2);
    CHECK(groups[0].cards[0].moment == "chorus"); // time order, not newest first
    CHECK(groups[0].cards[1].moment == "outro");
    CHECK(groups[0].cards[0].title == "chorus");
    CHECK(groups[0].cards[0].n == 2);
    CHECK(groups[0].cards[0].tier == "offline");
    CHECK(groups[0].cards[0].history == "seek");
    CHECK_FALSE(groups[0].cards[0].older);
    REQUIRE(groups[1].cards.size() == 2);
    CHECK(groups[1].cards[0].older);
    CHECK(cardNote(groups[1].cards[0]) == "older version");
    CHECK(cardNote(groups[0].cards[0]).empty());
    CHECK(cardLabel(groups[0].cards[0]) == "#2 chorus");
    CHECK(cardLabel(groups[2].cards[0]) == "Other: hand");
    // Without the attachment the renders fall in whichever run window holds their time: here #1's tail end is missed.
    const auto plain = groupResults(w.cards, iterationWindows(w.log), ResultFilter::Everything);
    CHECK(plain.size() != groups.size());
}

TEST_CASE("The default pair is the newest iteration against the previous one at the same moment",
          "[ui][create][viewer]") {
    World w;
    const auto groups = w.groups();
    const PairChoice pair = defaultPair(groups);
    CHECK(pair.a == "b3"); // iteration 2's first moment
    CHECK(pair.b == "a3"); // iteration 1's same moment
    CHECK(pair.iteration == "s-1/task-2");
    const PairChoice outro = defaultPair(groups, "outro");
    CHECK(outro.a == "b4");
    CHECK(outro.b == "a4");

    ViewerState state;
    reconcile(state, groups);
    CHECK(state.a == "b3");
    CHECK(state.b == "a3"); // ready to compare
    CHECK(effectiveMode(state) == ViewMode::Single);
    CHECK_FALSE(state.picked);
}

TEST_CASE("One iteration alone opens single; hand-made renders pair the newest two", "[ui][create][viewer]") {
    IterationLog log = twoIterations();
    std::map<std::string, ResultAttachment> attached{{"a3", {"s-1/task-1", "chorus", 60.0}}};
    const auto cards = parseOutputs(json{{"outputs", json::array({output("a3", "2026-12-06T10:02:03Z", "/p/a3.png", true)})}});
    const auto groups = groupResults(cards, iterationWindows(log), ResultFilter::Everything, {}, attached);
    ViewerState state;
    reconcile(state, groups);
    CHECK(state.a == "a3");
    CHECK(state.b.empty());
    CHECK(effectiveMode(state) == ViewMode::Single);
    setMode(state, ViewMode::SideBySide);
    CHECK(effectiveMode(state) == ViewMode::Single); // a comparing mode needs a B

    const auto hand = parseOutputs(json{{"outputs", json::array({output("h2", "2026-12-06T09:10:00Z", "/p/h2.png", true),
                                                                  output("h1", "2026-12-06T09:00:00Z", "/p/h1.png", true)})}});
    const auto handGroups = groupResults(hand, {}, ResultFilter::Everything);
    const PairChoice pair = defaultPair(handGroups);
    CHECK(pair.a == "h2");
    CHECK(pair.b == "h1");
    CHECK(defaultPair({}).a.empty());
}

TEST_CASE("A person's pick survives until another iteration arrives, and a vanished result falls back to the default",
          "[ui][create][viewer]") {
    World w;
    auto groups = w.groups();
    ViewerState state;
    reconcile(state, groups);
    pickA(state, "b4");
    pickB(state, "a4");
    setMode(state, ViewMode::SideBySide);
    reconcile(state, groups);
    CHECK(state.a == "b4");
    CHECK(state.b == "a4");
    CHECK(state.picked);
    CHECK(effectiveMode(state) == ViewMode::SideBySide);

    // A third iteration's first frame arrives: the viewer opens it against #2 at its moment, and the picks are cleared.
    w.log = iterations(3);
    json outs = json::array({output("c3", "2026-12-06T10:22:00Z", "/p/c3.png", true)});
    for (const auto& c : w.cards) {
        outs.push_back(output(c.job, c.at, c.image, c.current));
    }
    w.cards = parseOutputs(json{{"outputs", outs}});
    w.attached["c3"] = {"s-1/task-3", "chorus", 60.0};
    groups = w.groups();
    setMode(state, ViewMode::Single); // no longer comparing: an old result being looked at gives way
    reconcile(state, groups);
    CHECK(state.a == "c3");
    CHECK(state.b == "b3");
    CHECK_FALSE(state.picked);
    CHECK(effectiveMode(state) == ViewMode::Single);

    // A result that is gone: the default again.
    state.a = "nope";
    reconcile(state, groups);
    CHECK(state.a == "c3");
}

TEST_CASE("A late-arriving counterpart completes the default pair", "[ui][create][viewer]") {
    World w;
    auto cards = w.cards;
    std::erase_if(cards, [](const ResultCard& c) { return c.job == "a3" || c.job == "a4"; });
    const auto groups = groupResults(cards, iterationWindows(w.log), ResultFilter::Everything, {}, w.attached);
    ViewerState state;
    reconcile(state, groups);
    CHECK(state.a == "b3");
    CHECK(state.b.empty());
    reconcile(state, w.groups()); // iteration 1's renders finish
    CHECK(state.b == "a3");
    CHECK(state.mode == ViewMode::Single);
}

TEST_CASE("Modes: flip toggles A and B in place, swap exchanges them, showMoment opens a named moment",
          "[ui][create][viewer]") {
    World w;
    const auto groups = w.groups();
    ViewerState state;
    reconcile(state, groups);
    toggleFlip(state); // not in flip mode: nothing
    CHECK_FALSE(state.flipB);
    setMode(state, ViewMode::Flip);
    toggleFlip(state);
    CHECK(state.flipB);
    toggleFlip(state);
    CHECK_FALSE(state.flipB);
    setMode(state, ViewMode::Flip);
    CHECK_FALSE(state.flipB); // entering flip starts at A
    swapAB(state);
    CHECK(state.a == "a3");
    CHECK(state.b == "b3");
    showMoment(state, groups, "outro");
    CHECK(state.a == "b4");
    CHECK(state.b == "a4");
    CHECK_FALSE(state.picked);
    CHECK(modeFromName("wipe") == ViewMode::Wipe);
    CHECK(modeFromName("side") == ViewMode::SideBySide);
    CHECK_FALSE(modeFromName("nope").has_value());
}

TEST_CASE("Zoom keeps the point under the cursor, pan stays on the image, one transform serves both images",
          "[ui][create][viewer][zoom]") {
    const ViewRect pane{100.0f, 50.0f, 800.0f, 450.0f};
    const float iw = 1600.0f;
    const float ih = 900.0f; // 16:9, shrunk to the pane exactly
    ViewTransform t;
    const ViewRect fit = imageRect(pane, iw, ih, t);
    CHECK(fit.x == Approx(100.0f));
    CHECK(fit.w == Approx(800.0f));
    // A 4:3 image letterboxes.
    const ViewRect boxed = imageRect(pane, 1600.0f, 1200.0f, t);
    CHECK(boxed.h == Approx(450.0f));
    CHECK(boxed.w == Approx(600.0f));
    CHECK(boxed.x == Approx(200.0f));

    // Zoom in at a point: the image point under it does not move.
    const float px = 300.0f;
    const float py = 200.0f;
    const auto [u0, v0] = toImagePoint(imageRect(pane, iw, ih, t), px, py);
    t = zoomAt(t, pane, iw, ih, px, py, 4.0f);
    CHECK(t.zoom == Approx(4.0f));
    const auto [u1, v1] = toImagePoint(imageRect(pane, iw, ih, t), px, py);
    CHECK(u1 == Approx(u0).margin(1e-4));
    CHECK(v1 == Approx(v0).margin(1e-4));
    // The same transform over a second image of another size keeps the same normalised point under the pixel.
    const auto [u2, v2] = toImagePoint(imageRect(pane, 800.0f, 450.0f, t), px, py);
    CHECK(u2 == Approx(u1).margin(1e-4));
    CHECK(v2 == Approx(v1).margin(1e-4));

    // Zoom is bounded, and out to 1 recentres.
    CHECK(zoomAt(t, pane, iw, ih, px, py, 1000.0f).zoom == Approx(kMaxZoom));
    const ViewTransform out = zoomAt(t, pane, iw, ih, px, py, 0.0001f);
    CHECK(out.zoom == Approx(1.0f));
    CHECK(out.cx == Approx(0.5f));

    // Pan: dragging right moves the image right (the centre point moves left), and never past the image.
    const ViewTransform moved = panBy(t, pane, iw, ih, 50.0f, 0.0f);
    CHECK(moved.cx < t.cx);
    const ViewTransform far = panBy(t, pane, iw, ih, 1.0e6f, -1.0e6f);
    CHECK(far.cx == Approx(0.0f));
    CHECK(far.cy == Approx(1.0f));
    CHECK(panBy(ViewTransform{}, pane, iw, ih, 30.0f, 30.0f) == ViewTransform{}); // fitted: nothing to pan
}

TEST_CASE("The notes' coordinates survive every zoom, and 1:1 shows source pixels", "[ui][create][viewer][zoom]") {
    const ViewRect pane{0.0f, 0.0f, 640.0f, 360.0f};
    ViewTransform t = zoomAt({}, pane, 320.0f, 180.0f, 400.0f, 100.0f, 3.0f);
    const ViewRect image = imageRect(pane, 320.0f, 180.0f, t);
    const auto [sx, sy] = fromImagePoint(image, 0.25f, 0.5f);
    const auto [u, v] = toImagePoint(image, sx, sy);
    CHECK(u == Approx(0.25f));
    CHECK(v == Approx(0.5f));
    const auto [cu, cv] = toImagePoint(image, -1.0e6f, 1.0e6f); // off the image clamps to its edge
    CHECK(cu == 0.0f);
    CHECK(cv == 1.0f);
    // A 1920-wide source in a 640-wide pane: 1:1 is 3x, and 1.5x where a point is two screen pixels.
    const ViewTransform one = oneToOne(pane, 1920.0f, 1080.0f, 1920.0f);
    CHECK(one.zoom == Approx(3.0f));
    CHECK(imageRect(pane, 1920.0f, 1080.0f, one).w == Approx(1920.0f));
    CHECK(oneToOne(pane, 1920.0f, 1080.0f, 1920.0f, 2.0f).zoom == Approx(1.5f));
    // A small picture is shown at its own size; 1:1 on a 2x screen is half of that, and the wheel goes on from there.
    CHECK(imageRect(pane, 160.0f, 90.0f, {}).w == Approx(160.0f));
    const ViewTransform half = oneToOne(pane, 160.0f, 90.0f, 160.0f, 2.0f);
    CHECK(half.zoom == Approx(0.5f));
    CHECK(imageRect(pane, 160.0f, 90.0f, half).w == Approx(80.0f));
    CHECK(zoomAt(half, pane, 160.0f, 90.0f, 320.0f, 180.0f, 1.2f).zoom == Approx(0.6f));
    CHECK(zoomAt(half, pane, 160.0f, 90.0f, 320.0f, 180.0f, 0.5f).zoom == Approx(0.5f));
}

TEST_CASE("Compared results of one shape are laid out at the larger one's size", "[ui][create][viewer][fit]") {
    const PictureSize small{160.0f, 90.0f};
    const PictureSize large{1920.0f, 1080.0f};
    CHECK(layoutSize(small, {}) == small);
    CHECK(layoutSize(small, large) == large);
    CHECK(layoutSize(large, small) == large);
    CHECK(layoutSize({854.0f, 480.0f}, large) == large); // rounded sizes are one shape
    CHECK(layoutSize(small, {90.0f, 160.0f}) == small);  // another shape: its own
    CHECK(layoutSize({}, large) == kUnknownPicture);
}

TEST_CASE("Reopening: results from the journal's reviews and output.list are all present, #1 reads older version",
          "[ui][create][viewer][reopen]") {
    // What the first session wrote, read back by a new one.
    std::string text;
    const auto line = [&](const json& j) { text += j.dump() + "\n"; };
    for (int n = 1; n <= 2; ++n) {
        app::JournalIteration it;
        it.id = "s-1/task-" + std::to_string(n);
        it.n = n;
        it.at = n == 1 ? "2026-12-06T10:00:00Z" : "2026-12-06T10:10:00Z";
        line(app::iterationRecord(it));
        app::JournalOutcome o;
        o.iteration = it.id;
        o.state = "completed";
        o.changedTargets = {"scene/glow"};
        o.at = n == 1 ? "2026-12-06T10:01:00Z" : "2026-12-06T10:11:00Z";
        line(app::outcomeRecord(o));
        app::JournalReview r;
        r.iteration = it.id;
        for (const char* m : {"chorus", "outro"}) {
            const std::string job = std::string("u/job-") + std::to_string(n) + m;
            r.jobs.push_back({m, std::string(m) == "chorus" ? 60.0 : 90.0, job, "renders/review/x.png", ""});
        }
        r.at = o.at;
        line(app::reviewRecord(r));
    }
    const app::JournalState journal = app::foldJournal(text);
    ReviewPlanner planner;
    planner.load(journal.reviewSet, journal.reviews);
    IterationLog log;
    log.reset(journal, "s-9"); // a new run

    json outs = json::array();
    for (int n = 2; n >= 1; --n) { // #2 is current (the project was saved after it)
        for (const char* m : {"outro", "chorus"}) {
            const std::string job = std::string("u/job-") + std::to_string(n) + m;
            outs.push_back(output(job, n == 1 ? "2026-12-06T10:03:00Z" : "2026-12-06T10:13:00Z", "/p/" + job + ".png",
                                  n == 2));
        }
    }
    const auto groups = groupResults(parseOutputs(json{{"outputs", outs}}), iterationWindows(log),
                                     ResultFilter::Everything, {}, planner.attachments());
    REQUIRE(groups.size() == 2);
    CHECK(groups[0].title == "Iteration 2");
    CHECK(groups[1].title == "Iteration 1");
    CHECK(groups[0].cards.size() == 2);
    CHECK(groups[1].cards.size() == 2);
    for (const ResultCard& c : groups[1].cards) {
        CHECK(cardNote(c) == "older version");
    }
    for (const ResultCard& c : groups[0].cards) {
        CHECK(cardNote(c).empty());
    }
    ViewerState state;
    reconcile(state, groups);
    CHECK(state.a == "u/job-2chorus");
    CHECK(state.b == "u/job-1chorus");
    CHECK(cardLabel(*findCard(groups, state.b)) == "#1 chorus");
}

TEST_CASE("Space on the viewer: a tap is a tap, a press while held is a mark", "[result-viewer]") {
    SECTION("press and release with nothing between is a tap, on the release frame") {
        SpaceGesture g;
        CHECK_FALSE(spaceStep(g, true, true, false));
        CHECK(spaceHeld(g));
        CHECK_FALSE(spaceStep(g, true, true, false));
        CHECK(spaceStep(g, false, true, false));
        CHECK_FALSE(spaceHeld(g));
        CHECK_FALSE(spaceStep(g, false, true, false)); // and only once
    }
    SECTION("a left press while held is a mark: no tap on release") {
        SpaceGesture g;
        CHECK_FALSE(spaceStep(g, true, true, false));
        CHECK_FALSE(spaceStep(g, true, true, true));
        CHECK_FALSE(spaceStep(g, true, true, true));
        CHECK_FALSE(spaceStep(g, false, true, false));
        CHECK_FALSE(spaceStep(g, false, true, false));
        // the next tap is a tap again
        CHECK_FALSE(spaceStep(g, true, true, false));
        CHECK(spaceStep(g, false, true, false));
    }
    SECTION("a left press that ended before Space came down is not a mark") {
        SpaceGesture g;
        CHECK_FALSE(spaceStep(g, false, true, true));
        CHECK_FALSE(spaceStep(g, true, true, false));
        CHECK(spaceStep(g, false, true, false));
    }
    SECTION("leaving the viewer or typing drops the gesture without a tap") {
        SpaceGesture g;
        CHECK_FALSE(spaceStep(g, true, true, false));
        CHECK_FALSE(spaceStep(g, true, false, false));
        CHECK_FALSE(spaceHeld(g));
        CHECK_FALSE(spaceStep(g, false, true, false));
    }
    SECTION("Space never held: nothing") {
        SpaceGesture g;
        CHECK_FALSE(spaceStep(g, false, true, false));
        CHECK_FALSE(spaceHeld(g));
    }
}

TEST_CASE("While the person is at work nothing shown changes, and following resumes with the next result",
          "[ui][create][viewer]") {
    World w;
    const auto older = w.groups();
    ViewerState state;
    reconcile(state, older);
    REQUIRE(state.a == "b3");
    const auto arrive = [&w](int iteration, const std::string& job, const std::string& at) {
        w.log = iterations(iteration);
        json outs = json::array({output(job, at, "/p/" + job + ".png", true)});
        for (const auto& c : w.cards) {
            outs.push_back(output(c.job, c.at, c.image, c.current));
        }
        w.cards = parseOutputs(json{{"outputs", outs}});
        w.attached[job] = {"s-1/task-" + std::to_string(iteration), "chorus", 60.0};
        return w.groups();
    };
    auto groups = arrive(3, "c3", "2026-12-06T10:22:00Z");
    reconcile(state, groups, true);
    CHECK(state.a == "b3");
    CHECK(state.b == "a3");
    reconcile(state, groups); // done: not at that moment
    reconcile(state, groups);
    CHECK(state.a == "b3");
    groups = arrive(3, "c4", "2026-12-06T10:23:00Z"); // the next one
    reconcile(state, groups);
    CHECK(state.a != "b3");
    CHECK_FALSE(state.behind);

    // A pick made meanwhile is a pick: the result passed over does not come for it.
    groups = arrive(4, "d3", "2026-12-06T10:32:00Z");
    reconcile(state, groups, true);
    pickA(state, "b4");
    groups = arrive(4, "d4", "2026-12-06T10:33:00Z");
    reconcile(state, groups);
    CHECK(state.a == "b4");
}

TEST_CASE("No result changes the viewer's mode", "[ui][create][viewer][mode]") {
    World w;
    const auto groups = w.groups();
    auto early = w.cards; // iteration 2 before iteration 1's renders have finished
    std::erase_if(early, [](const ResultCard& c) { return c.job == "a3" || c.job == "a4"; });
    const auto half = groupResults(early, iterationWindows(w.log), ResultFilter::Everything, {}, w.attached);

    for (const ViewMode mode : {ViewMode::Single, ViewMode::Wipe, ViewMode::SideBySide, ViewMode::Flip}) {
        INFO("the person's mode: " << modeName(mode));
        ViewerState state;
        CHECK(state.mode == ViewMode::Single);
        setMode(state, mode);
        reconcile(state, half); // a new iteration
        CHECK(state.mode == mode);
        CHECK(effectiveMode(state) == ViewMode::Single); // nothing to compare against yet
        CHECK_FALSE(personComparing(state));
        reconcile(state, groups); // the late counterpart
        CHECK(state.b == "a3");
        CHECK(state.mode == mode);
        CHECK(effectiveMode(state) == mode);
        CHECK_FALSE(personComparing(state)); // liking a mode is not a comparison set up: new results still come
        showMoment(state, groups, "outro");
        CHECK(state.a == "b4");
        CHECK(state.mode == mode);
        CHECK(modeFromName(modeName(mode)) == mode);
    }
    // A comparison the person set up is still one, in every comparing mode.
    ViewerState state;
    reconcile(state, groups);
    setMode(state, ViewMode::SideBySide);
    pickB(state, "a4");
    CHECK(personComparing(state));
    CHECK(state.mode == ViewMode::SideBySide);
    ViewerState wiped;
    reconcile(wiped, groups);
    setMode(wiped, ViewMode::Wipe);
    wiped.wipe = 0.3f;
    CHECK(personComparing(wiped));
    ViewerState flipped;
    reconcile(flipped, groups);
    setMode(flipped, ViewMode::Flip);
    toggleFlip(flipped);
    CHECK(personComparing(flipped));
}
