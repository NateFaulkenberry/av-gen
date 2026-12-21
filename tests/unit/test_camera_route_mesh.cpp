// The triangle tree behind camera.check_route: its nearest-point and vertical-ray answers match a brute-force scan, and
// a mesh obstacle is tested by its surface, so a route under a limb or over a ground is free.

#include "scene/camera_route.hpp"
#include "scene/camera_route_mesh.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <random>

using namespace avgen::scene::route;
using Catch::Approx;

namespace {

struct Soup {
    std::vector<glm::vec3> positions;
    std::vector<std::uint32_t> indices;
};

Soup randomSoup(int triangles, unsigned seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> pos(-20.0f, 20.0f), jitter(-1.5f, 1.5f);
    Soup s;
    for (int i = 0; i < triangles; ++i) {
        const glm::vec3 c(pos(rng), pos(rng) * 0.2f, pos(rng));
        const auto base = static_cast<std::uint32_t>(s.positions.size());
        for (int k = 0; k < 3; ++k) {
            s.positions.push_back(c + glm::vec3(jitter(rng), jitter(rng), jitter(rng)));
            s.indices.push_back(base + static_cast<std::uint32_t>(k));
        }
    }
    return s;
}

// A box as 12 triangles.
void addBox(Soup& s, glm::vec3 lo, glm::vec3 hi) {
    const auto base = static_cast<std::uint32_t>(s.positions.size());
    for (int i = 0; i < 8; ++i) {
        s.positions.push_back({(i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y, (i & 4) ? hi.z : lo.z});
    }
    const std::uint32_t quads[6][4] = {{0, 1, 3, 2}, {4, 6, 7, 5}, {0, 2, 6, 4}, {1, 5, 7, 3}, {0, 4, 5, 1}, {2, 3, 7, 6}};
    for (const auto& q : quads) {
        for (const std::uint32_t k : {q[0], q[1], q[2], q[0], q[2], q[3]}) {
            s.indices.push_back(base + k);
        }
    }
}

} // namespace

TEST_CASE("the triangle tree's nearest point and vertical ray agree with a scan of every triangle", "[camera][route][mesh]") {
    const Soup soup = randomSoup(3000, 7);
    const TriBvh tree(soup.positions, soup.indices);
    REQUIRE(tree.triangles() == 3000);
    std::mt19937 rng(11);
    std::uniform_real_distribution<float> at(-22.0f, 22.0f), up(-6.0f, 6.0f);
    for (int q = 0; q < 200; ++q) {
        const glm::vec3 p(at(rng), up(rng), at(rng));
        float want = 1e9f;
        float wantT = 1e9f;
        for (std::size_t i = 0; i + 2 < soup.indices.size(); i += 3) {
            const glm::vec3 &a = soup.positions[soup.indices[i]], &b = soup.positions[soup.indices[i + 1]],
                            &c = soup.positions[soup.indices[i + 2]];
            want = std::min(want, glm::length(p - closestPointOnTriangle(p, a, b, c)));
            // Straight up: solve for the point above p inside the triangle's xz footprint.
            const glm::vec3 n = glm::cross(b - a, c - a);
            if (std::abs(n.y) > 1e-9f) {
                const float t = glm::dot(n, a - p) / n.y;
                const glm::vec3 hit = p + glm::vec3(0.0f, t, 0.0f);
                const glm::vec3 w = hit - a;
                const glm::vec3 e1 = b - a, e2 = c - a;
                const float d11 = glm::dot(e1, e1), d12 = glm::dot(e1, e2), d22 = glm::dot(e2, e2);
                const float w1 = glm::dot(w, e1), w2 = glm::dot(w, e2);
                const float den = d11 * d22 - d12 * d12;
                const float u = (d22 * w1 - d12 * w2) / den, v = (d11 * w2 - d12 * w1) / den;
                if (t >= 0.0f && u >= 0.0f && v >= 0.0f && u + v <= 1.0f) {
                    wantT = std::min(wantT, t);
                }
            }
        }
        const auto near = tree.nearest(p, 1e9f, TriFilter::All);
        REQUIRE(near.found);
        CHECK(near.distance == Approx(want).margin(1e-4));
        const auto hit = tree.ray(p, {0.0f, 1.0f, 0.0f}, 1e9f, TriFilter::All);
        CHECK(hit.found == (wantT < 1e8f));
        if (hit.found) {
            CHECK(hit.t == Approx(wantT).margin(1e-3));
        }
    }
}

TEST_CASE("a mesh is tested by its surface: under a limb is free, through it is a hit, and the same twice", "[camera][route][mesh]") {
    ObstacleSet set;
    set.groups = {"oak"};
    set.parts = {"trunk", "limb"};
    Soup trunk, limb;
    addBox(trunk, {-0.4f, 0.0f, -0.4f}, {0.4f, 6.0f, 0.4f});
    addBox(limb, {0.0f, 4.0f, -0.2f}, {8.0f, 4.4f, 0.2f});
    for (const auto& [soup, part, lo, hi] : {std::tuple{&trunk, 0u, glm::vec3(-0.4f, 0.0f, -0.4f), glm::vec3(0.4f, 6.0f, 0.4f)},
                                              std::tuple{&limb, 1u, glm::vec3(0.0f, 4.0f, -0.2f), glm::vec3(8.0f, 4.4f, 0.2f)}}) {
        set.meshes.push_back(std::make_shared<const TriBvh>(soup->positions, soup->indices));
        Obstacle o;
        o.centre = (lo + hi) * 0.5f;
        o.half = (hi - lo) * 0.5f;
        o.group = 0;
        o.part = part;
        o.mesh = static_cast<std::int32_t>(set.meshes.size() - 1);
        set.items.push_back(o);
    }
    RouteOptions opt;
    opt.from = 0.0;
    opt.to = 4.0;
    opt.radius = 0.3f;
    // Along z at x = 4 and 1.7 m up: inside the model's whole box, under the limb.
    const auto under = [](double t) { return glm::vec3(4.0f, 1.7f, -10.0f + 5.0f * static_cast<float>(t)); };
    const Report r = checkRoute(set, {}, under, opt);
    CHECK(r.problemCount == 0);
    REQUIRE(r.headroom.found);
    CHECK(r.headroom.metres == Approx(2.3f).margin(0.01));
    CHECK(r.headroom.part == 1);
    REQUIRE(r.minimum.found);
    CHECK(r.minimum.metres == Approx(2.3f).margin(0.01));
    // Through the limb itself.
    const auto through = [](double t) { return glm::vec3(4.0f, 4.2f, -10.0f + 5.0f * static_cast<float>(t)); };
    const Report hit = checkRoute(set, {}, through, opt);
    REQUIRE(hit.problemCount >= 1);
    CHECK(hit.problems[0].part == 1);
    CHECK(hit.problems[0].kind == ProblemKind::Obstacle);
    const Report again = checkRoute(set, {}, through, opt);
    CHECK(again.problemCount == hit.problemCount);
    CHECK(again.problems[0].time == hit.problems[0].time);
    CHECK(again.samples == hit.samples);
}

TEST_CASE("a ground mesh is the surface the eye is above, and its steep faces are walls", "[camera][route][mesh]") {
    ObstacleSet set;
    set.groups = {"hollow"};
    set.parts = {"floor"};
    Soup floor;
    // A 100 m floor at y = 0 with a 3 m wall across x = 20 (a step up): the floor is flat, the wall is not.
    addBox(floor, {-50.0f, -1.0f, -50.0f}, {20.0f, 0.0f, 50.0f});
    addBox(floor, {20.0f, -1.0f, -50.0f}, {50.0f, 3.0f, 50.0f});
    set.meshes.push_back(std::make_shared<const TriBvh>(floor.positions, floor.indices));
    Obstacle o;
    o.centre = {0.0f, 1.0f, 0.0f};
    o.half = {50.0f, 2.0f, 50.0f};
    o.mesh = 0;
    o.part = 0;
    o.ground = true;
    set.items.push_back(o);
    RouteOptions opt;
    opt.to = 4.0;
    opt.radius = 0.3f;
    // 1.7 m up from x = 0 towards the step at x = 20: over the floor all the way, then into the wall.
    const auto walk = [](double t) { return glm::vec3(5.0f * static_cast<float>(t), 1.7f, 0.0f); };
    const Report r = checkRoute(set, {}, walk, opt);
    REQUIRE(r.ground.found);
    CHECK(r.ground.metres == Approx(1.7f).margin(0.01));
    CHECK(r.ground.group == 0);
    CHECK(r.problemCount == 1);
    REQUIRE(r.problems.size() == 1);
    CHECK(r.problems[0].kind == ProblemKind::Obstacle); // the wall, at x = 20 - 0.3 -> t = 3.94
    CHECK(r.problems[0].time == Approx(3.94).margin(0.1));
}

TEST_CASE("ten thousand instances of a model are checked fast, narrow phase only near the eye", "[camera][route][mesh]") {
    ObstacleSet set;
    set.groups = {"rocks"};
    Soup rock;
    addBox(rock, {-0.5f, 0.0f, -0.5f}, {0.5f, 1.0f, 0.5f});
    set.meshes.push_back(std::make_shared<const TriBvh>(rock.positions, rock.indices));
    std::uint32_t n = 0;
    for (int i = 0; i < 100; ++i) {
        for (int j = 0; j < 100; ++j) {
            Obstacle o;
            o.origin = {4.0f * static_cast<float>(i), 0.0f, 4.0f * static_cast<float>(j)};
            o.centre = o.origin + glm::vec3(0.0f, 0.5f, 0.0f);
            o.half = {0.5f, 0.5f, 0.5f};
            o.mesh = 0;
            o.instance = n++;
            set.items.push_back(o);
        }
    }
    RouteOptions opt;
    opt.to = 80.0;
    opt.radius = 0.3f;
    const auto lane = [](double t) { return glm::vec3(-5.0f + 5.0f * static_cast<float>(t), 0.5f, 2.0f); };
    const auto t0 = std::chrono::steady_clock::now();
    const Report r = checkRoute(set, {}, lane, opt);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    WARN("80 s route through 10,000 instances: " << seconds << " s, " << r.samples << " samples");
    CHECK(r.problemCount == 0);
    REQUIRE(r.minimum.found);
    CHECK(r.minimum.metres == Approx(1.5f).margin(0.01)); // the lane is 1.5 m from every rock's face
    CHECK(seconds < 2.0);
}
