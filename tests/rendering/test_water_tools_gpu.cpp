// scene.create_water on pixels (ADR-3171): water appears where the tool put it and nowhere else.
//
// The ground is a generated model: a bed at y = -1 with four banks around a 12 x 8 m hollow, their tops at y = 0. A pond
// of 10 x 6 m is laid in the hollow at y = -0.3. The scene is made and saved through the tools, then drawn by the
// renderer in three states:
//   * no water: the bed shows in the hollow;
//   * the pond: the middle of the hollow changes colour (it is water), the corners of the hollow outside the ellipse
//     do not (the sheet's outline is its extent), and neither does the bank top (the ground over the level hides it);
//   * the surface moved below the bed with scene.set_water: the water is gone again (the level means what it says).
// With AVGEN_WATER_DUMP set, each frame is written there as a PNG.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"
#include "support/water_bench.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <unistd.h>

using namespace avgen;
using namespace avgen::testsupport;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kW = 640;
constexpr std::uint32_t kH = 360;
constexpr glm::vec3 kEye{0.0f, 13.0f, 11.0f};
constexpr glm::vec3 kAt{0.0f, -0.5f, 0.0f};

fs::path groundGlb() {
    std::array<GlbMesh, 2> meshes;
    meshes[0].node = "bed";
    meshes[0].material = "Bed";
    meshes[0].color = {0.35f, 0.24f, 0.13f}; // mud
    meshes[0].roughness = 0.9f;
    appendPlane(meshes[0], {-40.0f, -40.0f}, {40.0f, 40.0f}, -1.0f);
    meshes[1].node = "banks";
    meshes[1].material = "Bank";
    meshes[1].color = {0.18f, 0.42f, 0.12f}; // grass
    meshes[1].roughness = 0.9f;
    appendBox(meshes[1], {-40.0f, -1.0f, -40.0f}, {-6.0f, 0.0f, 40.0f});
    appendBox(meshes[1], {6.0f, -1.0f, -40.0f}, {40.0f, 0.0f, 40.0f});
    appendBox(meshes[1], {-6.0f, -1.0f, 4.0f}, {6.0f, 0.0f, 40.0f});
    appendBox(meshes[1], {-6.0f, -1.0f, -40.0f}, {6.0f, 0.0f, -4.0f});
    return writeMeshesGlb("water_tools_ground", meshes);
}

struct Rgb {
    double r = 0, g = 0, b = 0;
};

double distance(const Rgb& a, const Rgb& b) { return std::abs(a.r - b.r) + std::abs(a.g - b.g) + std::abs(a.b - b.b); }

glm::vec2 project(const scene::Scene& s, glm::vec3 p) {
    const glm::vec4 clip = s.camera.projection(static_cast<float>(kW) / static_cast<float>(kH)) * s.camera.view() * glm::vec4(p, 1.0f);
    const glm::vec2 ndc = glm::vec2(clip) / clip.w;
    return {(ndc.x * 0.5f + 0.5f) * static_cast<float>(kW), (0.5f - ndc.y * 0.5f) * static_cast<float>(kH)};
}

// The mean over a small square of pixels around a world point.
Rgb around(const gpu::ImageF& img, const scene::Scene& s, glm::vec3 world, int half = 5) {
    const glm::vec2 c = project(s, world);
    Rgb out;
    int n = 0;
    for (int y = static_cast<int>(c.y) - half; y <= static_cast<int>(c.y) + half; ++y) {
        for (int x = static_cast<int>(c.x) - half; x <= static_cast<int>(c.x) + half; ++x) {
            if (x < 0 || y < 0 || x >= static_cast<int>(img.width) || y >= static_cast<int>(img.height)) {
                continue;
            }
            const float* p = img.pixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
            out.r += p[0];
            out.g += p[1];
            out.b += p[2];
            ++n;
        }
    }
    REQUIRE(n > 0);
    out.r /= n;
    out.g /= n;
    out.b /= n;
    return out;
}

} // namespace

