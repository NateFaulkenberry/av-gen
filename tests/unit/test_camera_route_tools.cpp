// camera.set_path and camera.check_route through a real session over a real engine: a path is written as ordinary camera
// keys, and the check reads them back against a scatter's instances.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "support/gltf_fixture.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
using Catch::Approx;
namespace fs = std::filesystem;

namespace {

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message << " / " << r.error->recovery);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

json placement(float x, float z, float s) { return json::array({x, 0.0f, z, 0.0f, 0.0f, 0.0f, 1.0f, s, s, s}); }

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    explicit Rig(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_campath_" + name + "_" + std::to_string(getpid()))) {
        fs::remove_all(root);
        fs::create_directories(root / "work");
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.writeRoots = {root / "work"};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        const auto r = s->call("project.create", json{{"path", "field/"}, {"scene", "empty"}});
        INFO(code(r));
        REQUIRE(r.success);
        const fs::path folder = fs::path(r.result.at("folder").get<std::string>());
        fs::create_directories(folder / "assets/models");
        std::array<testsupport::GlbMesh, 1> meshes;
        meshes[0].node = "body";
        meshes[0].material = "Stone";
        meshes[0].color = {0.5f, 0.5f, 0.5f};
        testsupport::appendBox(meshes[0], {-0.5f, 0.0f, -0.5f}, {0.5f, 1.0f, 0.5f});
        fs::copy_file(testsupport::writeMeshesGlb("campath_rock_" + name, meshes), folder / "assets/models/rock.glb",
                      fs::copy_options::overwrite_existing);
        fs::create_directories(folder / "art/out");
        std::ofstream(folder / "art/out/rock.points.json")
            << json{{"points", json::array({placement(0, 0, 1), placement(4, 0, 2), placement(0, 6, 0.5f)})},
                    {"instance", "rock"}, {"units", "metres"}, {"upAxis", "Y"}}.dump();
        const auto made2 = s->call("scene.create_node", json{{"name", "boulders"}, {"kind", "scatter"},
                                                            {"asset", "asset://project/models/rock.glb"},
                                                            {"points", "art/out/rock.points.json"}});
        INFO(code(made2));
        REQUIRE(made2.success);
        for (int i = 0; i < 3; ++i) {
            engine.settle();
        }
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    api::CallResult call(const std::string& tool, const json& args) { return s->call(tool, args); }
    // A straight run along +x at height y, z = 0, from x = -10 at 5 m/s.
    api::CallResult run(float y, json extra = json::object()) {
        json args{{"points", json::array({json{{"position", {-10.0, y, 0.0}}}, json{{"position", {20.0, y, 0.0}}}})},
                  {"speed", 5.0}};
        args.update(extra);
        return call("camera.set_path", args);
    }
};

} // namespace

TEST_CASE("camera.set_path writes the move as ordinary keys on the camera, and says when it starts and ends",
          "[api][camera][route]") {
    Rig rig("set");
    const auto r = rig.run(1.0f);
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("startTime") == Approx(0.0));
    CHECK(r.result.at("endTime") == Approx(6.0).margin(0.01)); // 30 m at 5 m/s
    CHECK(r.result.at("lengthMetres") == Approx(30.0).margin(0.2));
    CHECK(r.result.at("stops").size() == 2);
    CHECK(r.result.dump().size() < 1500);
    const auto state = rig.call("sequencer.get_state", json{});
    REQUIRE(state.success);
    int found = 0;
    for (const json& t : state.result.at("tracks")) {
        const std::string target = t.value("target", "");
        if (target == "camera/position" || target == "camera/target") {
            ++found;
        }
    }
    CHECK(found == 2);
    // The camera really is where the path says at t = 3 s (x = 5), through the engine's own timeline.
    const params::IParameter* pos = rig.engine.params().find("camera/position");
    REQUIRE(pos != nullptr);
    const auto* track = rig.engine.timeline().findTrack("camera/position");
    REQUIRE(track != nullptr);
    CHECK(track->evaluate(3.0)[0] == Approx(5.0).margin(0.05));
    // A second path replaces the first, and says how many keys it replaced.
    const auto again = rig.run(2.0f);
    REQUIRE(again.success);
    CHECK(again.result.at("replacedKeys").get<int>() > 0);
}

