// camera.check_route against models part by part, the ground under the eye and what is overhead, through a real session:
// an imported ground mesh the path runs over is ground and not an obstacle, a tree's limb over the path leaves the space
// under it free and reports its headroom, a post in the path is named by its part, a terrain height image's bump is
// reported, and thousands of scatter instances are checked in a fraction of a second.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "support/gltf_fixture.hpp"
#include "support/height_png.hpp"
#include "support/morph_fixture.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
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

struct Rig {
    fs::path root, folder;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    explicit Rig(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_routeparts_" + name + "_" + std::to_string(getpid()))) {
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
        folder = fs::path(r.result.at("folder").get<std::string>());
        fs::create_directories(folder / "assets/models");
        fs::create_directories(folder / "art/out");
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    api::CallResult call(const std::string& tool, const json& args) { return s->call(tool, args); }
    void settle() {
        for (int i = 0; i < 3; ++i) {
            engine.settle();
        }
    }
    void addModel(const std::string& node, const std::string& file, std::span<const testsupport::GlbMesh> meshes,
                  glm::vec3 at = {0.0f, 0.0f, 0.0f}) {
        fs::copy_file(testsupport::writeMeshesGlb("routeparts_" + file, meshes), folder / "assets/models" / (file + ".glb"),
                      fs::copy_options::overwrite_existing);
        const auto r = call("scene.create_node", json{{"name", node}, {"kind", "gltf"},
                                                      {"asset", "asset://project/models/" + file + ".glb"},
                                                      {"position", {at.x, at.y, at.z}}});
        INFO(code(r));
        REQUIRE(r.success);
        settle();
    }
    // A straight run from `a` to `b` at 5 m/s.
    api::CallResult run(glm::vec3 a, glm::vec3 b) {
        return call("camera.set_path", json{{"points", json::array({json{{"position", {a.x, a.y, a.z}}},
                                                                  json{{"position", {b.x, b.y, b.z}}}})},
                                            {"speed", 5.0}});
    }
};

testsupport::GlbMesh part(const std::string& node, glm::vec3 lo, glm::vec3 hi) {
    testsupport::GlbMesh m;
    m.node = node;
    m.material = node;
    m.color = {0.4f, 0.3f, 0.2f};
    testsupport::appendBox(m, lo, hi);
    return m;
}

// A bowl 200 m across: y = 0.0015 (x^2 + z^2), a 40 x 40 grid of quads. Every path through its middle lies inside its box.
testsupport::GlbMesh bowl(const std::string& node) {
    testsupport::GlbMesh m;
    m.node = node;
    m.material = node;
    constexpr int n = 40;
    for (int j = 0; j <= n; ++j) {
        for (int i = 0; i <= n; ++i) {
            const float x = -100.0f + 200.0f * static_cast<float>(i) / n, z = -100.0f + 200.0f * static_cast<float>(j) / n;
            m.positions.push_back({x, 0.0015f * (x * x + z * z), z});
            m.normals.push_back({0.0f, 1.0f, 0.0f});
        }
    }
    for (int j = 0; j < n; ++j) {
        for (int i = 0; i < n; ++i) {
            const auto a = static_cast<std::uint32_t>(j * (n + 1) + i), b = a + 1, c = a + n + 1, d = c + 1;
            for (const std::uint32_t k : {a, c, b, b, c, d}) {
                m.indices.push_back(k);
            }
        }
    }
    return m;
}

} // namespace

