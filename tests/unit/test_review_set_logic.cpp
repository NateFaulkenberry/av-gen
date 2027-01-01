// C1 (ADR-2360, the result viewer): the review set and its auto-render, without the GPU. What is checked:
//   - the moments come from the project's markers (cues and sections, spread across the list), topped up with
//     fractions of the duration, and a piece with nothing gets fixed seconds; names are file-safe and unique;
//   - an iteration is rendered only when it ran this run, finished Done and changed something; once, and not while a
//     show runs, not when the switch is off, and not while a step is in flight;
//   - the first pass fetches the moments, writes the review set, and reuses it for the next iteration;
//   - the capture arguments (seek history, a path inside the project) and the journal records round-trip, so the
//     renders are attached to their iteration after a reopen;
//   - "Render now" renders an iteration the switch or a show skipped.

#include "ui/workspace/review_set_logic.hpp"

#include "ai/agent_task.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_results_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <set>

using namespace avgen;
using namespace avgen::ui::workspace;
using nlohmann::json;

namespace {

std::shared_ptr<ai::AgentTask> finishedTask(const char* prompt, std::vector<std::string> changed, json affected = {}) {
    auto t = std::make_shared<ai::AgentTask>(prompt);
    ai::TaskOutcome o;
    o.success = true;
    o.summary = "done";
    o.changedTargets = std::move(changed);
    o.affected = std::move(affected);
    t->finish(o);
    return t;
}

json sequenceState() {
    return json{{"durationSeconds", 120.0},
                {"sections", json::array({json{{"timeSeconds", 0.0}, {"name", "INTRO"}},
                                          json{{"timeSeconds", 30.0}, {"name", "VERSE"}},
                                          json{{"timeSeconds", 60.0}, {"name", "CHORUS"}},
                                          json{{"timeSeconds", 90.0}, {"name", "OUTRO"}}})},
                {"cues", json::array({json{{"timeSeconds", 45.0}, {"name", "Pre Chorus"}}})}};
}

ReviewFacts ready() {
    ReviewFacts f;
    f.projectOpen = true;
    f.writable = true;
    return f;
}

} // namespace

TEST_CASE("Moments are spread across the project's markers", "[ui][create][review]") {
    const auto moments = pickMoments(sequenceState());
    REQUIRE(moments.size() == 4);
    // Five markers, four moments: the first, the last and two between, in time order.
    CHECK(moments.front().name == "INTRO");
    CHECK(moments.back().name == "OUTRO");
    for (std::size_t i = 1; i < moments.size(); ++i) {
        CHECK(moments[i].time > moments[i - 1].time);
    }
    CHECK(pickMoments(sequenceState(), 2).size() == 2);
}

TEST_CASE("A short list of markers is topped up from the duration, and nothing at all gets fixed seconds",
          "[ui][create][review]") {
    const json one{{"durationSeconds", 40.0}, {"cues", json::array({json{{"timeSeconds", 10.0}, {"name", "Drop"}}})}};
    const auto m = pickMoments(one);
    REQUIRE(m.size() == 4);
    CHECK(std::any_of(m.begin(), m.end(), [](const app::JournalMoment& x) { return x.name == "Drop" && x.time == 10.0; }));
    for (std::size_t i = 1; i < m.size(); ++i) {
        CHECK(m[i].time > m[i - 1].time); // in time order, the fractions among the marker
    }
    for (const auto& x : m) {
        CHECK(x.time >= 0.0);
        CHECK(x.time < 40.0);
    }
    const auto bare = pickMoments(json::object());
    REQUIRE(bare.size() == 4);
    CHECK(bare[0].time == 1.0);
    CHECK(bare[3].time == 7.0);
    // The duration can sit under the audio.
    const json audioOnly{{"audio", json{{"durationSeconds", 20.0}}}};
    for (const auto& x : pickMoments(audioOnly)) {
        CHECK(x.time < 20.0);
    }
}

