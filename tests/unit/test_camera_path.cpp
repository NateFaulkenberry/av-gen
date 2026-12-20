// camera.set_path's maths: control points in, keys out. Nothing here touches an engine.

#include "scene/camera_path.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <vector>

using namespace avgen::scene::camerapath;
using Catch::Approx;

namespace {

PathPoint at(float x, float y, float z) {
    PathPoint p;
    p.position = {x, y, z};
    return p;
}

Path build(std::vector<PathPoint> pts, PathSettings s = {}) {
    auto r = buildPath(pts, s);
    INFO(r.error);
    REQUIRE(r.path.has_value());
    return *r.path;
}

// Speed between two keys, metres per second.
double speedBetween(const PathKey& a, const PathKey& b) {
    return glm::length(b.position - a.position) / (b.time - a.time);
}

} // namespace

TEST_CASE("a straight path at a speed takes length over speed, passes through its points and looks ahead along it",
          "[camera][path]") {
    PathSettings s;
    s.speed = 10.0;
    s.lookAheadMetres = 8.0;
    const Path p = build({at(0, 2, 0), at(100, 2, 0)}, s);
    CHECK(p.endTime == Approx(10.0).margin(1e-6));
    CHECK(p.lengthMetres == Approx(100.0).margin(1e-3));
    const PathKey mid = sampleKeys(p, 5.0);
    CHECK(mid.position.x == Approx(50.0).margin(1e-2));
    CHECK(mid.position.y == Approx(2.0).margin(1e-4));
    CHECK(mid.target.x == Approx(58.0).margin(1e-2)); // looks 8 m down the road
    const PathKey end = sampleKeys(p, 10.0);
    CHECK(end.position.x == Approx(100.0).margin(1e-3));
    CHECK(end.target.x == Approx(108.0).margin(1e-2)); // past the end, along the last tangent
}

TEST_CASE("a curved path is flown at constant speed and its direction changes smoothly", "[camera][path]") {
    PathSettings s;
    s.speed = 6.0;
    const Path p = build({at(0, 1, 0), at(40, 1, 10), at(80, 3, 40), at(90, 3, 90), at(60, 2, 130)}, s);
    for (std::size_t i = 1; i < p.keys.size(); ++i) {
        const double v = speedBetween(p.keys[i - 1], p.keys[i]);
        CHECK(v == Approx(6.0).epsilon(0.04)); // chords of a curve, so a little under the arc speed
    }
    // No kink: the direction between consecutive key pairs turns by a few degrees at most.
    for (std::size_t i = 2; i < p.keys.size(); ++i) {
        const glm::vec3 d0 = glm::normalize(p.keys[i - 1].position - p.keys[i - 2].position);
        const glm::vec3 d1 = glm::normalize(p.keys[i].position - p.keys[i - 1].position);
        CHECK(glm::dot(d0, d1) > std::cos(glm::radians(6.0f)));
    }
    // It goes through every control point.
    const glm::vec3 pts[] = {{0, 1, 0}, {40, 1, 10}, {80, 3, 40}, {90, 3, 90}, {60, 2, 130}};
    for (std::size_t i = 0; i < p.stops.size(); ++i) {
        const PathKey k = sampleKeys(p, p.stops[i].arrive);
        CHECK(glm::length(k.position - pts[i]) < 0.1f);
    }
}

TEST_CASE("times on points pin the arrival; points between pins are spread by distance", "[camera][path]") {
    PathPoint a = at(0, 0, 0);
    a.time = 2.0;
    PathPoint c = at(60, 0, 0);
    PathPoint d = at(100, 0, 0);
    d.time = 12.0;
    const Path p = build({a, c, d});
    CHECK(p.stops[0].arrive == Approx(2.0));
    CHECK(p.stops[2].arrive == Approx(12.0));
    // 60 of 100 metres in 10 s from t=2: the middle point is reached at t=8.
    CHECK(p.stops[1].arrive == Approx(8.0).margin(0.02));
    CHECK(sampleKeys(p, 8.0).position.x == Approx(60.0).margin(0.2));
}

TEST_CASE("a hold stands still, looking the same way, then goes on", "[camera][path]") {
    PathSettings s;
    s.speed = 10.0;
    PathPoint mid = at(50, 1, 0);
    mid.hold = 3.0;
    const Path p = build({at(0, 1, 0), mid, at(100, 1, 40)}, s);
    CHECK(p.stops[1].depart - p.stops[1].arrive == Approx(3.0));
    const PathKey a = sampleKeys(p, p.stops[1].arrive);
    const PathKey b = sampleKeys(p, p.stops[1].arrive + 1.5);
    const PathKey c = sampleKeys(p, p.stops[1].depart);
    CHECK(glm::length(a.position - b.position) < 1e-4f);
    CHECK(glm::length(b.position - c.position) < 1e-4f);
    CHECK(glm::length(a.target - c.target) < 1e-3f);
    // Total time is the travel plus the hold.
    const double travel = p.lengthMetres / 10.0;
    CHECK(p.endTime == Approx(travel + 3.0).margin(0.02));
}