TEST_CASE("water made by scene.create_water is drawn inside its outline, over the ground below its level, and nowhere else",
          "[gpu][renderer][water][water-tools]") {
    const fs::path root = fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_wtg_" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "work");
    app::Engine toolEngine{app::EngineMode::Offline};
    api::LocalHost host{toolEngine};
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.permissions.writeRoots = {root / "work"};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    auto& session = **made;
    session.pump();
    const auto created = session.call("project.create", json{{"path", "pondscene/"}, {"scene", "empty"}});
    REQUIRE(created.success);
    const fs::path folder = fs::path(created.result.at("folder").get<std::string>());
    const fs::path sceneFile = folder / "pondscene.scene.json";
    fs::create_directories(folder / "assets/models");
    fs::copy_file(groundGlb(), folder / "assets/models/ground.glb", fs::copy_options::overwrite_existing);
    REQUIRE(session.call("scene.create_node", json{{"name", "ground"}, {"asset", "asset://project/models/ground.glb"}}).success);
    // A sun, so the ground and the water have something to be lit by.
    const auto sun = session.call("document.patch",
                                  json{{"document", "scene"}, {"patch", json::array({json{{"op", "add"}, {"path", "/lights"},
                                                                    {"value", json::array({json{{"name", "sun"}, {"type", "directional"},
                                                                               {"direction", {0.3, -0.8, -0.5}},
                                                                               {"color", {1.0, 0.95, 0.85}}, {"intensity", 3.0}}})}}})}});
    INFO((sun.error ? sun.error->message : std::string()));
    REQUIRE(sun.success);
    REQUIRE(session.call("project.save", json::object()).success);
    REQUIRE(fs::exists(sceneFile));

    WaterBench bench = WaterBench::make(kW, kH, sceneFile);
    WaterBench::Arm live = bench.arm();
    const auto draw = [&]() {
        REQUIRE(bench.engine->loadComposition(sceneFile).has_value());
        bench.aim(kEye, kAt);
        bench.hold(4.0);
        return bench.render(live);
    };
    const gpu::ImageF dry = draw();
    REQUIRE(bench.scene().waters.empty());
    dumpWater(dry, "tools-1-no-water");

    const auto pond = session.call("scene.create_water", json{{"name", "pond"},
                                                              {"ellipse", {{"center", {0.0, 0.0}}, {"size", {10.0, 6.0}}}},
                                                              {"level", -0.3},
                                                              {"water", {{"shallowColor", {0.02, 0.10, 0.30}}, {"deepColor", {0.005, 0.03, 0.15}},
                                                                         {"clarity", 0.25}}}});
    REQUIRE(pond.success);
    REQUIRE(session.call("project.save", json::object()).success);
    const gpu::ImageF wet = draw();
    REQUIRE(bench.scene().waters.size() == 1);
    dumpWater(wet, "tools-2-pond");
    const scene::Scene& s = bench.scene();

    const glm::vec3 middle{0.0f, -0.3f, 0.0f};    // inside the ellipse
    const glm::vec3 corner{5.4f, -0.8f, 3.4f};    // in the hollow, outside the ellipse: the bed
    const glm::vec3 bankTop{9.0f, 0.0f, 0.0f};    // on the bank, away from the pond
    const glm::vec3 beyond{-5.4f, -0.8f, -3.4f};  // the other corner of the hollow: the bed, outside the outline
    INFO("middle " << distance(around(wet, s, middle), around(dry, s, middle)) << ", corner "
                   << distance(around(wet, s, corner), around(dry, s, corner)) << ", bank "
                   << distance(around(wet, s, bankTop), around(dry, s, bankTop)) << ", beyond "
                   << distance(around(wet, s, beyond), around(dry, s, beyond)));
    CHECK(distance(around(wet, s, middle), around(dry, s, middle)) > 0.15);        // water is there
    CHECK(distance(around(wet, s, corner), around(dry, s, corner)) < 0.02);        // and not outside the outline
    CHECK(distance(around(wet, s, bankTop), around(dry, s, bankTop)) < 0.02);      // nor on the bank
    CHECK(distance(around(wet, s, beyond), around(dry, s, beyond)) < 0.02);

    // The level means what it says: below the bed there is nothing to see.
    REQUIRE(session.call("scene.set_water", json{{"name", "pond"}, {"level", -1.6}}).success);
    REQUIRE(session.call("project.save", json::object()).success);
    const gpu::ImageF sunk = draw();
    dumpWater(sunk, "tools-3-sunk");
    CHECK(distance(around(sunk, s, middle), around(dry, s, middle)) < 0.02);

    session.pump();
    fs::remove_all(root);
}