TEST_CASE("Moments have file-safe, unique names and a path inside the project", "[ui][create][review]") {
    CHECK(momentSlug("Pre Chorus") == "pre-chorus");
    CHECK(momentSlug("  ../Drop!! ") == "drop");
    CHECK(momentSlug("") == "moment");
    const json twins{{"cues", json::array({json{{"timeSeconds", 5.0}, {"name", "Hit"}},
                                           json{{"timeSeconds", 15.0}, {"name", "hit"}}})},
                     {"durationSeconds", 30.0}};
    const auto m = pickMoments(twins);
    std::set<std::string> slugs;
    for (const auto& x : m) {
        slugs.insert(momentSlug(x.name));
    }
    CHECK(slugs.size() == m.size()); // "Hit" and "hit" would have written one file
    const app::JournalMoment chorus{"CHORUS", 60.0};
    CHECK(reviewPath(2, chorus) == "renders/review/it2-chorus.png");
    const json args = reviewCaptureArgs(2, chorus);
    CHECK(args["history"] == "seek");
    CHECK(args["time"] == 60.0);
    CHECK(args["width"] == 1280); // medium: the height follows the project's aspect
    CHECK(reviewCaptureArgs(2, chorus, 1920)["width"] == 1280);
    CHECK(reviewCaptureArgs(2, chorus, 3840)["width"] == 1920); // half the project's, so it is a Final (ADR-3448)
    CHECK(reviewCaptureArgs(2, chorus, 1080)["width"] == 1080); // never more than the project's
    CHECK_FALSE(args.contains("height"));
    CHECK(args["path"] == "renders/review/it2-chorus.png");
    CHECK(momentTimeText(12.5) == "12.5 s");
    CHECK(momentTimeText(62.5) == "1:02.5");
}

TEST_CASE("An outcome is worth reviewing when it changed something other than renders", "[ui][create][review]") {
    app::JournalOutcome o;
    CHECK_FALSE(changedSomething(o));
    o.changedTargets = {"scene/volumeDensity"};
    CHECK(changedSomething(o));
    app::JournalOutcome whole;
    whole.affected = json{{"parameters", json{{"changed", json::array({"scene/fog"})}}}};
    CHECK(changedSomething(whole));
    app::JournalOutcome onlyJobs;
    onlyJobs.affected = json{{"jobs", json::array({"s/job-1"})}};
    // The agent's own render is not a change to review.
    CHECK_FALSE(changedSomething(onlyJobs));
}

TEST_CASE("The first iteration fetches the moments, then renders; the second reuses them", "[ui][create][review]") {
    IterationLog log;
    log.reset({}, "s-1");
    auto t1 = finishedTask("make it glow", {"scene/glow"});
    (void)log.sync({t1}, "2026-12-06T10:00:00Z");
    ReviewPlanner planner;

    ReviewStep s = planner.next(ready(), log);
    REQUIRE(s.kind == ReviewStep::Kind::FetchMoments);
    CHECK(planner.busy());
    CHECK(planner.next(ready(), log).kind == ReviewStep::Kind::None); // one step in flight at a time
    const json setRecord = planner.momentsFound(sequenceState(), "2026-12-06T10:00:01Z");
    CHECK(setRecord["type"] == "reviewset");
    CHECK(setRecord["moments"].size() == 4);

    s = planner.next(ready(), log);
    REQUIRE(s.kind == ReviewStep::Kind::Render);
    CHECK(s.n == 1);
    CHECK(s.iteration == log.iterations()[0].id);
    REQUIRE(s.moments.size() == 4);
    std::vector<app::JournalReviewJob> jobs;
    for (const auto& m : s.moments) {
        jobs.push_back({m.name, m.time, "u/job-" + std::to_string(jobs.size() + 1), reviewPath(s.n, m), ""});
    }
    const json review = planner.submitted(s.iteration, jobs, "2026-12-06T10:00:02Z");
    CHECK(review["type"] == "review");
    CHECK(planner.next(ready(), log).kind == ReviewStep::Kind::None); // once

    // The next iteration renders the same moments, no new fetch.
    auto t2 = finishedTask("more glow", {"scene/glow"});
    (void)log.sync({t1, t2}, "2026-12-06T10:05:00Z");
    s = planner.next(ready(), log);
    REQUIRE(s.kind == ReviewStep::Kind::Render);
    CHECK(s.n == 2);
    CHECK(s.moments.size() == 4);
    CHECK(s.moments[0].name == planner.moments()[0].name);
}

