// Flowing channel sheets (ADR-3182): a stream made from a centreline carries its current on every vertex.
//
// The vertex normal of a channel sheet is its flow lane, the encoding the terrain's river uses (water.wgsl): xz the
// downstream direction, y the speed as a multiple of the sheet's ordinary speed. These hold the lanes to what a
// stream does: they point down the path round every bend, the middle runs faster than the banks, a narrower or steeper
// reach runs faster than the rest, an even stream runs at its ordinary speed all along, a step stays a step (the
// height never rises before a drop) and the water below a falls stays fast for a few widths.

#include "scene/water_sheet.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <cmath>
#include <vector>

using namespace avgen;
using Catch::Approx;

namespace {

std::vector<scene::WaterChannelPoint> pts(std::initializer_list<glm::vec4> list) {
    std::vector<scene::WaterChannelPoint> out;
    for (const glm::vec4& p : list) {
        out.push_back(scene::WaterChannelPoint{glm::vec3(p), p.w});
    }
    return out;
}

constexpr std::size_t kLanes = scene::kWaterChannelLanes;

// Midstream speed (the centre lane's normal y) of sample k.
float mid(const scene::WaterChannelMesh& m, std::size_t k) { return m.normals[k * kLanes + kLanes / 2].y; }

// The sample nearest to `x` along a channel that runs down +X.
std::size_t sampleAtX(const scene::WaterChannelMesh& m, float x) {
    std::size_t best = 0;
    for (std::size_t k = 0; k < m.samples.size(); ++k) {
        if (std::abs(m.samples[k].position.x - x) < std::abs(m.samples[best].position.x - x)) {
            best = k;
        }
    }
    return best;
}

} // namespace

TEST_CASE("a channel's lanes point down the path, round every bend", "[water-flow][geometry]") {
    const auto line = pts({{0, 0, 0, 3}, {10, 0, 6, 3}, {20, 0, 0, 3}, {30, 0, -6, 3}, {40, 0, 0, 3}});
    const auto mesh = scene::buildWaterChannel(line);
    REQUIRE(mesh.has_value());
    REQUIRE(mesh->positions.size() == mesh->samples.size() * kLanes);
    REQUIRE(mesh->normals.size() == mesh->positions.size());
    for (std::size_t k = 0; k + 1 < mesh->samples.size(); ++k) {
        // The way the centreline actually goes from this sample to the next.
        const glm::vec3 a = mesh->samples[k].position;
        const glm::vec3 b = mesh->samples[k + 1].position;
        const glm::vec2 downstream = glm::normalize(glm::vec2(b.x - a.x, b.z - a.z));
        for (std::size_t j = 0; j < kLanes; ++j) {
            const glm::vec3 n = mesh->normals[k * kLanes + j];
            const glm::vec2 dir(n.x, n.z);
            INFO("sample " << k << " lane " << j);
            CHECK(glm::length(dir) == Approx(1.0f).margin(1e-3));
            CHECK(glm::dot(glm::normalize(dir), downstream) > 0.95f);
        }
    }
}

TEST_CASE("the middle of a channel runs faster than its banks", "[water-flow][geometry]") {
    const auto mesh = scene::buildWaterChannel(pts({{0, 0, 0, 4}, {20, 0, 0, 4}, {40, 0, 0, 4}}));
    REQUIRE(mesh.has_value());
    for (std::size_t k = 0; k < mesh->samples.size(); ++k) {
        const float bank0 = mesh->normals[k * kLanes].y;
        const float half = mesh->normals[k * kLanes + 1].y;
        const float centre = mid(*mesh, k);
        const float bank1 = mesh->normals[k * kLanes + kLanes - 1].y;
        CHECK(centre > half);
        CHECK(half > bank0);
        CHECK(bank0 == Approx(bank1));
        CHECK(bank0 / centre == Approx(0.3f).margin(0.01)); // the parabola's 1 - 0.7 at the bank
    }
    // ...and the uv carries the across coordinate the river's glow and streaks read: 1 midstream, 0 at the bank.
    CHECK(mesh->uvs[kLanes / 2].y == Approx(1.0f));
    CHECK(mesh->uvs[0].y == Approx(0.0f));
}

