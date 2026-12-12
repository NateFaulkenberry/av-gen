// ADR-2540 (115 Neon Dreams crowd follow-ups): an arrival clip per schedule entry (E-C1) and a walkable layer per
// schedule entry (E-C2). The fixture is the navmesh test's two-level one: a ground, and a deck on posts over it with a
// ramp up to its south edge, so the same XZ is two walkable layers.
#include "crowd/crowd_desc.hpp"
#include "crowd/crowd_world.hpp"
#include "nav/navmesh.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

void box(nav::NavGeometry& g, glm::vec3 lo, glm::vec3 hi) {
    const glm::vec3 c[8] = {{lo.x, lo.y, lo.z}, {hi.x, lo.y, lo.z}, {hi.x, lo.y, hi.z}, {lo.x, lo.y, hi.z},
                            {lo.x, hi.y, lo.z}, {hi.x, hi.y, lo.z}, {hi.x, hi.y, hi.z}, {lo.x, hi.y, hi.z}};
    const int f[12][3] = {{4, 7, 6}, {4, 6, 5}, {0, 1, 2}, {0, 2, 3}, {0, 4, 5}, {0, 5, 1},
                          {1, 5, 6}, {1, 6, 2}, {2, 6, 7}, {2, 7, 3}, {3, 7, 4}, {3, 4, 0}};
    for (const auto& t : f) {
        const auto base = static_cast<std::uint32_t>(g.vertices.size());
        for (int k = 0; k < 3; ++k) {
            g.vertices.push_back(c[t[k]]);
        }
        g.indices.insert(g.indices.end(), {base, base + 1, base + 2});
    }
}

void quad(nav::NavGeometry& g, glm::vec3 a, glm::vec3 b, glm::vec3 c, glm::vec3 d) {
    const auto base = static_cast<std::uint32_t>(g.vertices.size());
    g.vertices.insert(g.vertices.end(), {a, b, c, d});
    g.indices.insert(g.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
}

// Ground 40 x 40 at y = 0; a 10 x 10 deck at y = 3 on four posts; a ramp from the ground to its south edge.
nav::NavGeometry fixture() {
    nav::NavGeometry g;
    box(g, {-20.0f, -0.5f, -20.0f}, {20.0f, 0.0f, 20.0f});
    box(g, {0.0f, 2.8f, 0.0f}, {10.0f, 3.0f, 10.0f});
    for (const glm::vec2 p : {glm::vec2(0.0f, 0.0f), glm::vec2(9.6f, 0.0f), glm::vec2(0.0f, 9.6f), glm::vec2(9.6f, 9.6f)}) {
        box(g, {p.x, 0.0f, p.y}, {p.x + 0.4f, 2.8f, p.y + 0.4f});
    }
    quad(g, {2.0f, 0.0f, -12.0f}, {2.0f, 3.0f, 0.0f}, {6.0f, 3.0f, 0.0f}, {6.0f, 0.0f, -12.0f});
    return g;
}

struct Fixture {
    std::shared_ptr<nav::NavMesh> mesh = std::make_shared<nav::NavMesh>();
    std::unique_ptr<nav::NavMeshSurface> surface;
    fs::path cache;
    Fixture() {
        cache = fs::temp_directory_path() / ("avgen-crowd-followups-" + std::to_string(::getpid()));
        fs::remove_all(cache);
        ::setenv("AVGEN_NAV_CACHE", cache.c_str(), 1);
        nav::NavMeshSettings s;
        s.tileCells = 64;
        REQUIRE(mesh->build(fixture(), s, false));
        surface = std::make_unique<nav::NavMeshSurface>(mesh);
    }
    ~Fixture() {
        fs::remove_all(cache);
        ::unsetenv("AVGEN_NAV_CACHE");
    }
};

crowd::CrowdDesc describe(const json& groupsAndSchedule) {
    auto d = crowd::crowdFromJson(groupsAndSchedule);
    REQUIRE(d.has_value());
    return *d;
}

std::vector<crowd::AgentInit> agentsOf(int count, glm::vec2 origin, float y = 1e6f) {
    std::vector<crowd::AgentInit> a;
    for (int i = 0; i < count; ++i) {
        crowd::AgentInit in;
        in.node = "a" + std::to_string(i);
        in.group = 0;
        in.position = origin + glm::vec2(0.9f * static_cast<float>(i % 4), 0.9f * static_cast<float>(i / 4));
        in.y = y;
        a.push_back(in);
    }
    return a;
}

} // namespace