TEST_CASE("Nothing renders for an iteration that changed nothing, failed, was read from the journal, or while a show "
          "runs",
          "[ui][create][review]") {
    ReviewPlanner planner;
    (void)planner.momentsFound(sequenceState(), "t");
    IterationLog log;
    log.reset({}, "s-1");
    auto none = finishedTask("what is a LUT", {}); // answered, changed nothing
    auto failed = std::make_shared<ai::AgentTask>("break it");
    ai::TaskOutcome bad;
    bad.success = false;
    bad.error = "no";
    bad.changedTargets = {"scene/x"};
    failed->finish(bad);
    (void)log.sync({none, failed}, "2026-12-06T10:00:00Z");
    CHECK(planner.next(ready(), log).kind == ReviewStep::Kind::None);

    // An iteration read from the journal (no task) is never rendered on open.
    app::JournalState j;
    app::JournalIteration old;
    old.id = "s-0/task-1";
    old.n = 1;
    old.at = "2026-12-05T10:00:00Z";
    app::JournalOutcome oc;
    oc.iteration = old.id;
    oc.state = "completed";
    oc.changedTargets = {"scene/glow"};
    old.outcome = oc;
    j.iterations.push_back(old);
    IterationLog reopened;
    reopened.reset(j, "s-1");
    CHECK(planner.next(ready(), reopened).kind == ReviewStep::Kind::None);

    // A show: nothing on its own, and the viewer says why; "Render now" is the person's.
    IterationLog live;
    live.reset({}, "s-2");
    auto changed = finishedTask("glow", {"scene/glow"});
    (void)live.sync({changed}, "2026-12-06T11:00:00Z");
    ReviewFacts show = ready();
    show.showActive = true;
    CHECK(planner.next(show, live).kind == ReviewStep::Kind::None);
    CHECK(planner.whyNoReview(live.iterations()[0].id, show, live) == "Review frames not rendered: a show is running.");
    ReviewFacts noRender = ready();
    noRender.renderAvailable = false;
    CHECK(planner.next(noRender, live).kind == ReviewStep::Kind::None);
    CHECK(planner.next(ready(), live).kind == ReviewStep::Kind::Render); // the show ended
}

TEST_CASE("The switch turns the auto-render off, and Render now overrides it", "[ui][create][review]") {
    ReviewPlanner planner;
    (void)planner.momentsFound(sequenceState(), "t");
    const json off = planner.setEnabled(false, "t2");
    CHECK(off["enabled"] == false);
    CHECK(off["moments"].size() == 4); // the moments are kept
    IterationLog log;
    log.reset({}, "s-1");
    auto t = finishedTask("glow", {"scene/glow"});
    (void)log.sync({t}, "2026-12-06T10:00:00Z");
    const std::string id = log.iterations()[0].id;
    CHECK(planner.next(ready(), log).kind == ReviewStep::Kind::None);
    CHECK(planner.whyNoReview(id, ready(), log) == "Review frames are turned off for this project.");
    planner.requestRender(id);
    const ReviewStep s = planner.next(ready(), log);
    CHECK(s.kind == ReviewStep::Kind::Render);
    CHECK(s.iteration == id);
}

TEST_CASE("A reopened project's reviews attach their renders to the iteration that asked for them",
          "[ui][create][review][reopen]") {
    // The journal as a first run wrote it.
    std::string text;
    const auto line = [&](const json& j) { text += j.dump() + "\n"; };
    app::JournalIteration it;
    it.id = "s-1/task-1";
    it.n = 1;
    it.request = "make it glow";
    it.at = "2026-12-06T10:00:00Z";
    line(app::iterationRecord(it));
    app::JournalOutcome oc;
    oc.iteration = it.id;
    oc.state = "completed";
    oc.changedTargets = {"scene/glow"};
    oc.at = "2026-12-06T10:00:30Z";
    line(app::outcomeRecord(oc));
    line(app::reviewSetRecord({true, {{"Chorus", 60.0}, {"Outro", 90.0}}, "2026-12-06T10:00:31Z"}));
    line(app::reviewRecord({it.id,
                            {{"Chorus", 60.0, "u/job-1", "renders/review/it1-chorus.png", ""},
                             {"Outro", 90.0, "", "renders/review/it1-outro.png", "BUSY: a show is running"}},
                            "2026-12-06T10:00:32Z"}));
    const app::JournalState j = app::foldJournal(text);
    CHECK(j.report.unknownType == 0);
    REQUIRE(j.reviewSet);
    CHECK(j.reviewSet->moments.size() == 2);
    REQUIRE(j.reviews.size() == 1);

    ReviewPlanner planner;
    planner.load(j.reviewSet, j.reviews);
    CHECK(planner.moments().size() == 2);
    REQUIRE(planner.reviewOf(it.id) != nullptr);
    const auto attached = planner.attachments();
    REQUIRE(attached.size() == 1); // the refused one has no job
    CHECK(attached.at("u/job-1").iteration == it.id);
    CHECK(attached.at("u/job-1").moment == "Chorus");

    // A pass for an iteration that already has its review is never started again.
    IterationLog log;
    log.reset(j, "s-2");
    CHECK(planner.next(ready(), log).kind == ReviewStep::Kind::None);
}