TEST_CASE("an imported ground mesh under the path is ground: the eye height is reported and it is no obstacle",
          "[api][camera][route][parts]") {
    Rig rig("ground");
    const std::array<testsupport::GlbMesh, 1> mesh = {bowl("hollow")};
    rig.addModel("hollow", "bowl", mesh);
    REQUIRE(rig.run({-30.0f, 2.0f, 0.0f}, {30.0f, 2.0f, 0.0f}).success);
    const auto r = rig.call("camera.check_route", json{});
    INFO(code(r));
    REQUIRE(r.success);
    INFO(r.result.dump(1));
    // The path is inside the bowl's whole box and 0.65 m above its rim at the ends: nothing was touched.
    CHECK(r.result.at("clear") == true);
    REQUIRE(r.result.at("minGround").is_object());
    CHECK(r.result.at("minGround").at("what") == "hollow");
    CHECK(r.result.at("minGround").at("eyeHeight").get<double>() == Approx(0.65).margin(0.15));
    // Dropped under the clearance the ground is the problem, named by the model.
    REQUIRE(rig.run({-30.0f, 1.5f, 0.0f}, {30.0f, 1.5f, 0.0f}).success);
    const auto low = rig.call("camera.check_route", json{{"groundClearance", 0.3}});
    REQUIRE(low.success);
    REQUIRE(low.result.at("problemCount").get<int>() >= 1);
    CHECK(low.result.at("problems")[0].at("kind") == "ground");
    CHECK(low.result.at("problems")[0].at("what") == "hollow");
    CHECK(low.result.at("problems")[0].at("distance").get<double>() < 0.3);
}

TEST_CASE("a tree is tested part by part: the space under a limb is free, and its headroom is reported",
          "[api][camera][route][parts]") {
    Rig rig("limb");
    const std::array<testsupport::GlbMesh, 2> tree = {part("trunk", {-0.4f, 0.0f, -0.4f}, {0.4f, 6.0f, 0.4f}),
                                                      part("limb", {0.0f, 4.0f, -0.2f}, {8.0f, 4.4f, 0.2f})};
    rig.addModel("oak", "oak", tree);
    // Along z at x = 4, under the limb (its underside is 4.0 m up; the eye is 1.7 m up).
    REQUIRE(rig.run({4.0f, 1.7f, -10.0f}, {4.0f, 1.7f, 10.0f}).success);
    const auto under = rig.call("camera.check_route", json{});
    REQUIRE(under.success);
    INFO(under.result.dump(1));
    CHECK(under.result.at("clear") == true);
    REQUIRE(under.result.at("minHeadroom").is_object());
    CHECK(under.result.at("minHeadroom").at("headroom").get<double>() == Approx(2.3).margin(0.05));
    CHECK(under.result.at("minHeadroom").at("what") == "oak");
    CHECK(under.result.at("minHeadroom").at("part") == "limb");
    CHECK(under.result.at("minClearance").at("metres").get<double>() == Approx(2.3).margin(0.05));
    // Raised until the limb is 0.1 m over the eye: that is an overhead problem naming the limb.
    REQUIRE(rig.run({4.0f, 3.9f, -10.0f}, {4.0f, 3.9f, 10.0f}).success);
    const auto tight = rig.call("camera.check_route", json{{"radius", 0.05}});
    REQUIRE(tight.success);
    CHECK(tight.result.at("clear") == false);
    bool overhead = false;
    for (const json& p : tight.result.at("problems")) {
        if (p.at("kind") == "overhead") {
            overhead = true;
            CHECK(p.at("part") == "limb");
            CHECK(p.at("distance").get<double>() == Approx(0.1).margin(0.05));
        }
    }
    CHECK(overhead);
    // Through the trunk: the nearest part is the trunk.
    REQUIRE(rig.run({-5.0f, 1.7f, 0.0f}, {0.0f, 1.7f, 0.0f}).success);
    const auto trunk = rig.call("camera.check_route", json{});
    REQUIRE(trunk.success);
    REQUIRE(trunk.result.at("problemCount").get<int>() >= 1);
    CHECK(trunk.result.at("problems")[0].at("what") == "oak");
    CHECK(trunk.result.at("problems")[0].at("part") == "trunk");
}

TEST_CASE("a post in the path is a hit, named by its part", "[api][camera][route][parts]") {
    Rig rig("post");
    const std::array<testsupport::GlbMesh, 2> fence = {part("rail", {-8.0f, 0.9f, 3.0f}, {-2.0f, 1.0f, 3.1f}),
                                                       part("post", {4.9f, 0.0f, -0.1f}, {5.1f, 2.0f, 0.1f})};
    rig.addModel("fence", "fence", fence);
    REQUIRE(rig.run({0.0f, 1.2f, 0.0f}, {10.0f, 1.2f, 0.0f}).success);
    const auto r = rig.call("camera.check_route", json{});
    REQUIRE(r.success);
    INFO(r.result.dump(1));
    REQUIRE(r.result.at("problemCount").get<int>() == 1);
    const json& hit = r.result.at("problems")[0];
    CHECK(hit.at("kind") == "obstacle");
    CHECK(hit.at("what") == "fence");
    CHECK(hit.at("part") == "post");
    CHECK(hit.at("time").get<double>() == Approx(0.92).margin(0.1)); // 4.9 - 0.3 m at 5 m/s
}

