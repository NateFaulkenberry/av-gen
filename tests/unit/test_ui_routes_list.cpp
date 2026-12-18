// The Routes list's four behaviours (ADR-2980): a path filter, a twin, a two-click remove, and one history entry per
// edit. The logic is ImGui-free (ui/routes_list_logic.hpp); the Studio E2E cases drive the real widgets.

#include "app/engine.hpp"
#include "ui/edit_history.hpp"
#include "ui/routes_list_logic.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen;
using namespace avgen::ui;

namespace {
params::ModRoute route(const std::string& source, const std::string& target, float amount = 1.0f) {
    params::ModRoute r;
    r.source = source;
    r.target = target;
    r.amount = amount;
    return r;
}
} // namespace

TEST_CASE("Routes list: the path filter keeps the routes aimed at one path", "[ui][routes]") {
    const std::vector<params::ModRoute> routes = {route("audio.bass", "fx/bloom/intensity"), route("audio.mid", "fog/density"),
                                                  route("audio.kick", "fx/bloom/intensity")};
    CHECK(routesForPath(routes, "fx/bloom/intensity") == std::vector<std::size_t>{0, 2});
    CHECK(routesForPath(routes, "fog/density") == std::vector<std::size_t>{1});
    CHECK(routesForPath(routes, "fog").empty()); // exact, not a prefix
    CHECK(routesForPath(routes, "").size() == 3); // no filter: every route
    CHECK(routesFilterTitle("fog/density") == "Routes for fog/density");
    CHECK(routesFilterTitle("").empty());
    CHECK(routesCountText(1, 1) == "1 of 1 route");
    CHECK(routesCountText(2, 40) == "2 of 40 routes");
}

TEST_CASE("Routes list: a twin is the same route, made by the person", "[ui][routes]") {
    params::ModRoute r = route("audio.bass", "fog/density", 0.4f);
    r.chain.attackMs = 33.0f;
    r.enabled = false;
    r.fromGraph = true;
    r.fromMacro = true;
    r.planItem = "plan/item";
    r.lastOutput = 0.7f;
    r.ownerEntity = 3;
    const params::ModRoute twin = twinOf(r);
    CHECK(twin.source == r.source);
    CHECK(twin.target == r.target);
    CHECK(twin.amount == 0.4f);
    CHECK(twin.chain.attackMs == 33.0f);
    CHECK_FALSE(twin.enabled);
    CHECK_FALSE(twin.fromGraph);
    CHECK_FALSE(twin.fromMacro);
    CHECK(twin.planItem.empty());
    CHECK(twin.ownerEntity == params::ModRoute::kNoOwner);
    CHECK(twin.targetParam == nullptr);
    CHECK(twin.lastOutput == 0.0f);
    CHECK(routeTitle(twin) == "audio.bass -> fog/density");
}

TEST_CASE("Routes list: remove takes two clicks, and the first one lapses", "[ui][routes]") {
    TwoClickRemove remove;
    CHECK_FALSE(remove.click(2, 77, 10.0)); // arms
    CHECK(remove.armedFor(2, 77));
    CHECK(remove.click(2, 77, 10.5)); // confirms
    CHECK_FALSE(remove.armed());

    CHECK_FALSE(remove.click(2, 77, 20.0));
    remove.pointerLeft(); // the pointer left the button
    CHECK_FALSE(remove.armed());
    CHECK_FALSE(remove.click(2, 77, 20.2)); // so the next click arms again

    remove.tick(20.2 + TwoClickRemove::kLifeSeconds - 0.1);
    CHECK(remove.armed());
    remove.tick(20.2 + TwoClickRemove::kLifeSeconds + 0.1); // a few seconds later
    CHECK_FALSE(remove.armed());

    // Armed on one route, a click on another only arms that one; and a route that changed under it is not the same one.
    CHECK_FALSE(remove.click(1, 5, 30.0));
    CHECK_FALSE(remove.click(2, 9, 30.1));
    CHECK(remove.armedFor(2, 9));
    CHECK_FALSE(remove.armedFor(2, 8));
    CHECK_FALSE(remove.click(2, 8, 30.2)); // a different content at that index: arms, never removes
}

