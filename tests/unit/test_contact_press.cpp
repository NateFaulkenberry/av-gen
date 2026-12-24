// What a passing body presses aside (ADR-3235): the same after any scrub, whatever order it is taken in, and smooth.
#include "contact/press.hpp"
#include "contact/recorder.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

using namespace avgen;
using contact::Press;

namespace {

const contact::GroundFn kFlat = [](const glm::vec3& from, float reach) {
    contact::Ground g;
    g.found = from.y >= 0.0f && from.y <= reach;
    g.point = {from.x, 0.0f, from.z};
    g.node = "land";
    g.surface = "ground";
    return g;
};

contact::Recorder pusher(float half) {
    contact::Recorder r;
    contact::Body b;
    b.name = "barrow";
    b.lo = {-half, 0.0f, -half};
    b.hi = {half, 1.0f, half};
    r.configure({b}, {}, {});
    return r;
}

std::vector<Press> after(const contact::Recorder& r, double now) {
    std::vector<contact::Present> present;
    std::vector<Press> out;
    r.present(present);
    contact::pressesAt(r.log(), present, now, out);
    return out;
}

// Along x at 1.5 m/s for four seconds, then it stands.
glm::mat4 barrowAt(double t, float height = 0.0f) {
    glm::mat4 m(1.0f);
    m[3] = glm::vec4(static_cast<float>(1.5 * std::min(t, 4.0)), height, 0.0f, 1.0f);
    return m;
}

void stepTo(contact::Recorder& r, double t, float height = 0.0f) {
    contact::BodyStep s;
    s.world = barrowAt(t, height);
    r.step(t, std::span(&s, 1), kFlat);
}

} // namespace

TEST_CASE("a passing body presses aside what is beside it, and it swings back", "[contact][press][adr3235]") {
    contact::Recorder r = pusher(0.4f);
    const glm::vec2 left(3.0f, 0.25f);
    const glm::vec2 right(3.0f, -0.25f);
    const glm::vec2 far(3.0f, 1.0f);
    float mostLeft = 0.0f;
    float least = 0.0f;
    glm::vec2 last(0.0f);
    float jump = 0.0f;
    for (int f = 0; f <= 360; ++f) {
        const double t = f / 60.0;
        stepTo(r, t);
        const auto presses = after(r, t);
        const glm::vec2 a = contact::pushAt(presses, left);
        const glm::vec2 b = contact::pushAt(presses, right);
        CHECK(a.y == Catch::Approx(-b.y).margin(1e-6)); // each away from the path
        CHECK(contact::pushAt(presses, far) == glm::vec2(0.0f));
        CHECK(glm::length(a) <= 1.5f);
        mostLeft = std::max(mostLeft, a.y);
        least = std::min(least, a.y);
        jump = std::max(jump, glm::length(a - last));
        last = a;
        if (t > 5.4) { // it went by at two seconds
            CHECK(glm::length(a) < 1e-3f);
        }
    }
    CHECK(mostLeft > 0.3f);
    CHECK(least < -0.02f); // a little past upright
    CHECK(jump < 0.2f);    // a frame apart, nothing snaps
}

TEST_CASE("what is pressed is the same after a scrub, in any order", "[contact][press][seek][determinism][adr3235]") {
    contact::Recorder played = pusher(0.4f);
    contact::Recorder::Snapshot kept;
    for (int f = 0; f <= 150; ++f) {
        stepTo(played, f / 60.0);
        if (f == 60) {
            kept = played.snapshot();
        }
    }
    contact::Recorder sought = pusher(0.4f);
    sought.restore(kept);
    for (int f = 61; f <= 150; ++f) {
        stepTo(sought, f / 60.0);
    }
    const auto a = after(played, 2.5);
    auto b = after(sought, 2.5);
    REQUIRE(a.size() > 8);
    REQUIRE(a.size() == b.size());
    std::reverse(b.begin(), b.end());
    for (int i = 0; i < 200; ++i) {
        const glm::vec2 at(0.03f * static_cast<float>(i), 0.3f * std::sin(static_cast<float>(i)));
        CHECK(contact::pushAt(a, at) == contact::pushAt(b, at));
    }
}

TEST_CASE("a craft presses the grass when it is down, not when it is overhead", "[contact][press][adr3235]") {
    contact::Recorder r = pusher(2.0f);
    stepTo(r, 0.0, 5.0f);
    stepTo(r, 1.0, 4.0f);
    CHECK(after(r, 1.0).empty());
    stepTo(r, 2.0, 0.0f);
    stepTo(r, 3.0, 0.0f);
    REQUIRE_FALSE(after(r, 3.0).empty());
    CHECK(glm::length(contact::pushAt(after(r, 3.0), {barrowAt(3.0)[3].x + 1.0f, 0.0f})) > 0.3f);
}
