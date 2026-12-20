// camera.check_route's maths: boxes and a surface against a route, over a synthetic forest.

#include "scene/camera_route.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>

using namespace avgen::scene::route;
using Catch::Approx;

namespace {

Obstacle trunk(float x, float z, std::uint32_t group, std::uint32_t instance, float halfWidth = 0.3f) {
    Obstacle o;
    o.centre = {x, 5.0f, z};
    o.half = {halfWidth, 5.0f, halfWidth};
    o.group = group;
    o.instance = instance;
    return o;
}

// Rows of trunks every 4 m on a grid: x, z in [0, 396] -> 10,000 trunks.
ObstacleSet forest() {
    ObstacleSet set;
    set.groups = {"pines"};
    std::uint32_t n = 0;
    for (int i = 0; i < 100; ++i) {
        for (int j = 0; j < 100; ++j) {
            set.items.push_back(trunk(static_cast<float>(i) * 4.0f, static_cast<float>(j) * 4.0f, 0, n++));
        }
    }
    return set;
}

// A straight run at 10 m/s along +x at height 1.7, z fixed.
EyeFn run(float z, float x0 = -10.0f, float speed = 10.0f) {
    return [=](double t) { return glm::vec3(x0 + speed * static_cast<float>(t), 1.7f, z); };
}

} // namespace

TEST_CASE("distance to a box is signed and respects its rotation", "[camera][route]") {
    Obstacle o = trunk(0, 0, 0, 0, 1.0f);
    CHECK(distanceToBox(o, {3.0f, 5.0f, 0.0f}) == Approx(2.0f));
    CHECK(distanceToBox(o, {0.5f, 5.0f, 0.0f}) == Approx(-0.5f));
    // Turned 45 degrees about y: the corner now points along +x, sqrt(2) out.
    const float c = std::cos(0.785398f), s = std::sin(0.785398f);
    o.axes = glm::mat3(glm::vec3(c, 0, -s), glm::vec3(0, 1, 0), glm::vec3(s, 0, c));
    CHECK(distanceToBox(o, {3.0f, 5.0f, 0.0f}) == Approx(3.0f - std::sqrt(2.0f)).margin(1e-3));
}

TEST_CASE("a route threading between rows is clean and reports its minimum clearance", "[camera][route]") {
    const ObstacleSet set = forest();
    RouteOptions opt;
    opt.from = 0.0;
    opt.to = 30.0;
    opt.radius = 0.5f;
    // z = 2 runs midway between the rows at z = 0 and z = 4: 2 m to each trunk's centre, 1.7 m to its face.
    const Report r = checkRoute(set, {}, run(2.0f), opt);
    CHECK(r.problemCount == 0);
    CHECK(r.problems.empty());
    REQUIRE(r.minimum.found);
    CHECK(r.minimum.metres == Approx(1.7f).margin(0.01));
    CHECK(r.samples > 100);
}

TEST_CASE("a route through a trunk is reported at the time it gets there, and names it", "[camera][route]") {
    const ObstacleSet set = forest();
    RouteOptions opt;
    opt.from = 0.0;
    opt.to = 12.0;
    opt.radius = 0.5f;
    // z = 0 runs down the row of trunks at z = 0: the first is at x = 0, reached at t = 1 (x0 = -10, 10 m/s).
    const Report r = checkRoute(set, {}, run(0.0f), opt);
    REQUIRE(r.problemCount >= 1);
    const Problem& first = r.problems.front();
    CHECK(first.kind == ProblemKind::Obstacle);
    CHECK(first.group == 0);
    CHECK(first.instance == 0 * 100 + 0); // the trunk at x=0, z=0
    // Contact begins half a metre plus the 0.3 m half-width before the trunk's centre: x = -0.8 -> t = 0.92.
    CHECK(first.time == Approx(0.92).margin(0.03));
    CHECK(first.distance < 0.0f);
    CHECK(first.worstTime == Approx(1.0).margin(0.03));
    // One problem per trunk, in time order: x = 0, 4, 8 -> three inside 12 s... and the next starts at x=12 -> t=2.2.
    for (std::size_t i = 1; i < r.problems.size(); ++i) {
        CHECK(r.problems[i].time >= r.problems[i - 1].time);
    }
}

