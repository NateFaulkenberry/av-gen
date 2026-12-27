// Parameter animation tracks and modulation routes as timeline rows (ADR-3050) and how the organising pass places them
// (ADR-3051): their keys, the fixed sections, grouping, the filter, the overview lanes, and the default rules.

#include "seq/timeline_activity.hpp"
#include "seq/timeline_filter.hpp"
#include "seq/timeline_groups.hpp"
#include "seq/timeline_items.hpp"
#include "seq/timeline_organise.hpp"
#include "ui/timeline_layout.hpp"
#include "ui/timeline_rows.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::seq;

namespace {

params::Track track(std::string target, int component, std::vector<std::pair<double, float>> keys) {
    params::Track t;
    t.target = std::move(target);
    t.component = component;
    for (auto [time, v] : keys) {
        params::Key k;
        k.time = time;
        k.value = {v, v, v, v};
        t.keys.push_back(k);
    }
    return t;
}

RouteInfo route(std::string source, std::string target, int component = -1, bool enabled = true) {
    return RouteInfo{std::move(source), std::move(target), component, 1.0f, enabled};
}

TimelineGroups must(Result<TimelineGroups> r) {
    INFO((r ? std::string() : r.error().message));
    REQUIRE(r.has_value());
    REQUIRE(r->validate().has_value());
    return std::move(*r);
}

std::vector<std::string> rowIds(const std::vector<GroupRow>& rows) {
    std::vector<std::string> out;
    for (const GroupRow& r : rows) {
        const char* kind = r.kind == GroupRow::Kind::Group     ? "g:"
                           : r.kind == GroupRow::Kind::Param   ? "p:"
                           : r.kind == GroupRow::Kind::Route   ? "r:"
                           : r.kind == GroupRow::Kind::Section ? "s:"
                                                               : "";
        out.push_back(kind + r.id + "@" + std::to_string(r.depth) + (r.collapsed ? "+" : ""));
    }
    return out;
}

const std::vector<std::string> kActors{"a0", "a1"};
const std::vector<std::string> kParams{"camera/fov", "clouds/glow/3/intensity#0", "nodes/walk_0/position"};
const std::vector<std::string> kRoutes{"stem.kick.onset>clouds/swell", "stem.bass.level>camera/fov"};
const std::vector<std::string> kBothOpen{std::string(kSectionParams), std::string(kSectionRoutes)};

TrackIds all() { return TrackIds{kActors, kParams, kRoutes}; }

// Every track a row, as `app::TimelineItems` would make them for a project with no baked sequence.
struct Items {
    std::vector<std::size_t> at;
    std::vector<std::string> paramKeys;
    std::vector<RouteInfo> routes;
    std::vector<std::string> routeKeys;
    Items(const std::vector<params::Track>& tracks, std::vector<RouteInfo> r) : routes(std::move(r)) {
        for (std::size_t i = 0; i < tracks.size(); ++i) {
            at.push_back(i);
        }
        paramKeys = parameterKeys(tracks, at);
        routeKeys = seq::routeKeys(routes);
    }
    [[nodiscard]] TimelineItemsView view() const { return {at, paramKeys, routes, routeKeys}; }
};

} // namespace

TEST_CASE("Parameter tracks and routes are keyed by target and source, a repeat numbered", "[timeline-items]") {
    const std::vector<params::Track> tracks{track("camera/fov", -1, {}), track("clouds/glow/3/intensity", 0, {}),
                                            track("camera/fov", -1, {}), track("camera/fov", -1, {})};
    CHECK(parameterKeys(tracks) ==
          std::vector<std::string>{"camera/fov", "clouds/glow/3/intensity#0", "camera/fov~2", "camera/fov~3"});
    // Only the tracks that are rows are keyed (a sequence's baked tracks are not), numbered among themselves.
    CHECK(parameterKeys(tracks, std::vector<std::size_t>{1, 3}) ==
          std::vector<std::string>{"clouds/glow/3/intensity#0", "camera/fov"});
    const std::vector<RouteInfo> routes{route("stem.kick.onset", "clouds/swell"), route("audio.bass", "orb/scale", 1),
                                        route("stem.kick.onset", "clouds/swell")};
    CHECK(routeKeys(routes) == std::vector<std::string>{"stem.kick.onset>clouds/swell", "audio.bass>orb/scale#1",
                                                        "stem.kick.onset>clouds/swell~2"});
    CHECK(parameterLabel(track("nodes/walker_3/position", -1, {})) == "walker_3/position");
    CHECK(parameterLabel(track("clouds/glow/29/intensity", 0, {})) == "clouds/glow/29/intensity.x");
    CHECK(routeLabel(route("stem.kick.onset", "nodes/bell/position", 1)) == "stem.kick.onset -> bell/position.y");
}