TEST_CASE("an entry's clip, clips and layer round-trip, and the bad forms are refused", "[crowd][schema][adr2540]") {
    const json base = {{"groups", json::array({{{"name", "g"}}})},
                       {"schedule", json::array({{{"at", 1.0}, {"group", "g"}, {"command", "goto"},
                                                  {"points", json::array({json::array({1.0, 2.0})})}}})}};
    json one = base;
    one["schedule"][0]["clip"] = "Dance";
    one["schedule"][0]["layer"] = 3.0;
    auto d = crowd::crowdFromJson(one);
    REQUIRE(d.has_value());
    REQUIRE(d->schedule[0].arrivalClips.has_value());
    CHECK(d->schedule[0].arrivalClips->size() == 1);
    CHECK(d->schedule[0].layer.value() == 3.0f);
    CHECK(crowd::crowdToJson(*crowd::crowdFromJson(crowd::crowdToJson(*d))) == crowd::crowdToJson(*d));
    CHECK(crowd::crowdToJson(*d).at("schedule")[0].at("clip") == "Dance");

    json many = base;
    many["schedule"][0]["clips"] = json::array({"A", "B", ""});
    auto m = crowd::crowdFromJson(many);
    REQUIRE(m.has_value());
    CHECK(m->schedule[0].arrivalClips->size() == 3);
    CHECK(crowd::crowdToJson(*m).at("schedule")[0].at("clips") == json::array({"A", "B", ""}));

    // An entry with neither is exactly what it was before: no new keys in its JSON.
    const json plain = crowd::crowdToJson(describe(base));
    CHECK_FALSE(plain.at("schedule")[0].contains("clip"));
    CHECK_FALSE(plain.at("schedule")[0].contains("clips"));
    CHECK_FALSE(plain.at("schedule")[0].contains("layer"));

    json both = one;
    both["schedule"][0]["clips"] = json::array({"A"});
    CHECK_FALSE(crowd::crowdFromJson(both).has_value());
    json emptyList = base;
    emptyList["schedule"][0]["clips"] = json::array();
    CHECK_FALSE(crowd::crowdFromJson(emptyList).has_value());
    json notString = base;
    notString["schedule"][0]["clip"] = 4;
    CHECK_FALSE(crowd::crowdFromJson(notString).has_value());
    json badLayer = base;
    badLayer["schedule"][0]["layer"] = "top";
    CHECK_FALSE(crowd::crowdFromJson(badLayer).has_value());
}