TEST_CASE("ease ramps the speed from rest to the cruise and back", "[camera][path]") {
    PathSettings s;
    s.speed = 8.0;
    s.ease = Ease::InOut;
    s.easeSeconds = 2.0;
    PathPoint end = at(200, 0, 0);
    end.time = 30.0;
    const Path p = build({at(0, 0, 0), end}, s);
    CHECK(p.endTime == Approx(30.0));
    CHECK(speedBetween(p.keys[0], p.keys[1]) < 0.2 * 8.0);
    const double cruise = speedBetween(sampleKeys(p, 14.9), sampleKeys(p, 15.1));
    CHECK(cruise > speedBetween(p.keys[0], p.keys[1]) * 5.0);
    CHECK(speedBetween(p.keys[p.keys.size() - 2], p.keys.back()) < 0.2 * cruise);
    // Speed never jumps: a 2 s ramp changes it by a tenth of the cruise per 0.2 s key, and no more.
    for (std::size_t i = 2; i < p.keys.size(); ++i) {
        const double dv = std::abs(speedBetween(p.keys[i - 1], p.keys[i]) - speedBetween(p.keys[i - 2], p.keys[i - 1]));
        CHECK(dv < 0.12 * cruise);
    }
    CHECK(sampleKeys(p, 30.0).position.x == Approx(200.0).margin(1e-2));
}

TEST_CASE("the camera looks where it travels, and a lookAt on a point turns it to that", "[camera][path]") {
    PathSettings s;
    s.speed = 5.0;
    s.lookAheadMetres = 1.0;
    const Path along = build({at(0, 0, 0), at(30, 0, 0), at(60, 0, 20), at(60, 0, 60)}, s);
    for (std::size_t i = 1; i < along.keys.size(); ++i) {
        const glm::vec3 travel = glm::normalize(along.keys[i].position - along.keys[i - 1].position);
        const glm::vec3 look = glm::normalize(along.keys[i].target - along.keys[i].position);
        CHECK(glm::dot(travel, look) > 0.98f);
    }
    PathPoint mid = at(30, 0, 0);
    mid.lookAt = glm::vec3(30, 20, 40);
    const Path aimed = build({at(0, 0, 0), mid, at(60, 0, 0)}, s);
    const PathKey k = sampleKeys(aimed, aimed.stops[1].arrive);
    CHECK(glm::length(k.target - glm::vec3(30, 20, 40)) < 1e-3f);
}

TEST_CASE("bad input is refused with the field named", "[camera][path]") {
    std::vector<PathPoint> one{at(0, 0, 0)};
    CHECK_FALSE(buildPath(one, {}).path.has_value());
    PathPoint a = at(0, 0, 0);
    a.time = 5.0;
    PathPoint b = at(10, 0, 0);
    b.time = 3.0;
    const auto r = buildPath(std::vector<PathPoint>{a, b}, {});
    CHECK_FALSE(r.path.has_value());
    CHECK_FALSE(r.error.empty());
    CHECK(r.field.find("points") != std::string::npos);
    PathSettings s;
    s.ease = Ease::In;
    PathPoint mid = at(5, 0, 0);
    mid.time = 4.0;
    PathPoint end = at(10, 0, 0);
    end.time = 9.0;
    CHECK_FALSE(buildPath(std::vector<PathPoint>{at(0, 0, 0), mid, end}, s).path.has_value()); // a pin inside an eased run
}

TEST_CASE("the same points give the same keys", "[camera][path]") {
    PathSettings s;
    s.ease = Ease::InOut;
    const std::vector<PathPoint> pts{at(0, 1, 0), at(40, 1, 10), at(80, 3, 40), at(90, 3, 90)};
    const Path a = build(pts, s);
    const Path b = build(pts, s);
    REQUIRE(a.keys.size() == b.keys.size());
    for (std::size_t i = 0; i < a.keys.size(); ++i) {
        CHECK(a.keys[i].time == b.keys[i].time);
        CHECK(a.keys[i].position == b.keys[i].position);
        CHECK(a.keys[i].target == b.keys[i].target);
    }
}