TEST_CASE("an even stream runs at its ordinary speed all along", "[water-flow][geometry]") {
    // An even descent (1 m in 40) at one width: every reach is typical.
    const auto mesh = scene::buildWaterChannel(pts({{0, 1.0f, 0, 3}, {10, 0.75f, 0, 3}, {20, 0.5f, 0, 3}, {30, 0.25f, 0, 3}, {40, 0, 0, 3}}));
    REQUIRE(mesh.has_value());
    for (std::size_t k = 0; k < mesh->samples.size(); ++k) {
        INFO("sample " << k);
        CHECK(mid(*mesh, k) == Approx(1.0f).margin(0.05));
    }
    CHECK(mesh->fastest == Approx(1.0f).margin(0.05));
    CHECK_FALSE(mesh->runsUphill);
}

TEST_CASE("a narrower reach runs faster, as the same water squeezes through", "[water-flow][geometry]") {
    const auto mesh = scene::buildWaterChannel(
        pts({{0, 0, 0, 4}, {10, 0, 0, 4}, {20, 0, 0, 2}, {30, 0, 0, 4}, {40, 0, 0, 4}, {50, 0, 0, 4}}));
    REQUIRE(mesh.has_value());
    const float wide = mid(*mesh, sampleAtX(*mesh, 45.0f));
    const float narrow = mid(*mesh, sampleAtX(*mesh, 20.0f));
    CHECK(wide == Approx(1.0f).margin(0.05));
    CHECK(narrow > 1.6f * wide); // half the width: about twice the speed
    CHECK(narrow < 2.2f * wide);
}

TEST_CASE("a steeper reach runs faster, by the root of its slope", "[water-flow][geometry]") {
    // 40 m at 1 in 100, then 10 m at 1 in 10.
    const auto mesh = scene::buildWaterChannel(pts({{0, 1.4f, 0, 3}, {10, 1.3f, 0, 3}, {20, 1.2f, 0, 3}, {30, 1.1f, 0, 3},
                                                    {40, 1.0f, 0, 3}, {50, 0.0f, 0, 3}, {60, -0.1f, 0, 3}}));
    REQUIRE(mesh.has_value());
    const float gentle = mid(*mesh, sampleAtX(*mesh, 15.0f));
    const float steep = mid(*mesh, sampleAtX(*mesh, 45.0f));
    CHECK(gentle == Approx(1.0f).margin(0.1));
    CHECK(steep > 2.0f * gentle); // ten times the slope: about three times the speed
    for (const glm::vec3& n : mesh->normals) {
        CHECK(n.y > 0.0f);
        CHECK(n.y <= scene::kWaterLaneHeadroom);
    }
}

TEST_CASE("a step down stays a step, pours steeply, and churns below", "[water-flow][geometry]") {
    // A flat pool, a 1 m drop over 0.8 m of run, a flat pool below: points unevenly spaced, as a falls always has.
    const auto mesh = scene::buildWaterChannel(
        pts({{0, 1.0f, 0, 3}, {8, 1.0f, 0, 3}, {16, 1.0f, 0, 3}, {16.8f, 0.0f, 0, 3}, {24, 0.0f, 0, 3}, {40, 0.0f, 0, 3}}));
    INFO((mesh ? std::string() : mesh.error().message));
    REQUIRE(mesh.has_value());
    // Never above the upper pool, never below the lower: no lip before the drop, no dip after it.
    float steepest = 0.0f;
    for (std::size_t k = 0; k < mesh->samples.size(); ++k) {
        const glm::vec3 p = mesh->samples[k].position;
        CHECK(p.y <= 1.0f + 1e-4f);
        CHECK(p.y >= -1e-4f);
        if (k > 0) {
            const glm::vec3 q = mesh->samples[k - 1].position;
            CHECK(p.y <= q.y + 1e-4f); // downhill only
            const float run = std::hypot(p.x - q.x, p.z - q.z);
            steepest = std::max(steepest, std::atan2(q.y - p.y, run));
        }
    }
    CHECK(steepest > 0.7f); // over 40 degrees: a face the cascade shading takes as a falls
    const float above = mid(*mesh, sampleAtX(*mesh, 6.0f));
    const float face = mid(*mesh, sampleAtX(*mesh, 16.4f));
    const float below = mid(*mesh, sampleAtX(*mesh, 18.5f));
    const float far = mid(*mesh, sampleAtX(*mesh, 38.0f));
    CHECK(face > 2.5f * above);
    CHECK(below > 1.5f * far); // the churn at the foot
    CHECK(far < 1.2f * above + 0.1f); // ...which the pool calms
}