TEST_CASE("members of one group wait on one clip and dance on another, and a seek lands where a play does",
          "[crowd][arrival-clip][determinism][adr2540]") {
    Fixture fx;
    // 12 members walk to a spot at 2 s and stand there with a seeded draw of three clips; at 20 s a hold gives them one
    // clip; at 30 s a goto with an empty name releases them to cues.
    const json block = {
        {"groups", json::array({{{"name", "g"}, {"seed", 7}, {"clips", {{"idle", "Wait"}, {"walk", "Walk"}}}}})},
        {"schedule",
         json::array({{{"at", 2.0}, {"group", "g"}, {"command", "goto"},
                       {"area", {{"center", json::array({-10.0, -10.0})}, {"halfExtents", json::array({2.0, 2.0})}}},
                       {"clips", json::array({"DanceA", "DanceB", "DanceC"})}},
                      {{"at", 20.0}, {"group", "g"}, {"command", "hold"}, {"clip", "Crazy"}},
                      {{"at", 22.0}, {"group", "g"}, {"command", "goto"},
                       {"area", {{"center", json::array({-10.0, 10.0})}, {"halfExtents", json::array({2.0, 2.0})}}},
                       {"clip", ""}}})}};
    crowd::CrowdWorld w;
    w.configure(describe(block), agentsOf(12, {-12.0f, -16.0f}), fx.surface.get());
    REQUIRE(w.size() == 12);

    const auto clipOf = [&](const crowd::CrowdWorld& cw, std::size_t i, double t) {
        const crowd::AgentPose p = cw.pose(i, t);
        return p.clip != nullptr ? *p.clip : std::string("<none>");
    };

    w.advanceTo(1.0); // before the command: the group's idle clip
    for (std::size_t i = 0; i < w.size(); ++i) {
        CHECK(clipOf(w, i, 1.0) == "Wait");
    }
    w.advanceTo(12.0); // arrived and standing: each on its drawn clip
    std::set<std::string> seen;
    std::size_t arrived = 0;
    for (std::size_t i = 0; i < w.size(); ++i) {
        if (w.state().mode[i] == crowd::AgentMode::Arrived) {
            ++arrived;
            const std::string c = clipOf(w, i, 12.0);
            CHECK((c == "DanceA" || c == "DanceB" || c == "DanceC"));
            seen.insert(c);
        }
    }
    CHECK(arrived == 12);
    CHECK(seen.size() >= 2); // a seeded draw, not one clip for everybody
    w.advanceTo(21.0); // held: one clip for all
    for (std::size_t i = 0; i < w.size(); ++i) {
        CHECK(clipOf(w, i, 21.0) == "Crazy");
    }
    w.advanceTo(60.0); // arrived at the third entry, released: the crowd drives no clip
    for (std::size_t i = 0; i < w.size(); ++i) {
        CHECK(w.state().mode[i] == crowd::AgentMode::Arrived);
        CHECK(clipOf(w, i, 60.0) == "<none>");
    }

    // A cold seek to each of these seconds lands on the same state and the same clips as the play did.
    for (const double t : {1.0, 12.0, 21.0, 60.0, 12.5, 21.5}) {
        crowd::CrowdWorld played;
        played.configure(describe(block), agentsOf(12, {-12.0f, -16.0f}), fx.surface.get());
        for (std::int64_t k = 1; k <= static_cast<std::int64_t>(t * crowd::kStepsPerSecond); ++k) {
            played.advanceToStep(k);
        }
        crowd::CrowdWorld sought;
        sought.configure(describe(block), agentsOf(12, {-12.0f, -16.0f}), fx.surface.get());
        sought.advanceTo(60.0); // go past it, then seek back through the checkpoints
        sought.advanceTo(t);
        CHECK(played.stateHash() == sought.stateHash());
        for (std::size_t i = 0; i < played.size(); ++i) {
            CHECK(clipOf(played, i, t) == clipOf(sought, i, t));
        }
    }
}

TEST_CASE("a group with no arrival clip poses exactly as before", "[crowd][arrival-clip][adr2540]") {
    Fixture fx;
    const json block = {{"groups", json::array({{{"name", "g"}, {"clips", {{"idle", "Wait"}}}}})},
                        {"schedule", json::array({{{"at", 1.0}, {"group", "g"}, {"command", "goto"},
                                                   {"points", json::array({json::array({-5.0, -5.0})})}}})}};
    crowd::CrowdWorld w;
    w.configure(describe(block), agentsOf(4, {-12.0f, -16.0f}), fx.surface.get());
    w.advanceTo(40.0);
    for (std::size_t i = 0; i < w.size(); ++i) {
        const crowd::AgentPose p = w.pose(i, 40.0);
        REQUIRE(p.clip != nullptr);
        CHECK(*p.clip == "Wait");
    }
}