TEST_CASE("Ungrouped parameter tracks and routes sit under their sections after the actors, folded until opened",
          "[timeline-items]") {
    const TimelineGroups none;
    CHECK(rowIds(groupRows(none, all(), {})) ==
          std::vector<std::string>{"a0@0", "a1@0", "s:@params@0+", "s:@routes@0+"});
    const auto open = groupRows(none, all(), {}, kBothOpen);
    CHECK(rowIds(open) == std::vector<std::string>{"a0@0", "a1@0", "s:@params@0", "p:camera/fov@1",
                                                   "p:clouds/glow/3/intensity#0@1", "p:nodes/walk_0/position@1",
                                                   "s:@routes@0", "r:stem.kick.onset>clouds/swell@1",
                                                   "r:stem.bass.level>camera/fov@1"});
    CHECK(open[2].trackCount == 3);
    CHECK(open[3].parent == kSectionParams);
    // Each row's place in one list of every track: actors, then parameter tracks, then routes.
    CHECK(open[4].trackSlot(all()) == 3);
    CHECK(open[8].trackSlot(all()) == 6);
    CHECK(open[2].trackSlot(all()) == -1);
    // A project with none has no sections; one with only actors draws exactly what it drew before.
    CHECK(rowIds(groupRows(none, kActors, {})) == std::vector<std::string>{"a0@0", "a1@0"});
}

TEST_CASE("A parameter track or route joins a group like an actor, and leaves its section", "[timeline-items]") {
    TimelineGroups g;
    g = must(createGroup(g, all(), "00000001", "Sky", {"", 0},
                         std::vector{GroupMember::param("clouds/glow/3/intensity#0"),
                                     GroupMember::route("stem.kick.onset>clouds/swell")}));
    CHECK(rowIds(groupRows(g, all(), {}, kBothOpen)) ==
          std::vector<std::string>{"g:00000001@0", "p:clouds/glow/3/intensity#0@1", "r:stem.kick.onset>clouds/swell@1",
                                   "a0@0", "a1@0", "s:@params@0", "p:camera/fov@1", "p:nodes/walk_0/position@1",
                                   "s:@routes@0", "r:stem.bass.level>camera/fov@1"});
    // The saved block names them by kind.
    const auto j = g.toJson();
    CHECK(j["groups"]["00000001"]["children"][0] == nlohmann::json{{"param", "clouds/glow/3/intensity#0"}});
    CHECK(j["groups"]["00000001"]["children"][1] == nlohmann::json{{"route", "stem.kick.onset>clouds/swell"}});
    CHECK(TimelineGroups::fromJson(j).value() == g);
    // Moved out to the top level, it is listed there.
    g = must(moveMembers(g, all(), std::vector{GroupMember::param("clouds/glow/3/intensity#0")}, {"", 0}));
    CHECK(rowIds(groupRows(g, all(), {}))[0] == "p:clouds/glow/3/intensity#0@0");
    // A track that does not exist is refused; one that is listed but has gone is kept and not drawn.
    CHECK_FALSE(moveMembers(g, all(), std::vector{GroupMember::param("nope/x")}, {"00000001", 0}).has_value());
    CHECK_FALSE(moveMembers(g, all(), std::vector{GroupMember::route("a>b")}, {"00000001", 0}).has_value());
    const std::vector<std::string> fewer{"camera/fov"};
    const auto rows = groupRows(g, TrackIds{kActors, fewer, kRoutes}, {});
    CHECK(rowIds(rows)[0] == "g:00000001@0");
    CHECK(rows[0].trackCount == 1); // the route is still there
    CHECK(seq::moveMembers(g, TrackIds{kActors, fewer, kRoutes},
                           std::vector{GroupMember::param("clouds/glow/3/intensity#0")}, {"00000001", 0})
              .has_value());
}