TEST_CASE("a terrain height image's bump under the path is reported", "[api][camera][route][parts]") {
    Rig rig("bump");
    constexpr std::uint32_t side = 64;
    // A 9 m hill at the middle of a 200 m field (0.9 of a 10 m range), falling to nothing 40 m out.
    testsupport::writeHeightPng16(rig.folder / "art/out/bump.png", side, side, [](std::uint32_t x, std::uint32_t y) {
        const double u = (static_cast<double>(x) / (side - 1) - 0.5) * 200.0, v = (static_cast<double>(y) / (side - 1) - 0.5) * 200.0;
        return 0.9 * std::exp(-(u * u + v * v) / (2.0 * 20.0 * 20.0));
    });
    const json terrain{{"name", "ground"}, {"kind", "terrain"},
                       {"terrain", {{"chunkSize", 50.0}, {"resolution", 8}, {"lodLevels", 1}}},
                       {"world", {{"name", "bump"}, {"seed", 1u}, {"size", {200.0, 200.0}}, {"baseHeight", 0.0},
                                  {"layers", json::array()}, {"features", json::array()},
                                  {"heightImage", "art/out/bump.png"}, {"imageHeight", 10.0}, {"imageBlend", 1.0}}}};
    const auto patched = rig.call("document.patch", json{{"document", "scene"},
                                                         {"patch", json::array({json{{"op", "add"}, {"path", "/nodes/-"}, {"value", terrain}}})}});
    INFO(code(patched));
    REQUIRE(patched.success);
    rig.settle();
    // Along x at z = 0, 3 m up: level ground is 3 m below the eye, the hill's middle is 6 m above it.
    REQUIRE(rig.run({-60.0f, 3.0f, 0.0f}, {60.0f, 3.0f, 0.0f}).success);
    const auto r = rig.call("camera.check_route", json{});
    REQUIRE(r.success);
    INFO(r.result.dump(1));
    CHECK(r.result.at("clear") == false);
    const json& first = r.result.at("problems")[0];
    CHECK(first.at("kind") == "ground");
    CHECK(first.at("what") == "ground");
    // Contact begins where the hill's height reaches 2.7 m (x about -29), 31 m into the run at 5 m/s.
    CHECK(first.at("time").get<double>() == Approx(6.2).margin(1.0));
    CHECK(r.result.at("minGround").at("eyeHeight").get<double>() < -4.0);
}

