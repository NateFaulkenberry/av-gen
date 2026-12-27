// How a thing that was let go comes down (ADR-3255), by itself: a shape, a release, and surfaces that are formulas.

#include "contact/flight.hpp"

#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <thread>
#include <vector>

using namespace avgen;
using contact::Flight;
using glm::vec3;

namespace {

std::vector<vec3> boxOf(const vec3& half) {
    std::vector<vec3> out;
    for (int k = 0; k < 8; ++k) {
        out.push_back({(k & 1) != 0 ? half.x : -half.x, (k & 2) != 0 ? half.y : -half.y, (k & 4) != 0 ? half.z : -half.z});
    }
    return out;
}

struct Plane {
    vec3 at{0.0f};
    vec3 normal{0.0f, 1.0f, 0.0f};
};

contact::Surroundings on(std::vector<Plane> planes) {
    contact::Surroundings out;
    out.strike = [planes = std::move(planes)](const vec3& from, const vec3& to) -> std::optional<contact::Struck> {
        std::optional<contact::Struck> hit;
        float nearest = 2.0f;
        for (const Plane& p : planes) {
            const float a = glm::dot(from - p.at, p.normal);
            const float b = glm::dot(to - p.at, p.normal);
            if (a > 0.0f && b <= 0.0f && a / (a - b) < nearest) {
                nearest = a / (a - b);
                hit = contact::Struck{from + nearest * (to - from), p.normal};
            }
        }
        return hit;
    };
    return out;
}

contact::Release tossed() {
    contact::Release r;
    r.position = {0.0f, 1.9f, 0.0f};
    r.rotation = glm::normalize(glm::quat(0.9f, 0.1f, 0.2f, 0.3f));
    r.velocity = {1.5f, 2.0f, 0.3f};
    r.spin = {1.0f, 0.5f, -4.0f};
    return r;
}

const std::array<vec3, 3> kShapes{vec3(0.25f, 0.2f, 0.2f), vec3(0.02f, 0.9f, 0.02f), vec3(0.15f, 0.05f, 0.1f)}; // a crate, a staff, a slab
const vec3 kSlope{-0.6f, 0.8f, 0.0f};

std::uint64_t printOf(const Flight& f) {
    std::uint64_t h = 0;
    const auto mix = [&](float v) {
        h = (h ^ std::bit_cast<std::uint32_t>(v)) * 0x100000001b3ull;
        h ^= h >> 29;
    };
    for (const Flight::Piece& p : f.pieces()) {
        mix(static_cast<float>(p.at));
        for (int i = 0; i < 3; ++i) {
            mix(p.middle[i]);
            mix(p.velocity[i]);
            mix(p.spin[i]);
        }
        mix(p.rotation.w);
        mix(p.rotation.x);
        mix(p.rotation.y);
        mix(p.rotation.z);
    }
    return h;
}

float lowest(const Flight& f, double t, const std::vector<vec3>& points, const Plane& plane) {
    const Flight::Pose at = f.at(t);
    float low = 1e9f;
    for (const vec3& p : points) {
        low = std::min(low, glm::dot(at.position + at.rotation * p - plane.at, plane.normal));
    }
    return low;
}

} // namespace

TEST_CASE("what is let go is never in the ground, and comes to lie still and flat", "[contact][flight][adr3255]") {
    for (const Plane& ground : {Plane{}, Plane{.normal = kSlope}}) {
        for (const vec3& half : kShapes) {
            const std::vector<vec3> points = boxOf(half);
            const Flight f = contact::fly(contact::outlineOf(points), tossed(), on({ground}));
            INFO("half " << half.x << ' ' << half.y << ' ' << half.z << " on " << ground.normal.y);
            CHECK(f.ends() == Flight::Ends::Rests);
            CHECK(f.struck() > 0.3);
            CHECK(f.seconds() < 6.0);
            CHECK(f.held() == (ground.normal.y < 0.9f));
            vec3 before = f.at(0.0).position;
            float speed = 0.0f;
            for (double t = 0.0; t <= f.seconds() + 0.2; t += 1.0 / 240.0) {
                CHECK(lowest(f, t, points, ground) > -0.005f);
                const vec3 is = f.at(t).position;
                speed = std::max(speed, glm::length(is - before) * 240.0f);
                before = is;
            }
            CHECK(speed < 9.0f); // it falls from under 2.2 m, and down a slope: nothing jumps
            const float low = lowest(f, f.seconds(), points, ground);
            CHECK(low < 0.005f);
            int down = 0;
            for (const vec3& p : points) {
                const Flight::Pose at = f.at(f.seconds());
                down += glm::dot(at.position + at.rotation * p - ground.at, ground.normal) < low + 0.004f ? 1 : 0;
            }
            CHECK(down == 4); // on a side of it
            CHECK(f.at(f.seconds() + 5.0).position == f.at(f.seconds()).position);
        }
    }
}

