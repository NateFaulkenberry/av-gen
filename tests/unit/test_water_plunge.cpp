// Where a falls lands (ADR-3199): found from the sheet's own triangles.

#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"
#include "scene/water_plunge.hpp"
#include "scene/water_sheet.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <vector>

using namespace avgen;
using Catch::Approx;

namespace {

scene::MeshData channel(std::vector<glm::vec3> line, float width) {
    std::vector<scene::WaterChannelPoint> points;
    for (const glm::vec3& p : line) {
        points.push_back({p, width});
    }
    auto made = scene::buildWaterChannel(points);
    REQUIRE(made.has_value());
    scene::MeshData m;
    for (std::size_t i = 0; i < made->positions.size(); ++i) {
        m.vertices.push_back({made->positions[i], made->normals[i], made->uvs[i]});
    }
    m.indices = made->indices;
    return m;
}

// A curtain standing at z = 0, two metres wide from y = `bottom` to y = `top`, its water running toward +Z.
scene::MeshData curtain(float bottom, float top) {
    scene::MeshData m;
    const glm::vec3 lane(0.0f, 1.0f, 1.0f);
    for (const glm::vec3 p : {glm::vec3(-1, top, 0), glm::vec3(1, top, 0), glm::vec3(-1, bottom, 0), glm::vec3(1, bottom, 0)}) {
        m.vertices.push_back({p, lane, {0.0f, 0.0f}});
    }
    m.indices = {0, 2, 1, 1, 2, 3};
    return m;
}

void addWater(scene::Scene& s, const char* name, scene::MeshData mesh, float splash) {
    scene::Entity& e = s.addEntity(name, s.addMesh(std::move(mesh)));
    e.style = scene::MeshStyle::Water;
    e.material.program = name;
    scene::WaterSettings w;
    w.splash = splash;
    w.foamColor = {0.1f, 0.6f, 0.3f};
    s.waters.push_back({name, w, 1.0f});
}

} // namespace

TEST_CASE("a stepped stream has a foot where its step lands", "[scene][water][plunge]") {
    const auto mesh = channel({{0, 1, -10}, {0, 1, -2}, {0, 0, -1.5f}, {0, 0, 8}}, 3.0f);
    const auto feet = scene::findWaterPlunges(mesh, glm::mat4(1.0f));
    REQUIRE(feet.size() == 1);
    CHECK(feet[0].center.x == Approx(0.0f).margin(0.05f));
    CHECK(feet[0].center.z == Approx(-1.55f).margin(0.2f));
    CHECK(feet[0].center.y == Approx(0.0f).margin(0.1f));
    CHECK(feet[0].outward.y == Approx(1.0f).margin(0.01f)); // downstream, +z
    CHECK(feet[0].halfWidth == Approx(1.5f).margin(0.1f));
    CHECK(feet[0].drop > 0.75f);
    CHECK(feet[0].drop <= 1.001f);
}

TEST_CASE("two steps have two feet, the taller first, and they turn and move with the sheet", "[scene][water][plunge]") {
    const auto mesh = channel({{0, 2, -10}, {0, 2, -4}, {0, 1.5f, -3.7f}, {0, 1.5f, 2}, {0, 0, 2.8f}, {0, 0, 9}}, 2.0f);
    const glm::mat4 place = glm::rotate(glm::translate(glm::mat4(1.0f), {10.0f, 5.0f, 0.0f}), 1.5707964f, {0.0f, 1.0f, 0.0f});
    const auto feet = scene::findWaterPlunges(mesh, place);
    REQUIRE(feet.size() == 2);
    CHECK(feet[0].drop > feet[1].drop);
    CHECK(feet[0].center.y == Approx(5.0f).margin(0.15f));
    CHECK(feet[1].center.y == Approx(6.5f).margin(0.1f));
    CHECK(feet[0].outward.x == Approx(1.0f).margin(0.01f)); // +z turned a quarter about +y is +x
    CHECK(feet[0].center.x == Approx(12.7f).margin(0.3f));
}

TEST_CASE("level and gently sloping water has no foot", "[scene][water][plunge]") {
    CHECK(scene::findWaterPlunges(scene::makePlane(5.0f, 4), glm::mat4(1.0f)).empty());
    CHECK(scene::findWaterPlunges(channel({{0, 5, -10}, {0, 0, 0}}, 3.0f), glm::mat4(1.0f)).empty()); // about 27 degrees
    CHECK(scene::findWaterPlunges(curtain(0.0f, 0.1f), glm::mat4(1.0f)).empty()); // too low to splash
    CHECK(scene::findWaterPlunges(scene::MeshData{}, glm::mat4(1.0f)).empty());
}

TEST_CASE("a curtain that runs on under a pond splashes on the pond", "[scene][water][plunge]") {
    scene::Scene s;
    addWater(s, "falls", curtain(-0.5f, 2.5f), 1.0f);
    addWater(s, "pond", scene::makePlane(5.0f, 2), 0.0f);
    scene::WaterPlungeFinder finder;
    auto feet = finder.update(s);
    REQUIRE(feet.size() == 1);
    CHECK(feet[0].center.y == Approx(0.0f));
    CHECK(feet[0].drop == Approx(2.5f));
    CHECK(feet[0].amount == 1.0f);
    CHECK(feet[0].color.g == Approx(0.6f));

    // It follows an edit: the pond sinks out of the falls' way, then the splash goes.
    s.entities[1].transform.position.y = -3.0f;
    feet = finder.update(s);
    REQUIRE(feet.size() == 1);
    CHECK(feet[0].center.y == Approx(-0.5f));
    s.waters[0].settings.splash = 0.0f;
    CHECK(finder.update(s).empty());
}

TEST_CASE("the tallest falls win when there are more than can be drawn", "[scene][water][plunge]") {
    scene::Scene s;
    for (std::size_t i = 0; i < scene::kMaxWaterPlunges + 4; ++i) {
        addWater(s, "falls", curtain(0.0f, 1.0f + 0.1f * static_cast<float>(i)), 1.0f);
        s.entities.back().transform.position.x = 10.0f * static_cast<float>(i);
    }
    scene::WaterPlungeFinder finder;
    const auto feet = finder.update(s);
    REQUIRE(feet.size() == scene::kMaxWaterPlunges);
    CHECK(feet.front().drop == Approx(1.0f + 0.1f * static_cast<float>(scene::kMaxWaterPlunges + 3)));
    CHECK(std::is_sorted(feet.begin(), feet.end(), [](const auto& a, const auto& b) { return a.drop > b.drop; }));
}

TEST_CASE("a splash outside its range is refused", "[scene][water][plunge]") {
    scene::WaterSettings w;
    CHECK(w.validate().has_value());
    w.splash = 4.5f;
    CHECK_FALSE(w.validate().has_value());
    w.splash = -0.1f;
    CHECK_FALSE(w.validate().has_value());
}