TEST_CASE("A locked group locks its parameter tracks and routes; an agent may add a new one to an owner's group's end",
          "[timeline-items]") {
    TimelineGroups g;
    g = must(createGroup(g, all(), "00000001", "Sky", {"", 0}, std::vector{GroupMember::param("camera/fov")}));
    g = must(setGroupLocked(g, "00000001", true));
    CHECK(memberLocked(g, GroupMember::param("camera/fov")));
    CHECK_FALSE(memberLocked(g, GroupMember::route("stem.kick.onset>clouds/swell")));
    TimelineGroups open = must(setGroupLocked(g, "00000001", false));
    const TimelineGroups added = must(moveMembers(open, all(), std::vector{GroupMember::route("stem.kick.onset>clouds/swell")},
                                                  {"00000001", 1}));
    CHECK_FALSE(agentEditRefusal(open, added).has_value());
    CHECK(agentEditRefusal(g, must(moveMembers(g, all(), std::vector{GroupMember::route("stem.kick.onset>clouds/swell")},
                                               {"00000001", 1})))
              .has_value());
}

TEST_CASE("Nothing is dropped on a section or among its rows", "[timeline-items]") {
    const TimelineGroups g;
    const auto rows = groupRows(g, all(), {}, kBothOpen);
    const std::vector<GroupMember> dragging{GroupMember::actor("a0")};
    CHECK_FALSE(ui::rowDrop(rows, g, dragging, 2, 0.5f).valid); // the Parameters header
    CHECK_FALSE(ui::rowDrop(rows, g, dragging, 3, 0.2f).valid); // a row in it
    CHECK(ui::rowDrop(rows, g, dragging, 1, 0.8f).valid);       // after the last actor
    CHECK(ui::memberOf(rows[3]) == GroupMember::param("camera/fov"));
    CHECK(ui::memberOf(rows[2]).kind == "section");
}

TEST_CASE("Parameter track and route rows are never taller than a group header", "[timeline-items]") {
    const auto rows = groupRows(TimelineGroups{}, all(), {}, kBothOpen);
    std::vector<float> offsets;
    ui::rowOffsetsFor(rows, ui::TrackDensity::Expanded, {}, 1.0f, 0.0f, offsets);
    CHECK(offsets[1] - offsets[0] == ui::densityHeight(ui::TrackDensity::Expanded)); // an actor
    CHECK(offsets[3] - offsets[2] == ui::kGroupHeaderMax);                           // the section
    CHECK(offsets[4] - offsets[3] == ui::kGroupHeaderMax);                           // a parameter track
}

TEST_CASE("Find finds a parameter track by its target and a route by its source, and shows their sections open",
          "[timeline-items]") {
    const std::vector<Actor> actors{Actor{.id = "a0"}, Actor{.id = "a1"}};
    const std::vector<params::Track> tracks{track("camera/fov", -1, {{0.0, 1.0f}, {2.0, 2.0f}}),
                                            track("clouds/glow/3/intensity", 0, {{0.0, 1.0f}, {4.0, 1.0f}}),
                                            track("nodes/walk_0/position", -1, {{5.0, 0.0f}, {6.0, 1.0f}})};
    const std::vector<RouteInfo> routes{route("stem.kick.onset", "clouds/swell"),
                                        route("stem.bass.level", "camera/fov", -1, false)};
    TimelineGroups g;
    g = must(createGroup(g, all(), "00000001", "Beat", {"", 0}, std::vector{GroupMember::route("stem.bass.level>camera/fov")}));
    TrackIndex index;
    const Items items(tracks, routes);
    const TimelineItemsView view = items.view();
    REQUIRE(index.refresh(TrackIndex::Key{1, 1, 1, 2, "a0", "a1", 10.0}, actors, g, tracks, &view));
    REQUIRE(index.entries().size() == 7);
    const auto keepFor = [&](std::string text, bool active = false, double at = 0.0) {
        TrackFilter f;
        f.text = std::move(text);
        f.activeAtPlayhead = active;
        return index.match(f, FilterContext{at, 0.0, 10.0, {}});
    };
    CHECK(keepFor("glow") == std::vector<char>{0, 0, 0, 1, 0, 0, 0});
    CHECK(keepFor("kick") == std::vector<char>{0, 0, 0, 0, 0, 1, 0});
    CHECK(keepFor("camera") == std::vector<char>{0, 0, 1, 0, 0, 0, 1}); // a route's target is found too
    CHECK(keepFor("beat") == std::vector<char>{0, 0, 0, 0, 0, 0, 1});   // by the group above it
    CHECK(keepFor("walk_0") == std::vector<char>{0, 0, 0, 0, 1, 0, 0}); // by the node it animates
    // Active: a parameter track where its value moves; a route while it is enabled.
    CHECK(keepFor("", true, 1.0) == std::vector<char>{0, 0, 1, 0, 0, 1, 0});
    CHECK(keepFor("", true, 5.5) == std::vector<char>{0, 0, 0, 0, 1, 1, 0});
    // The rows a search leaves: the kept tracks, their groups and sections, all open.
    CHECK(rowIds(filteredGroupRows(g, all(), keepFor("camera"))) ==
          std::vector<std::string>{"g:00000001@0", "r:stem.bass.level>camera/fov@1", "s:@params@0", "p:camera/fov@1"});
}

