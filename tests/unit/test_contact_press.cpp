// What a passing body presses aside (ADR-3235): the same after any scrub, whatever order it is taken in, and smooth.
#include "contact/plant_lean.hpp"
#include "contact/press.hpp"
#include "contact/recorder.hpp"
#include "rendering/contact_map_view.hpp"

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
    for (int f = 0; f <= 540; ++f) {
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
        if (t > 8.0) { // it went by at two seconds
            CHECK(glm::length(a) < 1e-3f);
        }
    }
    CHECK(mostLeft > 0.3f);
    CHECK(least < -0.02f); // a little past upright
    CHECK(jump < 0.2f);    // a frame apart, nothing snaps
    // A second after, the way it went can still be seen, right under it as well as beside it.
    contact::Recorder w = pusher(0.4f);
    for (int f = 0; f <= 180; ++f) {
        stepTo(w, f / 60.0);
    }
    CHECK(glm::length(contact::pushAt(after(w, 3.0), {3.0f, 0.0f})) > 0.5f);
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

TEST_CASE("the contact map stays on the ground as the camera moves", "[contact][press][adr3235]") {
    using namespace rendering;
    for (int i = 0; i < 400; ++i) {
        const glm::vec3 camera(-31.0f + 0.137f * static_cast<float>(i), 5.0f, 900.0f - 0.291f * static_cast<float>(i));
        const glm::vec2 centre = contactMapCentre(camera);
        // On a whole texel: a texel is the same piece of ground in every frame, so nothing shimmers.
        const glm::vec2 texels = centre / kContactMapTexel;
        CHECK(texels == glm::round(texels));
        CHECK(std::abs(centre.x - camera.x) <= 0.5f * kContactMapTexel);
        CHECK(std::abs(centre.y - camera.z) <= 0.5f * kContactMapTexel);
    }
}

TEST_CASE("presses fade before the map's edge, and a camera cut moves no plant", "[contact][press][adr3235]") {
    using namespace rendering;
    std::vector<Press> all;
    for (int i = 0; i < 200; ++i) {
        all.push_back({{static_cast<float>(i), 0.0f}, {0.0f, 0.0f}, 2.0f, 1.0f});
    }
    std::vector<Press> now;
    contactMapPresses(all, glm::vec3(0.0f), now);
    REQUIRE(now.size() == 72);
    CHECK(now.front().amount == 1.0f);
    CHECK(now.back().amount < 0.02f);
    for (const Press& p : now) { // whole, with room for its width: none is cut off by the map's edge
        CHECK(p.at.x + p.radius + kContactMapTexel < 0.5f * kContactMapMetres);
    }
    // A step of the camera changes a press by next to nothing.
    std::vector<Press> later;
    contactMapPresses(all, glm::vec3(0.01f, 0.0f, 0.0f), later);
    for (std::size_t i = 0; i < std::min(now.size(), later.size()); ++i) {
        CHECK(std::abs(now[i].amount - later[i].amount) < 0.002f);
    }
    // Both frames' presses are seen from this frame's camera: when the bodies have not moved the two layers are equal,
    // wherever the camera was a frame ago, and equal layers are no motion.
    std::vector<Press> before;
    contactMapPresses(all, glm::vec3(120.0f, 0.0f, 3.0f), now);
    contactMapPresses(all, glm::vec3(120.0f, 0.0f, 3.0f), before);
    REQUIRE(now.size() == before.size());
    for (std::size_t i = 0; i < now.size(); ++i) {
        CHECK(now[i].amount == before[i].amount);
    }
}

// ADR-3259.
TEST_CASE("a blade that lies across the middle of a press is not pulled into a sheet", "[contact][press][adr3235][adr3259]") {
    const contact::Press body{{0.0f, 0.0f}, {0.0f, 0.0f}, 0.5f, 1.0f};
    // Where the edges of a blade go: `half` metres to each side of a root at `root`, `up` metres above the ground.
    const auto across = [&](const glm::vec2& root, float half, float up, float height, float halfWidth) {
        glm::vec3 end[2];
        for (int i = 0; i < 2; ++i) {
            const glm::vec2 at = root + glm::vec2(i == 0 ? -half : half, 0.0f);
            const glm::vec2 read = glm::mix(root, at, contact::plantParts(halfWidth));
            end[i] = glm::vec3(at.x, up, at.y) + contact::leanOf(contact::pushAt({&body, 1}, read), up, height);
        }
        return end[1] - end[0];
    };
    for (const float root : {-0.2f, -0.08f, 0.0f, 0.05f, 0.12f, 0.3f}) {
        for (const float half : {0.03f, 0.1f, 0.2f}) {
            for (const float up : {0.1f, 0.25f, 0.4f}) {
                INFO("root " << root << " half " << half << " up " << up);
                CHECK(glm::length(across({root, 0.0f}, half, up, 0.4f, 0.3f)) < 1.05f * 2.0f * half);
            }
        }
    }
    // A wide bush still parts where the body goes through: each side goes its own way.
    const glm::vec3 parted = across({0.0f, 0.0f}, 0.3f, 0.6f, 0.8f, 1.2f);
    CHECK(parted.x > 0.6f + 0.3f);
    // And a narrow one next to the body still goes away from it.
    CHECK(contact::leanOf(contact::pushAt({&body, 1}, {0.2f, 0.0f}), 0.4f, 0.4f).x > 0.2f);
}

TEST_CASE("a hand takes a plant along from where the body beside it has it", "[contact][press][adr3261]") {
    const glm::vec2 plant(0.0f, 0.0f);
    contact::Present body;
    body.base = {-0.35f, 0.0f, -0.3f}; // near enough to lean on it, towards +x and +z
    body.radius = 0.4f;
    contact::ContactLog log;
    contact::Record r;
    r.begin = 1.0;
    r.kind = contact::Kind::Hand;
    const std::uint32_t record = log.begin(r);
    const auto at = [&](double now) {
        std::vector<Press> out;
        contact::pressesAt(log, std::span(&body, 1), now, out);
        return contact::pushAt(out, plant);
    };
    const glm::vec2 alone = at(1.0);
    REQUIRE(alone.x > 0.1f);
    REQUIRE(alone.y > 0.1f);
    contact::Push p;
    p.record = record;
    p.place = plant;
    for (const glm::vec2 over : {glm::vec2(0.0f), glm::vec2(-0.02f, 0.0f), glm::vec2(-0.6f, 0.1f), glm::vec2(0.3f, -0.4f)}) {
        p.at += 1.0;
        p.over = over;
        log.push(p);
        const glm::vec2 is = at(p.at);
        INFO(over.x << ", " << over.y << " gives " << is.x << ", " << is.y << " from " << alone.x << ", " << alone.y);
        CHECK(glm::length(is - (alone + over)) < 1e-4f);
    }
    // The map is read between samples that are off the root, and there it goes the same way.
    std::vector<Press> hand;
    contact::pressesAt(log, {}, p.at, hand);
    for (const glm::vec2 beside : {glm::vec2(0.08f, 0.08f), glm::vec2(-0.08f, 0.08f), glm::vec2(0.08f, -0.08f), glm::vec2(-0.08f, -0.08f)}) {
        CHECK(glm::length(contact::pushAt(hand, beside) - p.over) < 0.03f);
    }
    // Let go: upright within a second, past it, and at rest where the body has it.
    log.end(record, p.at);
    CHECK(glm::length(at(p.at + 0.01) - (alone + p.over)) < 0.01f);
    CHECK((at(p.at + 1.0) - alone).x < 0.0f);
    CHECK(glm::length(at(p.at + 4.5) - alone) < 1e-6f);
}
