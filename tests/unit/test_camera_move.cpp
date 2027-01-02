// ADR-2770: a camera move that belongs to one render -- the pure evaluator, its JSON, and the engine that applies it
// frame by frame without touching the project.

#include "ai/transaction.hpp"
#include "app/engine.hpp"
#include "app/render_settings.hpp"
#include "scene/camera_move.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>

using namespace avgen;
using Catch::Matchers::WithinAbs;
using nlohmann::json;

namespace {

scene::CameraMove orbit(json extra = json::object()) {
    json j{{"type", "orbit"}, {"pivot", {0.0, 4.2, 0.0}}, {"distance", 12.0}, {"height", 2.0}};
    j.update(extra);
    auto m = scene::cameraMoveFromJson(j);
    REQUIRE(m.has_value());
    return *m;
}

// Where an orbit's eye is at `degrees` round, from the definition in the ADR (angle 0 on +Z, counter-clockwise).
glm::vec3 eyeAt(double degrees) {
    const double a = degrees * M_PI / 180.0;
    return {static_cast<float>(12.0 * std::sin(a)), 4.2f + 2.0f, static_cast<float>(12.0 * std::cos(a))};
}

} // namespace

TEST_CASE("an orbit move turns the whole sweep over the render's duration and always looks at the pivot",
          "[camera][move][adr2770]") {
    const scene::CameraMove m = orbit();
    // 20 s render, one lap: the eye is a quarter lap round every 5 s.
    for (const double t : {0.0, 5.0, 10.0, 15.0, 19.95}) {
        const scene::CameraPose pose = scene::evaluateCameraMove(m, t, 20.0);
        const glm::vec3 expected = eyeAt(360.0 * t / 20.0);
        INFO("t = " << t);
        CHECK_THAT(pose.position.x, WithinAbs(expected.x, 1e-4));
        CHECK_THAT(pose.position.y, WithinAbs(expected.y, 1e-4));
        CHECK_THAT(pose.position.z, WithinAbs(expected.z, 1e-4));
        CHECK(pose.target == glm::vec3(0.0f, 4.2f, 0.0f));
    }
    // The end is exclusive, so the last frame is just short of a lap and the loop is seamless.
    const scene::CameraPose last = scene::evaluateCameraMove(m, 20.0 - 1.0 / 30.0, 20.0);
    const scene::CameraPose first = scene::evaluateCameraMove(m, 0.0, 20.0);
    CHECK(glm::distance(last.position, first.position) < 0.5f);
    // Before the start and after the end hold the ends.
    CHECK(scene::evaluateCameraMove(m, -3.0, 20.0).position == first.position);
    CHECK_THAT(scene::evaluateCameraMove(m, 99.0, 20.0).position.z, WithinAbs(12.0, 1e-4));
}

TEST_CASE("an orbit takes its start angle, laps, degrees and direction", "[camera][move][adr2770]") {
    // clockwise from 90 degrees: a quarter of the way through a 4 s render of one lap is 0 degrees (on +Z)
    const scene::CameraMove cw = orbit({{"direction", "clockwise"}, {"startAngleDegrees", 90.0}});
    const scene::CameraPose p = scene::evaluateCameraMove(cw, 1.0, 4.0);
    CHECK_THAT(p.position.x, WithinAbs(0.0, 1e-4));
    CHECK_THAT(p.position.z, WithinAbs(12.0, 1e-4));
    // two laps: half way through is a full lap, back at the start
    const scene::CameraMove two = orbit({{"laps", 2.0}});
    CHECK_THAT(scene::evaluateCameraMove(two, 2.0, 4.0).position.z, WithinAbs(12.0, 1e-4));
    CHECK_THAT(scene::evaluateCameraMove(two, 1.0, 4.0).position.z, WithinAbs(-12.0, 1e-4));
    // a half orbit
    const scene::CameraMove half = orbit({{"degrees", 180.0}});
    CHECK_THAT(scene::evaluateCameraMove(half, 4.0, 4.0).position.z, WithinAbs(-12.0, 1e-4));
}

TEST_CASE("a path move holds its ends and goes through its keys, linear or smooth", "[camera][move][adr2770]") {
    json j{{"type", "path"},
           {"interpolation", "linear"},
           {"keys", json::array({{{"time", 1.0}, {"eye", {0, 0, 10}}, {"aim", {0, 0, 0}}, {"fovDegrees", 40}},
                                 {{"time", 3.0}, {"eye", {10, 0, 10}}, {"aim", {0, 0, 0}}, {"fovDegrees", 60}},
                                 {{"time", 5.0}, {"eye", {10, 10, 10}}, {"aim", {0, 5, 0}}}})}};
    auto m = scene::cameraMoveFromJson(j);
    REQUIRE(m.has_value());
    CHECK(scene::evaluateCameraMove(*m, 0.0, 6.0).position == glm::vec3(0, 0, 10)); // held before the first key
    CHECK(scene::evaluateCameraMove(*m, 9.0, 6.0).position == glm::vec3(10, 10, 10));
    const scene::CameraPose mid = scene::evaluateCameraMove(*m, 2.0, 6.0);
    CHECK_THAT(mid.position.x, WithinAbs(5.0, 1e-5));
    CHECK_THAT(mid.fovDegrees, WithinAbs(50.0, 1e-4));
    CHECK(scene::evaluateCameraMove(*m, 3.0, 6.0).position == glm::vec3(10, 0, 10)); // through the key
    j["interpolation"] = "smooth";
    auto smooth = scene::cameraMoveFromJson(j);
    REQUIRE(smooth.has_value());
    CHECK(scene::evaluateCameraMove(*smooth, 3.0, 6.0).position == glm::vec3(10, 0, 10)); // a spline passes its keys
    CHECK(glm::distance(scene::evaluateCameraMove(*smooth, 2.0, 6.0).position, mid.position) > 1e-3f); // and bends
}