TEST_CASE("the navmesh surface routes from and to the layer it is told, under a deck or on it", "[crowd][layer][navmesh][adr2540]") {
    Fixture fx;
    const glm::vec2 under(2.0f, 2.0f), farOut(-15.0f, -15.0f);
    // Under the deck at (2,2) to the open ground at (-15,-15): straight out from under the deck.
    const nav::NavPath low = fx.surface->findPath(under, farOut, 0.3f, 0.0f, 0.0f);
    REQUIRE(low.ok());
    // On the deck at the same XZ, to the same ground: the deck's only way down is its ramp, at the south edge.
    const nav::NavPath high = fx.surface->findPath(under, farOut, 0.3f, 3.0f, 0.0f);
    REQUIRE(high.ok());
    CHECK(high.length > low.length + 4.0f);
    // The goal's layer: to the deck at (8,8) from the ground at (-15,-15) is a climb up the ramp; to the ground under
    // the deck at (8,8) is not.
    const nav::NavPath toDeck = fx.surface->findPath(farOut, {8.0f, 8.0f}, 0.3f, 0.0f, 3.0f);
    const nav::NavPath toUnder = fx.surface->findPath(farOut, {8.0f, 8.0f}, 0.3f, 0.0f, 0.0f);
    REQUIRE(toDeck.ok());
    REQUIRE(toUnder.ok());
    CHECK(toDeck.length > toUnder.length + 4.0f);
    // No layer given is what the call was before: the same answer as the surface's own hint.
    const nav::NavPath dflt = fx.surface->findPath(farOut, {8.0f, 8.0f}, 0.3f);
    const nav::NavPath explicitNone = fx.surface->findPath(farOut, {8.0f, 8.0f}, 0.3f, nav::kNoLayer, nav::kNoLayer);
    CHECK(dflt.length == explicitNone.length);
    CHECK(dflt.points == explicitNone.points);
    // The walls it steers by belong to the layer too: the deck's posts are walls of the ground under it only.
    std::vector<nav::NavDisc> d;
    std::vector<nav::NavSegment> underWalls, deckWalls;
    fx.surface->staticObstacles({0.2f, 0.2f}, 1.5f, d, underWalls, 0.0f);
    fx.surface->staticObstacles({0.2f, 0.2f}, 1.5f, d, deckWalls, 3.0f);
    CHECK(underWalls.size() != deckWalls.size());
}

TEST_CASE("an entry's layer sends a group along the walkway under a deck, and agents on the deck stay on it",
          "[crowd][layer][determinism][adr2540]") {
    Fixture fx;
    // Group `low` stands under the deck and goes to the far side of it, still under it. Group `up` stands on the deck.
    const json block = {
        {"groups", json::array({{{"name", "low"}}, {{"name", "up"}}})},
        {"schedule", json::array({{{"at", 0.5}, {"group", "low"}, {"command", "goto"}, {"layer", 0.0},
                                   {"points", json::array({json::array({8.0, 8.0})})}},
                                  {{"at", 0.5}, {"group", "up"}, {"command", "goto"}, {"layer", 3.0},
                                   {"points", json::array({json::array({8.0, 3.0})})}}})}};
    std::vector<crowd::AgentInit> agents = agentsOf(2, {2.0f, 2.0f}, 0.0f);
    for (int i = 0; i < 2; ++i) {
        crowd::AgentInit a;
        a.node = "u" + std::to_string(i);
        a.group = 1;
        a.position = {2.0f + 0.9f * static_cast<float>(i), 5.0f};
        a.y = 3.0f;
        agents.push_back(a);
    }
    crowd::CrowdWorld w;
    w.configure(describe(block), agents, fx.surface.get());
    w.advanceTo(40.0);
    for (std::size_t i = 0; i < w.size(); ++i) {
        INFO("agent " << i << " mode " << crowd::agentModeName(w.state().mode[i]) << " at (" << w.state().pos[i].x << ", "
                      << w.state().pos[i].y << ") y " << w.state().y[i]);
        CHECK(w.state().mode[i] == crowd::AgentMode::Arrived);
        CHECK(glm::length(w.state().pos[i] - w.state().goal[i]) < 1.0f);
    }
    CHECK(std::fabs(w.state().y[0]) < 0.4f); // under the deck
    CHECK(std::fabs(w.state().y[1]) < 0.4f);
    CHECK(std::fabs(w.state().y[2] - 3.0f) < 0.4f); // on it
    CHECK(std::fabs(w.state().y[3] - 3.0f) < 0.4f);

    // The layer is state of the schedule, so a seek lands where a play does.
    crowd::CrowdWorld played;
    played.configure(describe(block), agents, fx.surface.get());
    for (std::int64_t k = 1; k <= 7 * crowd::kStepsPerSecond; ++k) {
        played.advanceToStep(k);
    }
    crowd::CrowdWorld sought;
    sought.configure(describe(block), agents, fx.surface.get());
    sought.advanceTo(40.0);
    sought.advanceTo(7.0);
    CHECK(played.stateHash() == sought.stateHash());
}