TEST_CASE("five thousand scatter instances are checked in a fraction of a second, and the one in the way is found",
          "[api][camera][route][parts]") {
    Rig rig("scatter");
    std::array<testsupport::GlbMesh, 1> rock = {part("body", {-0.5f, 0.0f, -0.5f}, {0.5f, 1.0f, 0.5f})};
    fs::copy_file(testsupport::writeMeshesGlb("routeparts_rock", rock), rig.folder / "assets/models/rock.glb",
                  fs::copy_options::overwrite_existing);
    json points = json::array();
    for (int i = 0; i < 100; ++i) {
        for (int j = 0; j < 50; ++j) {
            // A grid every 4 m in x and z: rows at z = 4 j; the lane at z = 2 between rows 0 and 1 is open.
            points.push_back(json::array({4.0 * i, 0.0, 4.0 * j, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0, 1.0}));
        }
    }
    points.push_back(json::array({50.0, 0.0, 2.0, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0, 1.0})); // the one on the lane
    REQUIRE(points.size() == 5001);
    std::ofstream(rig.folder / "art/out/rock.points.json")
        << json{{"points", points}, {"instance", "rock"}, {"units", "metres"}, {"upAxis", "Y"}}.dump();
    const auto made = rig.call("scene.create_node", json{{"name", "rocks"}, {"kind", "scatter"},
                                                         {"asset", "asset://project/models/rock.glb"},
                                                         {"points", "art/out/rock.points.json"}});
    INFO(code(made));
    REQUIRE(made.success);
    rig.settle();
    // 300 m along the open lane at z = 2, 0.5 m up: 60 s at 5 m/s, about 1,500 time samples, 3,000 tested points.
    REQUIRE(rig.run({-10.0f, 0.5f, 2.0f}, {290.0f, 0.5f, 2.0f}).success);
    const auto t0 = std::chrono::steady_clock::now();
    const auto r = rig.call("camera.check_route", json{});
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE(r.success);
    INFO(r.result.dump(1));
    WARN("check_route over 5,001 instances, a 60 s route: " << seconds << " s");
    CHECK(r.result.at("tested").at("obstacles").get<int>() == 5001);
    // Only the rock on the lane is touched. The eye goes in at its near face and out at its far one (a surface is tested,
    // not the solid between), so it may be listed as two spans of one instance.
    REQUIRE(r.result.at("problemCount").get<int>() >= 1);
    for (const json& p : r.result.at("problems")) {
        CHECK(p.at("what") == "rocks");
        CHECK(p.at("instance") == 5000);
    }
    CHECK(r.result.at("problems")[0].at("time").get<double>() == Approx(11.85).margin(0.2)); // the face is at x = 49.5: 0.3 m short of it is 59.2 m in
    CHECK(seconds < 3.0);
    const auto again = rig.call("camera.check_route", json{});
    CHECK(again.result == r.result);
}

namespace {

// A skinned tree in one primitive: a trunk on joint 0 and a limb on joint 1. As one box it is 8.8 x 6 x 0.8, so the
// whole space under the limb is "inside" it.
testsupport::GlbMesh skinnedTree(const std::string& node) {
    testsupport::GlbMesh m;
    m.node = node;
    m.material = node;
    m.color = {0.4f, 0.3f, 0.2f};
    m.skinned = true;
    m.jointNames = {"trunk", "limb"};
    testsupport::appendBox(m, {-0.4f, 0.0f, -0.4f}, {0.4f, 6.0f, 0.4f});
    const std::size_t trunkVerts = m.positions.size();
    testsupport::appendBox(m, {0.0f, 4.0f, -0.2f}, {8.0f, 4.4f, 0.2f});
    for (std::size_t v = 0; v < m.positions.size(); ++v) {
        m.vertexJoint.push_back(v < trunkVerts ? 0 : 1);
    }
    return m;
}

} // namespace

TEST_CASE("a skinned tree is tested by its triangles: the space under a limb is free, and a limb in the way is named",
          "[api][camera][route][parts][skinned]") {
    Rig rig("skinned");
    const std::array<testsupport::GlbMesh, 1> tree = {skinnedTree("oak")};
    rig.addModel("oak", "skinned_oak", tree);
    // Along z at x = 4, under the limb (its underside is 4.0 m up; the eye is 1.7 m up).
    REQUIRE(rig.run({4.0f, 1.7f, -10.0f}, {4.0f, 1.7f, 10.0f}).success);
    const auto under = rig.call("camera.check_route", json{});
    REQUIRE(under.success);
    INFO(under.result.dump(1));
    CHECK(under.result.at("clear") == true);
    REQUIRE(under.result.at("minHeadroom").is_object());
    CHECK(under.result.at("minHeadroom").at("headroom").get<double>() == Approx(2.3).margin(0.05));
    CHECK(under.result.at("minHeadroom").at("part") == "limb");
    // Through the limb: refused, and the limb is named.
    REQUIRE(rig.run({4.0f, 4.2f, -10.0f}, {4.0f, 4.2f, 10.0f}).success);
    const auto through = rig.call("camera.check_route", json{});
    REQUIRE(through.success);
    INFO(through.result.dump(1));
    CHECK(through.result.at("clear") == false);
    REQUIRE(through.result.at("problemCount").get<int>() >= 1);
    CHECK(through.result.at("problems")[0].at("what") == "oak");
    CHECK(through.result.at("problems")[0].at("part") == "limb");
    // Into the trunk: the trunk is named, not the limb.
    REQUIRE(rig.run({-6.0f, 1.7f, 0.0f}, {0.0f, 1.7f, 0.0f}).success);
    const auto trunk = rig.call("camera.check_route", json{});
    REQUIRE(trunk.success);
    REQUIRE(trunk.result.at("problemCount").get<int>() >= 1);
    CHECK(trunk.result.at("problems")[0].at("part") == "trunk");
}