TEST_CASE("A folded group counts its parameter tracks and routes; a section's lane counts the ungrouped ones",
          "[timeline-items]") {
    const std::vector<Actor> actors{Actor{.id = "a0"}, Actor{.id = "a1"}};
    const std::vector<params::Track> tracks{track("camera/fov", -1, {{0.0, 1.0f}, {2.0, 2.0f}}),
                                            track("clouds/glow/3/intensity", 0, {{4.0, 1.0f}, {6.0, 3.0f}}),
                                            track("nodes/walk_0/position", -1, {{0.0, 1.0f}, {9.0, 1.0f}})}; // still
    const std::vector<RouteInfo> routes{route("stem.kick.onset", "clouds/swell"),
                                        route("stem.bass.level", "camera/fov", -1, false)};
    TimelineGroups g;
    g = must(createGroup(g, all(), "00000001", "Sky", {"", 0},
                         std::vector{GroupMember::param("clouds/glow/3/intensity#0"),
                                     GroupMember::route("stem.kick.onset>clouds/swell")}));
    GroupActivity act;
    const Items items(tracks, routes);
    const TimelineItemsView view = items.view();
    REQUIRE(act.refresh(GroupActivity::Key{1, 1, 1, 2, "a0", "a1", 10.0, 10.0}, actors, g, tracks, &view));
    CHECK(act.countIn("00000001", 1.0, 1.1) == 1); // the route
    CHECK(act.countIn("00000001", 5.0, 5.1) == 2); // and the glow moving
    CHECK(act.countIn(kSectionParams, 1.0, 1.1) == 1); // camera/fov; walk_0 never moves
    CHECK(act.countIn(kSectionParams, 5.0, 5.1) == 0);
    CHECK(act.countIn(kSectionRoutes, 1.0, 1.1) == 0); // the bass route is off
    // Without items the lanes are what they were: actors only.
    GroupActivity actorsOnly;
    REQUIRE(actorsOnly.refresh(GroupActivity::Key{1, 1, 1, 2, "a0", "a1", 10.0, 10.0}, actors, g, tracks));
    CHECK(actorsOnly.countIn("00000001", 5.0, 5.1) == 0);
    CHECK(actorsOnly.lane(kSectionParams) == nullptr);
}

TEST_CASE("The default rules name parameter groups for the part of the scene and route groups for the source",
          "[timeline-items][timeline-tools]") {
    CHECK(parameterGroupNames("nodes/walkA_walk_000_0/position") == std::pair<std::string, std::string>{"Node motion", "Walk A"});
    CHECK(parameterGroupNames("material/ndSign_sign_a/emission#0") == std::pair<std::string, std::string>{"Materials", "Nd Sign"});
    CHECK(parameterGroupNames("clouds/glow/29/intensity~2") == std::pair<std::string, std::string>{"Clouds", "Glow"});
    CHECK(parameterGroupNames("camera/fov").first == "Camera");
    CHECK(parameterGroupNames("fx/kick_wave/radius").first == "Effects");
    CHECK(routeGroupName("stem.kick.onset>clouds/swell") == "Kick");
    CHECK(routeGroupName("stem.bass.level>camera/fov#0~2") == "Bass");
    CHECK(routeGroupName("timeline.blockStep>clouds/swell") == "Timeline");
    CHECK(routeGroupName("audio.bass>root/scale") == "Bass");
    CHECK(routeGroupName("role.drums.onset>root/scale") == "Drums");
    CHECK(routeGroupName("response.onset>root/scale") == "Response");
}

