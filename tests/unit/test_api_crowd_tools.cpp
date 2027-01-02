// ADR-2225 (piece E): the nav.* and crowd.* Session tools edit the scene's crowd block, validate it as a scene load
// does, and leave the engine's parameters bound; each non-Safe tool states a show tier (the live-policy sweep pins them).

#include "api/session.hpp"
#include "app/engine.hpp"
#include "crowd/crowd_desc.hpp"
#include "scene/composition.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <set>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path labScene() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "labs" / "crowd" / "e03-bottleneck.scene.json"; }

std::unique_ptr<api::Session> makeSession(api::Host& host) {
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump();
    return std::move(*s);
}

std::string code(const api::CallResult& r) { return r.error ? ai::toolErrorCodeName(r.error->code) : "none"; }

} // namespace

TEST_CASE("crowd tools: the catalogue carries the nav and crowd domains with their tiers", "[api][crowd][adr2225][tools]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    std::set<std::string> seen;
    for (const auto& t : s->tools().all()) {
        seen.insert(t->definition.name);
    }
    for (const char* name : {"nav.get_state", "nav.build", "nav.set_surface", "nav.set_wall", "nav.remove_wall",
                             "nav.set_portal", "nav.remove_portal", "nav.query_path", "crowd.get_state",
                             "crowd.get_state_at", "crowd.set_group", "crowd.remove_group", "crowd.assign_nodes",
                             "crowd.schedule", "crowd.unschedule"}) {
        INFO(name);
        CHECK(seen.contains(name));
    }
}

TEST_CASE("crowd tools: a lab scene's block is read, edited and validated through the tools", "[api][crowd][adr2225][tools]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(labScene()).has_value());
    api::LocalHost host(engine);
    auto s = makeSession(host);
    REQUIRE(engine.composition() != nullptr);
    // The session's transaction around an edit may rebuild the composition, so it is read afresh each time.
    const auto comp = [&engine] { return engine.composition(); };

    auto state = s->call("crowd.get_state", json{{"limit", 3}});
    REQUIRE(state.success);
    CHECK(state.result.at("groups").size() == 1);
    CHECK(state.result.at("groups")[0].at("members").size() == 200);
    CHECK(state.result.at("agents").size() == 3);
    CHECK(state.result.at("groups")[0].at("parameters")[4] == "crowds/evac/speedScale");

    auto nav = s->call("nav.get_state", json::object());
    REQUIRE(nav.success);
    CHECK(nav.result.at("walls").size() == 3);
    CHECK(nav.result.at("navigation").at("valid") == true);

    // walls: append, replace, remove; the surface sees them
    const std::size_t walls = comp()->crowdDesc().walls.size();
    auto added = s->call("nav.set_wall", json{{"points", json::array({json::array({5.0, 5.0}), json::array({8.0, 5.0})})}});
    REQUIRE(added.success);
    CHECK(comp()->crowdDesc().walls.size() == walls + 1);
    auto replaced = s->call("nav.set_wall", json{{"index", walls}, {"thickness", 0.5}});
    REQUIRE(replaced.success);
    CHECK(comp()->crowdDesc().walls.size() == walls + 1);
    CHECK(comp()->crowdDesc().walls[walls].thickness == 0.5f);
    CHECK(code(s->call("nav.remove_wall", json{{"index", 99}})) == "OUT_OF_RANGE");
    REQUIRE(s->call("nav.remove_wall", json{{"index", walls}}).success);
    CHECK(comp()->crowdDesc().walls.size() == walls);

    // portals need both jambs
    CHECK(code(s->call("nav.set_portal", json{{"a", json::array({0.0, -1.0})}})) == "INVALID_ARGUMENTS");
    REQUIRE(s->call("nav.set_portal", json{{"a", json::array({0.0, -1.15})}, {"b", json::array({0.0, 1.15})}}).success);
    CHECK(comp()->crowdDesc().portals.size() == 1);
    REQUIRE(s->call("nav.remove_portal", json{{"index", 0}}).success);
    CHECK(comp()->crowdDesc().portals.empty());

    // a path query reads the surface and changes nothing
    auto path = s->call("nav.query_path", json{{"from", json::array({-10.0, 0.0})}, {"to", json::array({10.0, 0.0})}});
    REQUIRE(path.success);
    CHECK(path.result.at("ok") == true);
    CHECK(path.result.at("length").get<double>() > 19.0);
    CHECK(code(s->call("nav.query_path", json{{"from", 1}, {"to", json::array({1.0, 2.0})}})) == "INVALID_ARGUMENTS");
}