TEST_CASE("the whole face of a falls carries its patterns one way, and a winding chute keeps its bends", "[water-flow][geometry][drop]") {
    // A metre's fall on a line that is turning as it goes over (ADR-3199).
    const auto falls = scene::buildWaterChannel(pts({{0.9f, 1, -9, 2.4f}, {0.4f, 1, -4, 2}, {0, 1, -1.6f, 1.8f}, {0, 0, -1.15f, 2}, {-0.1f, 0, 1.2f, 3.4f}}));
    REQUIRE(falls.has_value());
    const auto lane = [](const scene::WaterChannelMesh& m, std::size_t k) { return glm::vec2(m.normals[k * kLanes].x, m.normals[k * kLanes].z); };
    const auto steep = [](const scene::WaterChannelMesh& m, std::size_t k) {
        return m.samples[k].position.y - m.samples[k + 1].position.y > m.samples[k + 1].along - m.samples[k].along;
    };
    std::size_t steps = 0;
    float turned = 1.0f; // the least agreement of the curve's own directions down the face: the control
    for (std::size_t k = 0; k + 1 < falls->samples.size(); ++k) {
        if (steep(*falls, k)) {
            ++steps;
            CHECK(glm::length(lane(*falls, k) - lane(*falls, k + 1)) < 1e-5f);
            turned = std::min(turned, glm::dot(falls->samples[k].direction, falls->samples[k + 1].direction));
        }
    }
    CHECK(steps >= 3);
    CHECK(turned < 0.9999f);

    // A steep chute that swings right round goes on following its line.
    const auto chute = scene::buildWaterChannel(pts({{0, 40, 0, 1}, {10, 25, 0, 1}, {14, 12, 6, 1}, {14, 0, 14, 1}}));
    REQUIRE(chute.has_value());
    for (std::size_t k = 0; k < chute->samples.size(); ++k) {
        CHECK(glm::length(lane(*chute, k) - chute->samples[k].direction) < 1e-5f);
    }
}

