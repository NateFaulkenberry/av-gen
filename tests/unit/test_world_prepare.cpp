// ADR-3452: when the window prepares a world it has not drawn yet, and when the viewport waits for it.

#include "app/world_prepare.hpp"

#include <catch2/catch_test_macros.hpp>

using avgen::app::kWorldPrepareAhead;
using avgen::app::kWorldPrepareWaiting;
using avgen::app::planWorldPrepare;
using avgen::app::WorldPrepareFacts;

namespace {

WorldPrepareFacts fresh() { // a project just opened
    WorldPrepareFacts f;
    f.prepared = false;
    return f;
}

} // namespace

TEST_CASE("A world nothing shows is prepared ahead, in small slices, when the frame is free", "[ui][adr3452]") {
    const auto plan = planWorldPrepare(fresh());
    CHECK(plan.prepare);
    CHECK(plan.budget == kWorldPrepareAhead);
    CHECK_FALSE(plan.holdWorld);
    WorldPrepareFacts f = fresh();
    f.input = true; // typing, clicking, scrolling
    CHECK_FALSE(planWorldPrepare(f).prepare);
    f = fresh();
    f.working = true; // a render job or an agent's task
    CHECK_FALSE(planWorldPrepare(f).prepare);
}

TEST_CASE("A viewport over an unprepared world waits for it with the interface live", "[ui][adr3452]") {
    WorldPrepareFacts f = fresh();
    f.watched = true;
    f.returning = true;
    auto plan = planWorldPrepare(f);
    CHECK(plan.prepare);
    CHECK(plan.holdWorld);
    CHECK(plan.budget == kWorldPrepareWaiting);
    f.working = true; // it is what the person is looking at: it goes on
    CHECK(planWorldPrepare(f).prepare);
    f.input = true; // in smaller pieces while they use the interface
    plan = planWorldPrepare(f);
    CHECK(plan.prepare);
    CHECK(plan.budget == avgen::app::kWorldPrepareWaitingInput);
}

TEST_CASE("Nothing is held or prepared for a show, a render, a capture, an edit on screen or a ready world",
          "[ui][adr3452]") {
    const auto untouched = [](WorldPrepareFacts f) {
        const auto plan = planWorldPrepare(f);
        return !plan.prepare && !plan.holdWorld;
    };
    WorldPrepareFacts f = fresh();
    f.watched = true;
    f.live = true;
    CHECK(untouched(f));
    f = fresh();
    f.suspended = true;
    CHECK(untouched(f));
    f = fresh();
    f.capture = true;
    CHECK(untouched(f));
    f = fresh();
    f.watched = true;
    f.drawn = true; // a texture added while the person looks
    CHECK(untouched(f));
    f.prepared = true;
    f.drawn = false;
    CHECK(untouched(f));
}