TEST_CASE("a flight is the same from every build, and from every thread", "[contact][flight][determinism][adr3255]") {
    std::array<std::uint64_t, 6> found{};
    const auto all = [&](std::array<std::uint64_t, 6>& into) {
        for (std::size_t k = 0; k < into.size(); ++k) {
            into[k] = printOf(contact::fly(contact::outlineOf(boxOf(kShapes[k % 3])), tossed(), on({Plane{.normal = k < 3 ? vec3(0.0f, 1.0f, 0.0f) : kSlope}})));
        }
    };
    all(found);
#if defined(__aarch64__)
    // Worked out by builds without optimisation and with -O1, -O2 and -O3. Another processor may round a product and a sum otherwise.
    CHECK(found == std::array<std::uint64_t, 6>{0xbd02dc6669863864ull, 0x20edefa0000234a9ull, 0xed0457c075afa3abull, 0x71fa89d331e51516ull, 0xdcd1922e573ba4dbull, 0x082308d2b76105e6ull});
#endif
    std::array<std::array<std::uint64_t, 6>, 6> others{};
    std::vector<std::thread> threads;
    for (auto& into : others) {
        threads.emplace_back([&all, &into] { all(into); });
    }
    for (std::thread& t : threads) {
        t.join();
    }
    for (const auto& other : others) {
        CHECK(other == found);
    }
}

TEST_CASE("each bounce is lower than the one before, and how high is asked for", "[contact][flight][adr3255]") {
    const std::vector<vec3> points = boxOf({0.1f, 0.1f, 0.1f});
    const auto rises = [&](float bounce) {
        contact::Release r;
        r.position = {0.0f, 1.1f, 0.0f};
        r.bounce = bounce;
        const Flight f = contact::fly(contact::outlineOf(points), r, on({Plane{}}));
        std::vector<float> tops;
        float before = f.at(0.0).position.y;
        bool up = false;
        for (double t = 0.0; t <= f.seconds(); t += 1.0 / 480.0) {
            const float y = f.at(t).position.y;
            CHECK(std::abs(f.at(t).position.x) < 0.001f); // straight down, and up
            if (up && y < before && before > 0.101f) {
                tops.push_back(before - 0.1f);
            }
            up = y > before;
            before = y;
        }
        return tops;
    };
    CHECK(rises(0.0f).empty());
    const std::vector<float> some = rises(0.6f);
    REQUIRE(some.size() >= 3);
    CHECK(std::abs(some[0] - 0.36f) < 0.02f); // of a fall of a metre
    CHECK(std::is_sorted(some.rbegin(), some.rend()));
    CHECK(rises(0.3f).front() < some.front());
    // Each time it came down is known, and each is weaker.
    contact::Release r;
    r.position = {0.0f, 1.1f, 0.0f};
    r.bounce = 0.6f;
    const Flight f = contact::fly(contact::outlineOf(points), r, on({Plane{}}));
    REQUIRE(f.landings().size() >= 4);
    CHECK(f.landings().front().at == f.struck());
    CHECK(std::abs(f.landings().front().speed - std::sqrt(2.0f * 9.81f)) < 0.05f);
    for (std::size_t k = 1; k < f.landings().size(); ++k) {
        CHECK(f.landings()[k].speed < f.landings()[k - 1].speed);
        CHECK(f.landings()[k - 1].left < f.landings()[k].at);
        CHECK(std::abs(f.landings()[k].point.y) < 0.002f);
    }
    CHECK(std::isinf(f.landings().back().left));
}

TEST_CASE("a wall stops a throw, and water slows it", "[contact][flight][adr3255]") {
    const std::vector<vec3> points = boxOf({0.1f, 0.1f, 0.1f});
    contact::Release r = tossed();
    const Plane wall{.at = {0.8f, 0.0f, 0.0f}, .normal = {-1.0f, 0.0f, 0.0f}};
    const Flight f = contact::fly(contact::outlineOf(points), r, on({Plane{}, wall}));
    CHECK(f.ends() == Flight::Ends::Rests);
    for (double t = 0.0; t <= f.seconds(); t += 1.0 / 240.0) {
        CHECK(lowest(f, t, points, wall) > -0.005f);
    }
    contact::Surroundings pool = on({Plane{.at = {0.0f, -3.0f, 0.0f}}});
    const Flight dry = contact::fly(contact::outlineOf(points), r, pool);
    pool.depth = [](const vec3& at) { return -at.y; };
    const Flight wet = contact::fly(contact::outlineOf(points), r, pool);
    CHECK_FALSE(dry.sank());
    CHECK(wet.sank());
    REQUIRE(wet.landings().size() >= 2); // into the water, and on the bottom
    CHECK(std::abs(wet.landings().front().point.y) < 0.01f);
    CHECK(wet.ends() == Flight::Ends::Rests);
    CHECK(wet.struck() > dry.struck() + 0.5);
    CHECK(std::abs(wet.at(wet.seconds()).position.y + 2.9f) < 0.01f); // on the bottom
    // Over nothing it is lost, and says so.
    CHECK(contact::fly(contact::outlineOf(points), r, on({})).ends() == Flight::Ends::Lost);
}

TEST_CASE("a long thing dropped on its end does not stay there", "[contact][flight][adr3255]") {
    contact::Release r;
    r.position = {0.0f, 1.4f, 0.0f};
    const std::vector<vec3> points = boxOf({0.02f, 0.9f, 0.02f});
    const Flight f = contact::fly(contact::outlineOf(points), r, on({Plane{}}));
    CHECK(f.ends() == Flight::Ends::Rests);
    CHECK(f.at(f.seconds()).position.y < 0.05f);
}