TEST_CASE("a falls bends over its lip and into its pool over several rows, and a river without one keeps its mesh", "[water-flow][geometry][drop][foot]") {
    // The shader takes a face from river to falls between 20 and 30 degrees. In one row that is a hard line (ADR-3199).
    const auto pitch = [](const scene::WaterChannelMesh& m, std::size_t k) { // of the row from sample k to the next
        return glm::degrees(std::atan2(m.samples[k].position.y - m.samples[k + 1].position.y, m.samples[k + 1].along - m.samples[k].along));
    };
    const std::vector<glm::vec4> brook{{0.9f, 1, -9, 2.4f}, {0.4f, 1, -4, 2}, {0, 1, -1.6f, 1.8f}, {0, 0, -1.15f, 2}, {-0.1f, 0, 1.2f, 3.4f}};
    for (const float drop : {1.0f, 0.4f, 6.0f}) {
        std::vector<scene::WaterChannelPoint> line;
        for (const glm::vec4& p : brook) {
            line.push_back({glm::vec3(p.x, p.y * drop, p.z), p.w});
        }
        const auto falls = scene::buildWaterChannel(line);
        REQUIRE(falls.has_value());
        INFO("a fall of " << drop << " m");
        std::size_t foot = 0;
        for (std::size_t k = 0; k + 1 < falls->samples.size(); ++k) {
            foot = pitch(*falls, k) > 45.0f ? k : foot;
        }
        REQUIRE(foot > 0);
        for (std::size_t k = 0; k < foot && pitch(*falls, k) < 45.0f; ++k) { // over the lip
            INFO("row " << k << " at " << pitch(*falls, k) << " degrees, the next at " << pitch(*falls, k + 1));
            CHECK(pitch(*falls, k + 1) - pitch(*falls, k) < 5.0f);
            CHECK(falls->samples[k + 1].position.y <= drop + 1e-5f);
        }
        float turning = 0.0f; // metres over which the face goes from 30 degrees to 20
        for (std::size_t k = foot; k + 2 < falls->samples.size(); ++k) {
            INFO("row " << k << " at " << pitch(*falls, k) << " degrees, the next at " << pitch(*falls, k + 1));
            CHECK(pitch(*falls, k) - pitch(*falls, k + 1) < 5.0f);
            CHECK(falls->samples[k].along < falls->samples[k + 1].along);
            CHECK(falls->samples[k + 1].position.y >= -1e-5f);
            if (pitch(*falls, k) > 19.0f && pitch(*falls, k) < 31.0f) {
                turning += falls->samples[k + 1].along - falls->samples[k].along;
            }
        }
        CHECK(turning > 0.03f); // at a metre's fall no row lay in it before
    }

    // Eight rows a segment and no more: a riffle, a rapid that eases off, and a step too low to be a falls.
    for (const auto& line : {pts({{0, 1, 0, 3}, {8, 0.9f, 2, 3}, {16, 0.2f, 0, 3}, {24, 0.1f, 0, 3}}),
                             pts({{0, 4, 0, 3}, {8, 4, 0, 3}, {14, 1, 0, 3}, {20, 0, 0, 3}, {30, 0, 0, 3}}),
                             pts({{0, 0.1f, 0, 1}, {4, 0.1f, 0, 1}, {4.1f, 0, 0, 1}, {8, 0, 0, 1}})}) {
        const auto river = scene::buildWaterChannel(line);
        REQUIRE(river.has_value());
        CHECK(river->samples.size() == 8 * (line.size() - 1) + 1);
    }
}

TEST_CASE("a path that climbs is reported, and a fold is refused as before", "[water-flow][geometry]") {
    const auto up = scene::buildWaterChannel(pts({{0, 0, 0, 2}, {10, 0.5f, 0, 2}}));
    REQUIRE(up.has_value());
    CHECK(up->runsUphill);
    const auto fold = scene::buildWaterChannel(pts({{0, 0, 0, 4}, {10, 0, 0, 4}, {10, 0, 1, 4}, {0, 0, 1, 4}}));
    REQUIRE_FALSE(fold.has_value());
    CHECK(fold.error().message.find("tighter") != std::string::npos);
    const auto noWidth = scene::buildWaterChannel(pts({{0, 0, 0, 2}, {10, 0, 0, 0}}));
    REQUIRE_FALSE(noWidth.has_value());
}

TEST_CASE("a channel's strip faces up and fills its outline", "[water-flow][geometry]") {
    const auto mesh = scene::buildWaterChannel(pts({{0, 0, 0, 3}, {10, 0, 4, 3}, {20, 0, 0, 3}}));
    REQUIRE(mesh.has_value());
    double area = 0.0;
    for (std::size_t t = 0; t < mesh->indices.size(); t += 3) {
        const glm::vec3 a = mesh->positions[mesh->indices[t]];
        const glm::vec3 b = mesh->positions[mesh->indices[t + 1]];
        const glm::vec3 c = mesh->positions[mesh->indices[t + 2]];
        const glm::vec3 n = glm::cross(b - a, c - a);
        CHECK(n.y > 0.0f); // counter-clockwise seen from above
        area += 0.5 * n.y;
    }
    CHECK(area == Approx(std::abs(scene::waterRingArea2(mesh->ring)) * 0.5).epsilon(0.01));
}