TEST_CASE("The organising pass puts parameter tracks under Parameters and routes under Routes, folded when made",
          "[timeline-items][timeline-tools]") {
    std::vector<std::string> params{"camera/fov", "camera/position"};
    for (int i = 0; i < 8; ++i) {
        params.push_back("clouds/glow/" + std::to_string(i) + "/intensity");
    }
    for (int i = 0; i < 6; ++i) {
        params.push_back("clouds/beam/" + std::to_string(i) + "/intensity");
    }
    params.push_back("clouds/swell");
    const std::vector<std::string> routes{"stem.kick.onset>clouds/swell", "stem.kick.onset>camera/fov",
                                          "stem.bass.level>clouds/swell", "timeline.blockStep>camera/fov"};
    const std::vector<std::string> actors{"kick_1", "kick_2"};
    const TrackIds tracks{actors, params, routes};
    // The owner's actor group "Kick" must not take routes; the actors' plan must not take a route group.
    TimelineGroups g = must(createGroup(TimelineGroups{}, tracks, "0000000a", "Kick", {"", 0},
                                        std::vector{GroupMember::actor("kick_1"), GroupMember::actor("kick_2")}));
    const OrganisePlan plan = defaultItemPlan(g, tracks, params, routes);
    auto outcome = applyOrganisePlan(g, tracks, plan, 7);
    REQUIRE(outcome.has_value());
    const TimelineGroups& out = outcome->groups;
    const auto named = [&](const std::string& name, const std::string& parentName) -> const TrackGroup* {
        for (const auto& [id, grp] : out.groups) {
            const auto p = out.parentOf(GroupMember::group(id));
            const std::string pn = p && !p->empty() ? out.find(*p)->name : std::string{};
            if (grp.name == name && pn == parentName) {
                return &grp;
            }
        }
        return nullptr;
    };
    REQUIRE(named("Parameters", "") != nullptr);
    REQUIRE(named("Camera", "Parameters") != nullptr);
    REQUIRE(named("Clouds", "Parameters") != nullptr);
    // Clouds has more than twelve: its glow and beam tracks nest; the lone swell stays in Clouds.
    REQUIRE(named("Glow", "Clouds") != nullptr);
    CHECK(named("Glow", "Clouds")->children.size() == 8);
    REQUIRE(named("Beam", "Clouds") != nullptr);
    CHECK(std::count(named("Clouds", "Parameters")->children.begin(), named("Clouds", "Parameters")->children.end(),
                     GroupMember::param("clouds/swell")) == 1);
    // Camera has two: no nesting.
    CHECK(named("Camera", "Parameters")->children ==
          std::vector{GroupMember::param("camera/fov"), GroupMember::param("camera/position")});
    REQUIRE(named("Routes", "") != nullptr);
    REQUIRE(named("Kick", "Routes") != nullptr);
    CHECK(named("Kick", "Routes")->children.size() == 2);
    // A source family of one stays in Routes.
    CHECK(named("Bass", "Routes") == nullptr);
    CHECK(named("Routes", "")->children.size() >= 3);
    // The owner's Kick is untouched; everything made is the agent's.
    CHECK(out.find("0000000a")->children == g.find("0000000a")->children);
    for (const std::string& id : outcome->made) {
        CHECK(out.find(id)->byAgent);
    }
    // The two top groups start folded, being new; a second pass finds them and folds nothing.
    CHECK(outcome->folds.size() == 2);
    const std::vector<std::string> more{"camera/fov", "camera/position", "camera/roll"};
    const TrackIds tracks2{actors, more, routes};
    auto again = applyOrganisePlan(out, tracks2, defaultItemPlan(out, tracks2, std::vector<std::string>{"camera/roll"}, {}), 9);
    REQUIRE(again.has_value());
    CHECK(again->made.empty());
    CHECK(again->folds.empty());
    CHECK(named("Camera", "Parameters") != nullptr);
    CHECK(again->groups.parentOf(GroupMember::param("camera/roll")) ==
          again->groups.parentOf(GroupMember::param("camera/fov")));
    // A track already in a group is left alone.
    CHECK(defaultItemPlan(out, tracks, params, routes).groups.empty());
}

TEST_CASE("A removed route leaves its group; a key that names no route stays", "[timeline-items]") {
    using seq::GroupMember;
    seq::TimelineGroups groups;
    groups.root = {GroupMember::group("g"), GroupMember::route("a>x~2")};
    groups.groups["g"] = seq::TrackGroup{.name = "G", .children = {GroupMember::route("a>x"), GroupMember::route("gone>x"),
                                                                 GroupMember::route("a>x~4"), GroupMember::param("a>x~2")}};
    const std::vector<std::string> before{"a>x", "b>x", "a>x~2"};
    const std::vector<std::string> after{"b>x", "a>x"};
    const seq::TimelineGroups out = seq::withoutRoute(groups, before, after, 0);
    CHECK(out.root == std::vector<GroupMember>{GroupMember::group("g"), GroupMember::route("a>x")});
    CHECK(out.groups.at("g").children == std::vector<GroupMember>{GroupMember::route("gone>x"), GroupMember::route("a>x~4"),
                                                                 GroupMember::param("a>x~2")});
    CHECK(out.validate().has_value());
    CHECK(seq::withoutRoute(groups, before, after, 3) == groups);
}