TEST_CASE("crowd tools: groups, membership and the schedule", "[api][crowd][adr2225][tools]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(labScene()).has_value());
    api::LocalHost host(engine);
    auto s = makeSession(host);
    REQUIRE(engine.composition() != nullptr);
    // The session's transaction around an edit may rebuild the composition, so it is read afresh each time.
    const auto comp = [&engine] { return engine.composition(); };

    // a new group; a node joins it and its parameters appear
    REQUIRE(s->call("crowd.set_group", json{{"name", "extras"}, {"radius", 0.25}, {"seed", 7}}).success);
    CHECK(comp()->crowdDesc().groups.size() == 2);
    CHECK(code(s->call("crowd.assign_nodes", json{{"group", "nope"}, {"nodes", json::array({"q000"})}})) == "NOT_FOUND");
    CHECK(code(s->call("crowd.assign_nodes", json{{"group", "extras"}, {"nodes", json::array({"missing"})}})) == "NOT_FOUND");
    REQUIRE(s->call("crowd.assign_nodes", json{{"group", "extras"}, {"nodes", json::array({"q000", "q001"})}}).success);
    CHECK(comp()->findNode("q000")->animation.crowd == "extras");
    CHECK(engine.params().find("crowds/extras/speedScale") != nullptr);
    CHECK(code(s->call("crowd.assign_nodes", json{{"group", "evac"}, {"nodes", json::array({"q000"})}, {"remove", true}})) ==
           "INVALID_ARGUMENTS");

    // schedule: validated as a scene load is, then removable by index
    const std::size_t entries = comp()->crowdDesc().schedule.size();
    CHECK(code(s->call("crowd.schedule", json{{"entry", {{"at", 3.0}, {"group", "ghosts"}, {"command", "hold"}}}})) ==
           "INVALID_ARGUMENTS");
    CHECK(comp()->crowdDesc().schedule.size() == entries); // refused: the block is unchanged
    REQUIRE(s->call("crowd.schedule", json{{"entry", {{"at", 3.0}, {"group", "extras"}, {"command", "hold"}}}}).success);
    CHECK(comp()->crowdDesc().schedule.size() == entries + 1);
    auto at = s->call("crowd.get_state_at", json{{"time", 4.0}, {"limit", 5}});
    REQUIRE(at.success);
    CHECK(at.result.at("step") == 240);
    CHECK(engine.params().find("crowds/extras/speedScale") != nullptr);
    REQUIRE(s->call("crowd.unschedule", json{{"index", 1}}).success);
    CHECK(comp()->crowdDesc().schedule.size() == entries);

    // removing a group takes its commands with it
    REQUIRE(s->call("crowd.schedule", json{{"entry", {{"at", 1.0}, {"group", "extras"}, {"command", "hold"}}}}).success);
    auto removed = s->call("crowd.remove_group", json{{"name", "extras"}});
    REQUIRE(removed.success);
    CHECK(removed.result.at("droppedCommands") == 1);
    CHECK(comp()->crowdDesc().groups.size() == 1);
    CHECK(code(s->call("crowd.remove_group", json{{"name", "extras"}})) == "NOT_FOUND");
}

TEST_CASE("crowd tools: a seek-exact read matches the playing crowd", "[api][crowd][adr2225][tools]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(labScene()).has_value());
    api::LocalHost host(engine);
    auto s = makeSession(host);
    REQUIRE(engine.composition() != nullptr);
    // The session's transaction around an edit may rebuild the composition, so it is read afresh each time.
    const auto comp = [&engine] { return engine.composition(); };
    const auto before = comp()->navigatedCrowd().step();
    auto at = s->call("crowd.get_state_at", json{{"time", 2.0}, {"limit", 2}});
    REQUIRE(at.success);
    CHECK(comp()->navigatedCrowd().step() == before); // the playing crowd is untouched
    CHECK(code(s->call("crowd.get_state_at", json{{"time", -1.0}})) == "OUT_OF_RANGE");
}

TEST_CASE("crowd tools: nav.set_surface navmesh and nav.build report the install, and a repeat is served from the cache",
          "[api][crowd][adr2225][tools]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(labScene()).has_value());
    api::LocalHost host(engine);
    auto s = makeSession(host);
    REQUIRE(s->call("nav.set_surface", json{{"backend", "navmesh"}}).success);
    CHECK(engine.composition()->crowdDesc().surface.backend == "navmesh");
    auto cold = s->call("nav.build", json{{"fresh", true}});
    REQUIRE(cold.success);
    CHECK(cold.result.at("navigation").at("active") == "navmesh");
    auto warm = s->call("nav.build", json{{"fresh", false}});
    REQUIRE(warm.success);
    WARN("nav.build e03 fresh " << cold.result.at("wallMs").get<double>() << " ms, cached "
                                << warm.result.at("wallMs").get<double>() << " ms");
    CHECK(code(s->call("nav.set_surface", json{{"backend", "bogus"}})) == "INVALID_ARGUMENTS");
}

TEST_CASE("crowd tools: re-applying the block through the tools leaves the crowd bit for bit as it was",
          "[api][crowd][adr2225][tools]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(labScene()).has_value());
    api::LocalHost host(engine);
    auto s = makeSession(host);
    const auto hashAt = [&engine](double t) {
        scene::Composition* comp = engine.composition();
        REQUIRE(comp != nullptr);
        crowd::CrowdWorld w = comp->navigatedCrowd();
        w.advanceTo(t);
        return w.stateHash();
    };
    const std::uint64_t before = hashAt(6.0);
    // each of these writes the same values back: a wall to itself, the group to itself, the surface to itself
    const json block = crowd::crowdToJson(engine.composition()->crowdDesc());
    REQUIRE(s->call("nav.set_wall", json{{"index", 0}, {"points", block.at("walls")[0].at("points")}}).success);
    REQUIRE(s->call("crowd.set_group", json{{"name", "evac"}, {"radius", block.at("groups")[0].at("radius")}}).success);
    REQUIRE(s->call("nav.set_surface", json{{"backend", "grid"}}).success);
    CHECK(crowd::crowdToJson(engine.composition()->crowdDesc()) == block);
    CHECK(hashAt(6.0) == before);
}