TEST_CASE("Routes list: one drag is one history entry", "[ui][routes]") {
    std::vector<params::ModRoute> routes = {route("a", "x", 1.0f), route("b", "y", 1.0f)};
    RouteEditRecorder rec;
    // Press on the amount slider: the press frame is the "before".
    rec.begin(routes, true, true);
    routes[1].amount = 1.2f;
    CHECK_FALSE(rec.end(routes, true).has_value());
    for (const float v : {1.5f, 1.8f, 2.0f}) { // the drag
        rec.begin(routes, false, true);
        routes[1].amount = v;
        CHECK_FALSE(rec.end(routes, true).has_value());
    }
    rec.begin(routes, false, false); // released
    const auto edit = rec.end(routes, false);
    REQUIRE(edit.has_value());
    CHECK(edit->label == "Edit route b -> y");
    CHECK(edit->before[1].amount == 1.0f); // what an undo puts back: the value before the drag began
    CHECK(edit->after[1].amount == 2.0f);
    CHECK_FALSE(rec.watching());
    // Nothing changed since: no second entry.
    rec.begin(routes, false, false);
    CHECK_FALSE(rec.end(routes, false).has_value());
}

TEST_CASE("Routes list: a click that changes a route lands on release; one that changes nothing records nothing",
          "[ui][routes]") {
    std::vector<params::ModRoute> routes = {route("a", "x")};
    RouteEditRecorder rec;
    rec.begin(routes, true, true); // button down on a checkbox
    CHECK_FALSE(rec.end(routes, true).has_value());
    rec.begin(routes, false, false); // up: the checkbox flips
    routes[0].enabled = false;
    const auto edit = rec.end(routes, false);
    REQUIRE(edit.has_value());
    CHECK(edit->before[0].enabled);
    CHECK_FALSE(edit->after[0].enabled);

    rec.begin(routes, true, true); // a click on empty space
    CHECK_FALSE(rec.end(routes, true).has_value());
    rec.begin(routes, false, false);
    CHECK_FALSE(rec.end(routes, false).has_value());
}

TEST_CASE("Routes list: the entry undoes and redoes the route list", "[ui][routes][undo]") {
    app::Engine engine(app::EngineMode::Offline);
    engine.newComposition();
    engine.modulator().clearRoutes(); // a new composition brings its default routes; this case wants only its own
    engine.modulator().addRoute(route("audio.bass", "test/a", 0.5f));
    const std::vector<params::ModRoute> before = engine.modulator().routes();
    engine.modulator().routes()[0].amount = 2.0f;
    const std::vector<params::ModRoute> after = engine.modulator().routes();

    EditHistory history;
    history.push(routeEditCommand(routeEditLabel(before, after), before, after, engine.timeline()));
    REQUIRE(history.canUndo());
    CHECK(history.undoLabel() == "Edit route audio.bass -> test/a");

    CHECK(history.undo(engine).ok());
    REQUIRE(engine.modulator().routes().size() == 1);
    CHECK(engine.modulator().routes()[0].amount == 0.5f);
    CHECK(history.redo(engine).ok());
    CHECK(engine.modulator().routes()[0].amount == 2.0f);

    // A twin and a removal are entries of their own.
    const std::vector<params::ModRoute> one = engine.modulator().routes();
    engine.modulator().routes().insert(engine.modulator().routes().begin() + 1, twinOf(one[0]));
    history.push(routeEditCommand("Copy route " + routeTitle(one[0]), one, engine.modulator().routes(), engine.timeline()));
    CHECK(engine.modulator().routes().size() == 2);
    CHECK(history.undo(engine).ok());
    CHECK(engine.modulator().routes().size() == 1);
    CHECK(history.redo(engine).ok());
    CHECK(engine.modulator().routes().size() == 2);
}