TEST_CASE("a fast pass cannot step over a thin trunk between two samples", "[camera][route]") {
    ObstacleSet set;
    set.groups = {"pole"};
    set.items.push_back(trunk(50.0f, 0.0f, 0, 0, 0.05f));
    RouteOptions opt;
    opt.from = 0.0;
    opt.to = 2.0;
    opt.radius = 0.0f;
    opt.stepSeconds = 0.5; // 100 m/s * 0.5 s = 50 m between time samples
    const Report r = checkRoute(set, {}, run(0.0f, 0.0f, 100.0f), opt);
    CHECK(r.problemCount == 1);
}

TEST_CASE("the ground is a problem when the eye is lower than the radius above it", "[camera][route]") {
    ObstacleSet set;
    const SurfaceFn hill = [](float x, float) { return x > 10.0f ? (x - 10.0f) * 0.5f : 0.0f; };
    RouteOptions opt;
    opt.from = 0.0;
    opt.to = 10.0;
    opt.radius = 0.4f;
    // Level at 1.7 m: the ground reaches 1.3 m at x = 12.6, so contact starts there. x = -10 + 10 t -> t = 2.26.
    const Report r = checkRoute(set, hill, run(0.0f), opt);
    REQUIRE(r.problemCount == 1);
    CHECK(r.problems[0].kind == ProblemKind::Ground);
    CHECK(r.problems[0].time == Approx(2.26).margin(0.03));
    CHECK(r.problems[0].distance < 0.4f);
}

TEST_CASE("only the first problems are listed, all are counted", "[camera][route]") {
    const ObstacleSet set = forest();
    RouteOptions opt;
    opt.from = 0.0;
    opt.to = 40.0;
    opt.radius = 0.5f;
    opt.maxProblems = 4;
    const Report r = checkRoute(set, {}, run(0.0f), opt);
    CHECK(r.problems.size() == 4);
    CHECK(r.problemCount > 4);
}

TEST_CASE("the same scene and route give the same report", "[camera][route]") {
    const ObstacleSet set = forest();
    RouteOptions opt;
    opt.to = 40.0;
    opt.radius = 0.5f;
    const Report a = checkRoute(set, {}, run(0.3f), opt);
    const Report b = checkRoute(set, {}, run(0.3f), opt);
    REQUIRE(a.problems.size() == b.problems.size());
    CHECK(a.problemCount == b.problemCount);
    CHECK(a.samples == b.samples);
    for (std::size_t i = 0; i < a.problems.size(); ++i) {
        CHECK(a.problems[i].time == b.problems[i].time);
        CHECK(a.problems[i].instance == b.problems[i].instance);
        CHECK(a.problems[i].distance == b.problems[i].distance);
    }
    CHECK(a.minimum.metres == b.minimum.metres);
}

TEST_CASE("a 90 second route through a hundred thousand trunks is quick", "[camera][route]") {
    ObstacleSet set;
    set.groups = {"pines"};
    std::uint32_t n = 0;
    for (int i = 0; i < 316; ++i) {
        for (int j = 0; j < 316; ++j) {
            set.items.push_back(trunk(static_cast<float>(i) * 4.0f, static_cast<float>(j) * 4.0f, 0, n++));
        }
    }
    RouteOptions opt;
    opt.from = 0.0;
    opt.to = 90.0;
    opt.radius = 0.5f;
    const auto t0 = std::chrono::steady_clock::now();
    const Report r = checkRoute(set, {}, run(2.0f, 0.0f, 12.0f), opt);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK(r.problemCount == 0);
    CHECK(r.samples > 1000);
    CHECK(seconds < 5.0);
}

TEST_CASE("a route needing too many samples is declined, not half-checked", "[camera][route]") {
    const ObstacleSet set = forest();
    RouteOptions opt;
    opt.to = 90.0;
    opt.maxSamples = 100;
    const Report r = checkRoute(set, {}, run(2.0f), opt);
    CHECK(r.tooLong);
    CHECK(r.samples == 0);
}