TEST_CASE("a move is refused with the field named, and round-trips through its normalised JSON",
          "[camera][move][adr2770]") {
    for (const json& bad : {json{{"type", "spiral"}}, json{{"type", "orbit"}, {"distance", 5}},
                            json{{"type", "orbit"}, {"pivot", {0, 0, 0}}},
                            json{{"type", "orbit"}, {"pivot", {0, 0}}, {"distance", 5}},
                            json{{"type", "orbit"}, {"pivot", {0, 0, 0}}, {"distance", -1}},
                            json{{"type", "orbit"}, {"pivot", {0, 0, 0}}, {"distance", 5}, {"degrees", 90}, {"laps", 1}},
                            json{{"type", "orbit"}, {"pivot", {0, 0, 0}}, {"distance", 5}, {"direction", "sideways"}},
                            json{{"type", "path"}, {"keys", json::array()}},
                            json{{"type", "path"},
                                 {"keys", json::array({{{"time", 2}, {"eye", {0, 0, 1}}, {"aim", {0, 0, 0}}},
                                                       {{"time", 1}, {"eye", {0, 0, 2}}, {"aim", {0, 0, 0}}}})}}}) {
        INFO(bad.dump());
        CHECK_FALSE(scene::cameraMoveFromJson(bad).has_value());
    }
    const scene::CameraMove m = orbit({{"laps", 0.5}, {"direction", "cw"}, {"fovDegrees", 35.0}});
    const json normalised = scene::cameraMoveToJson(m);
    CHECK(normalised.at("degrees") == 180.0);
    CHECK(normalised.at("direction") == "clockwise");
    auto back = scene::cameraMoveFromJson(normalised);
    REQUIRE(back.has_value());
    CHECK(*back == m);
    CHECK(scene::cameraMoveToJson(*back) == normalised);

    json path{{"type", "path"},
              {"keys", json::array({{{"time", 0}, {"eye", {0, 0, 1}}, {"aim", {0, 0, 0}}},
                                    {{"time", 2}, {"eye", {1, 0, 1}}, {"aim", {0, 1, 0}}, {"fovDegrees", 30}}})}};
    auto p = scene::cameraMoveFromJson(path);
    REQUIRE(p.has_value());
    auto pBack = scene::cameraMoveFromJson(scene::cameraMoveToJson(*p));
    REQUIRE(pBack.has_value());
    CHECK(*pBack == *p);
}

TEST_CASE("an engine pinned to a move draws every frame through that frame's pose, and its parameters are untouched",
          "[camera][move][adr2770]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadComposition(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json")
                .has_value());
    const std::string documentBefore = ai::SnapshotStore::captureDocument(engine).dump();
    const std::uint64_t revisionBefore = engine.revisions().project;

    const scene::CameraMove m = orbit();
    REQUIRE(engine.pinCamera(app::RenderCamera::moving(m), 10.0, 20.0).has_value());
    // The range starts at 10 s: the frame at 10 s is angle 0, at 15 s a quarter lap, at 25 s three quarters.
    for (const auto& [time, degrees] : {std::pair{10.0, 0.0}, {15.0, 90.0}, {20.0, 180.0}, {25.0, 270.0}}) {
        FrameTime frame;
        frame.renderTime = time;
        frame.deltaTime = 0.0;
        engine.update(frame);
        const glm::vec3 expected = eyeAt(degrees);
        INFO("t = " << time);
        CHECK_THAT(engine.scene().camera.position.x, WithinAbs(expected.x, 1e-3));
        CHECK_THAT(engine.scene().camera.position.y, WithinAbs(expected.y, 1e-3));
        CHECK_THAT(engine.scene().camera.position.z, WithinAbs(expected.z, 1e-3));
        CHECK_THAT(engine.scene().camera.target.y, WithinAbs(4.2, 1e-4));
    }
    // Pinning something else lifts the move.
    REQUIRE(engine.pinCamera(app::RenderCamera{}).has_value());
    CHECK(engine.revisions().project == revisionBefore);
    CHECK(ai::SnapshotStore::captureDocument(engine).dump() == documentBefore); // byte-identical
}