TEST_CASE("a hero tree's limbs block grows its limbs by how far they can bend", "[api][camera][route][parts][skinned]") {
    Rig rig("skinned_limbs");
    const std::array<testsupport::GlbMesh, 1> tree = {skinnedTree("oak")};
    fs::copy_file(testsupport::writeMeshesGlb("routeparts_limbs", tree), rig.folder / "assets/models/limbs.glb",
                  fs::copy_options::overwrite_existing);
    const json node{{"name", "oak"}, {"kind", "gltf"}, {"asset", "asset://project/models/limbs.glb"},
                    {"limbs", {{"strength", 1.0}, {"maxBend", 20.0}}}};
    const auto made = rig.call("document.patch", json{{"document", "scene"},
                                                      {"patch", json::array({json{{"op", "add"}, {"path", "/nodes/-"}, {"value", node}}})}});
    INFO(code(made));
    REQUIRE(made.success);
    rig.settle();
    // The same path as above: 2.3 m under the limb at rest. A 20 degree bend moves the limb's far end about 3 m, so the
    // path may be inside it when the tree sways: it is reported, and it names the limb.
    REQUIRE(rig.run({7.0f, 1.7f, -10.0f}, {7.0f, 1.7f, 10.0f}).success);
    const auto r = rig.call("camera.check_route", json{});
    REQUIRE(r.success);
    INFO(r.result.dump(1));
    CHECK(r.result.at("clear") == false);
    bool limb = false;
    for (const json& p : r.result.at("problems")) {
        limb = limb || p.at("part") == "limb";
    }
    CHECK(limb);
    // At rest (no limbs block) the same path is clear: the allowance is what changed it.
    Rig still("skinned_still");
    still.addModel("oak", "still_oak", tree);
    REQUIRE(still.run({7.0f, 1.7f, -10.0f}, {7.0f, 1.7f, 10.0f}).success);
    const auto rest = still.call("camera.check_route", json{});
    REQUIRE(rest.success);
    CHECK(rest.result.at("clear") == true);
    // The trunk's foot does not move, so a path along the ground beside it stays clear.
    REQUIRE(rig.run({-3.0f, 1.7f, -10.0f}, {-3.0f, 1.7f, 10.0f}).success);
    const auto beside = rig.call("camera.check_route", json{});
    REQUIRE(beside.success);
    CHECK(beside.result.at("clear") == true);
}

namespace {

// A sheet 4 m wide standing 1.2 m to 2.2 m up in the plane z = 0. Its second shape swings the free edge (x = 4) about
// 2.6 m towards +z at the height of the eye.
testsupport::MorphSheet flag() {
    testsupport::MorphSheet s;
    s.width = 4.0f;
    s.depth = 1.5f;
    s.translation = {0.0f, 1.2f, 0.0f};
    return s;
}

void addSheet(Rig& rig, const testsupport::MorphSheet& sheet, const json& more = json::object()) {
    testsupport::writeMorphGlb(rig.folder / "assets/models/sheet.glb", sheet);
    json node{{"name", "flag"}, {"kind", "gltf"}, {"asset", "asset://project/models/sheet.glb"}};
    node.update(more);
    const auto made = rig.call("document.patch", json{{"document", "scene"},
                                                      {"patch", json::array({json{{"op", "add"}, {"path", "/nodes/-"}, {"value", node}}})}});
    INFO(code(made));
    REQUIRE(made.success);
    rig.settle();
}

json along(Rig& rig, glm::vec3 a, glm::vec3 b) {
    REQUIRE(rig.run(a, b).success);
    const auto r = rig.call("camera.check_route", json{});
    REQUIRE(r.success);
    return r.result;
}

} // namespace