TEST_CASE("camera.check_route finds the scatter instance a route flies through, at the time it gets there",
          "[api][camera][route]") {
    Rig rig("hit");
    REQUIRE(rig.run(0.5f).success);
    const auto r = rig.call("camera.check_route", json{{"radius", 0.3}});
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("clear") == false);
    REQUIRE(r.result.at("problemCount").get<int>() >= 2); // the rock at x = 0 and the one at x = 4
    const json& first = r.result.at("problems")[0];
    CHECK(first.at("what").get<std::string>().find("boulders") != std::string::npos);
    CHECK(first.at("kind") == "obstacle");
    // The rock at the origin is 1 m wide: contact from x = -0.8, reached 9.2 m into a 5 m/s run.
    CHECK(first.at("time").get<double>() == Approx(1.84).margin(0.1));
    CHECK(first.at("distance").get<double>() < 0.3);
    CHECK(r.result.dump().size() < 2500);
}

TEST_CASE("camera.check_route calls a route over the rocks clear and says how much room it had", "[api][camera][route]") {
    Rig rig("clear");
    REQUIRE(rig.run(6.0f).success);
    const auto r = rig.call("camera.check_route", json{{"radius", 0.3}});
    REQUIRE(r.success);
    CHECK(r.result.at("clear") == true);
    CHECK(r.result.at("problems").empty());
    REQUIRE(r.result.at("minClearance").is_object());
    CHECK(r.result.at("minClearance").at("metres").get<double>() == Approx(3.8).margin(0.2)); // 6 m over a 2.2 m rock
}

TEST_CASE("camera.check_route ignores the layers it is told to, and answers the same twice", "[api][camera][route]") {
    Rig rig("ignore");
    REQUIRE(rig.run(0.5f).success);
    json names = json::array();
    for (const auto& p : rig.engine.scene().procedurals) {
        names.push_back(p.name);
    }
    const auto blind = rig.call("camera.check_route", json{{"ignore", names}});
    REQUIRE(blind.success);
    CHECK(blind.result.at("clear") == true);
    const auto a = rig.call("camera.check_route", json{});
    const auto b = rig.call("camera.check_route", json{});
    REQUIRE(a.success);
    CHECK(a.result == b.result);
}

TEST_CASE("camera.set_path and camera.check_route refuse what they cannot do, naming the fault", "[api][camera][route]") {
    Rig rig("refuse");
    const auto none = rig.call("camera.check_route", json{});
    CHECK_FALSE(none.success);
    CHECK(code(none) == "INVALID_ARGUMENTS");
    const auto one = rig.call("camera.set_path", json{{"points", json::array({json{{"position", {0, 0, 0}}}})}});
    CHECK_FALSE(one.success);
    const auto backwards = rig.call("camera.set_path", json{{"points", json::array({json{{"position", {0, 0, 0}}, {"time", 5.0}},
                                                                                    json{{"position", {9, 0, 0}}, {"time", 2.0}}})}});
    CHECK_FALSE(backwards.success);
    REQUIRE(backwards.error.has_value());
    CHECK(backwards.error->details.dump().find("points[1].time") != std::string::npos);
}

TEST_CASE("camera.check_route finds instances of a scatter that was moved with its node", "[api][camera][route]") {
    Rig rig("moved");
    const auto made = rig.call("scene.create_node", json{{"name", "far"}, {"kind", "scatter"},
                                                        {"asset", "asset://project/models/rock.glb"},
                                                        {"points", "art/out/rock.points.json"},
                                                        {"position", {0.0, 0.0, 30.0}}});
    REQUIRE(made.success);
    for (int i = 0; i < 3; ++i) {
        rig.engine.settle();
    }
    // Along z = 30 at rock height: the moved rock at (0, 30) is the one in the way, 9.2 m into the run.
    const auto path = rig.call("camera.set_path", json{{"points", json::array({json{{"position", {-10.0, 0.5, 30.0}}},
                                                                              json{{"position", {20.0, 0.5, 30.0}}}})},
                                                      {"speed", 5.0}});
    REQUIRE(path.success);
    const auto r = rig.call("camera.check_route", json{{"radius", 0.3}});
    REQUIRE(r.success);
    REQUIRE(r.result.at("problemCount").get<int>() >= 1);
    const json& first = r.result.at("problems")[0];
    CHECK(first.at("what").get<std::string>().find("far") != std::string::npos);
    CHECK(first.at("time").get<double>() == Approx(1.84).margin(0.1));
}