TEST_CASE("a shape a clip plays is allowed for: a path the sheet swings into is reported, one past its reach is clear",
          "[api][camera][route][parts][morph]") {
    Rig rig("morph_clip");
    addSheet(rig, flag());
    const json hit = along(rig, {-4.0f, 1.7f, 2.4f}, {8.0f, 1.7f, 2.4f});
    INFO(hit.dump(1));
    CHECK(hit.at("clear") == false);
    REQUIRE(hit.at("problemCount").get<int>() >= 1);
    CHECK(hit.at("problems")[0].at("what") == "flag");
    CHECK(along(rig, {-4.0f, 1.7f, 6.0f}, {8.0f, 1.7f, 6.0f}).at("clear") == true);
    // The same sheet with no shapes: the first path is clear, so the allowance is what changed it.
    Rig plain("morph_none");
    testsupport::MorphSheet still = flag();
    still.noTargets = true;
    addSheet(plain, still);
    CHECK(along(plain, {-4.0f, 1.7f, 2.4f}, {8.0f, 1.7f, 2.4f}).at("clear") == true);
}

TEST_CASE("a model is tested in the shape its default weights give it", "[api][camera][route][parts][morph]") {
    Rig rig("morph_default");
    testsupport::MorphSheet sheet = flag();
    sheet.clip = false;
    sheet.nodeDefaults = {0.0f, 1.0f};
    addSheet(rig, sheet);
    // Across the plane of the free edge, 0.1 m inside it: at z = 0 there is nothing there, at z = 2.6 there is.
    CHECK(along(rig, {3.9f, 1.7f, 1.2f}, {3.9f, 1.7f, -4.0f}).at("clear") == true);
    CHECK(along(rig, {3.9f, 1.7f, 6.0f}, {3.9f, 1.7f, 1.2f}).at("clear") == false);
}

TEST_CASE("a shape the scene sets by name is allowed for from nought to one", "[api][camera][route][parts][morph]") {
    testsupport::MorphSheet sheet = flag();
    sheet.clip = false;
    Rig rig("morph_set");
    addSheet(rig, sheet, json{{"morph", {{"Billow", 0.0}}}});
    const json r = along(rig, {-4.0f, 1.7f, 2.4f}, {8.0f, 1.7f, 2.4f});
    INFO(r.dump(1));
    CHECK(r.at("clear") == false);
    Rig unset("morph_unset"); // nothing can change this one's shape
    addSheet(unset, sheet);
    CHECK(along(unset, {-4.0f, 1.7f, 2.4f}, {8.0f, 1.7f, 2.4f}).at("clear") == true);
}

TEST_CASE("a mesh its file's animation moves and bends is boxed in every shape it takes",
          "[api][camera][route][parts][morph]") {
    Rig rig("morph_moving");
    testsupport::MorphSheet sheet = flag();
    sheet.moveNode = true;
    addSheet(rig, sheet);
    CHECK(along(rig, {-4.0f, 1.7f, 2.4f}, {8.0f, 1.7f, 2.4f}).at("clear") == false);
    CHECK(along(rig, {-4.0f, 1.7f, 8.0f}, {8.0f, 1.7f, 8.0f}).at("clear") == true);
}

TEST_CASE("a part that rises is reported at the height it rises to", "[api][camera][route][parts][morph]") {
    Rig rig("morph_rise");
    testsupport::MorphSheet sheet;
    sheet.width = 4.0f;
    sheet.targets = 1;
    sheet.liftFoot = true; // the bottom row goes from 0 to 4 m; the rest of the sheet, up to 1 m, stands still
    sheet.depth = 4.0f;
    sheet.keys = {{0.0f}, {1.0f}, {0.0f}};
    addSheet(rig, sheet);
    const json r = along(rig, {2.0f, 3.6f, -6.0f}, {2.0f, 3.6f, 6.0f});
    INFO(r.dump(1));
    CHECK(r.at("clear") == false);
    CHECK(along(rig, {2.0f, 9.0f, -6.0f}, {2.0f, 9.0f, 6.0f}).at("clear") == true);
}
