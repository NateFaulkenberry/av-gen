// ADR-3366: a fog too thin for the march's step is read finer than the step.
//
// The march's own arithmetic, on the CPU: `marchSchedule` over the fog's bound with the environment's
// air on, then either one point sample a step (`fogShapeAt`, what the march did) or the cell
// (`fogCellAt`, what it does now). The subject is ground mist 3 m deep seen from 45 m up.
//
//   1. Where the march's jitter puts its samples must not decide how much mist a pixel shows. The point
//      sample is the control: at six steps it misses the layer or hits it, so its spread is most of the
//      signal. Make `fogCellSamples` return 1 and the cell fails with it.
//   2. The cell is the SAME fog: its total agrees with a 1024-step march, so the shimmer did not go by
//      making the mist thinner.
//   3. A step that resolves the shape asks for one sample, so a scene that already took enough steps is
//      not touched.

#include "world/atmospherics.hpp"
#include "world/effects/effect_registry.hpp"
#include "world/march_schedule.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>

using Catch::Approx;
using namespace avgen;

namespace {

world::MediumSlot groundMist(float contrast = 1.9f, float detail = 1.0f) {
    const world::EffectSchema* s = world::effectSchema(world::EffectKind::VolumetricFog);
    REQUIRE(s != nullptr);
    world::EffectInstance e = s->factory("mist");
    e.vortex.field.center = {0.0f, 0.0f, 0.0f};
    e.vortex.field.radius = 65.0f;
    e.vortex.field.thickness = 3.2f;
    e.vortex.field.cloudNoise = detail;
    e.vortex.field.contrast = contrast;
    e.vortex.density = 0.5f;
    e.values.setFloat("fog/shape", 0.0f);
    e.values.setFloat("fog/edgeSoftness", 0.85f);
    e.values.setFloat("fog/heightFalloff", 1.4f);
    e.values.setFloat("fog/detailScale", 9.0f);
    world::MediumSlot slot{};
    world::packMediumSlot(e, 1.0f, slot);
    return slot;
}

struct Ray {
    glm::vec3 origin;
    glm::vec3 direction;
};

// The rays of a camera 45 m up looking down at the mist, from steep to slanting.
Ray rayTo(int i) {
    const float a = 0.7f * static_cast<float>(i);
    const float r = 45.0f * std::sqrt(static_cast<float>(i % 40) / 40.0f);
    const glm::vec3 eye(30.0f, 45.0f, 30.0f);
    return {eye, glm::normalize(glm::vec3(r * std::cos(a), -3.0f, r * std::sin(a)) - eye)};
}

// Where the ray is between the bound's floor and its top (its cylinder's side is far outside these rays).
glm::vec2 crossing(const world::MediumSlot& m, const Ray& ray) {
    const world::MediumBound b = world::mediumBound(m);
    return {(b.yTop - ray.origin.y) / ray.direction.y, (b.yBot - ray.origin.y) / ray.direction.y};
}

// The fog's own light along the ray: its density times a colour that grows with the density, as the
// march has it, so a cell that kept the amount and lost the bright folds would show here.
float glow(float shape, const glm::vec2& keys) { return shape * (0.2f + keys.x + 0.6f * keys.y); }

float march(const world::MediumSlot& m, const Ray& ray, int steps, float jitter, bool cells) {
    constexpr float kReach = 130.0f;
    std::array<glm::vec2, world::kMarchMaxIntervals> intervals;
    intervals.fill(glm::vec2(1.0f, -1.0f));
    const glm::vec2 iv = crossing(m, ray);
    intervals[0] = iv;
    const world::MarchSchedule schedule = world::marchSchedule(intervals, kReach, steps, true);
    float sum = 0.0f;
    for (std::uint32_t g = 0; g < schedule.segmentCount; ++g) {
        const world::MarchSegment& seg = schedule.segments[g];
        const glm::vec3 step = ray.direction * seg.step;
        for (int k = 0; k < seg.count; ++k) {
            const float start = seg.start + static_cast<float>(k) * seg.step;
            if (cells && world::fogCellSamples(m, step) > 1) {
                const float from = std::max(start, iv.x);
                const float to = std::min(start + seg.step, iv.y);
                if (to > from) {
                    const glm::vec3 span = ray.direction * (to - from);
                    const world::FogCell cell = world::fogCellAt(m, ray.origin + ray.direction * from, span,
                                                                 world::fogCellSamples(m, span), jitter, 0.0f, step);
                    sum += glow(cell.shape, cell.keys) * (to - from);
                }
                continue;
            }
            const float t = start + jitter * seg.step;
            if (t >= iv.x && t <= iv.y) {
                const float shape = world::fogShapeAt(m, ray.origin + ray.direction * t, 0.0f, step);
                sum += glow(shape, world::fogColourKeys(shape)) * seg.step;
            }
        }
    }
    return sum;
}

struct Spread {
    double mean = 0.0;
    double relative = 0.0; // RMS over the rays of (deviation over the jitter), over the mean
};

Spread spreadOf(const world::MediumSlot& m, int steps, bool cells) {
    constexpr int kRays = 200;
    constexpr int kPhases = 16;
    Spread out;
    double variance = 0.0;
    for (int i = 0; i < kRays; ++i) {
        const Ray ray = rayTo(i);
        double sum = 0.0;
        double square = 0.0;
        for (int k = 0; k < kPhases; ++k) {
            const double v = march(m, ray, steps, (static_cast<float>(k) + 0.5f) / kPhases, cells);
            sum += v;
            square += v * v;
        }
        const double mean = sum / kPhases;
        out.mean += mean / kRays;
        variance += std::max(square / kPhases - mean * mean, 0.0) / kRays;
    }
    out.relative = std::sqrt(variance) / out.mean;
    return out;
}

} // namespace

TEST_CASE("where the march's jitter falls does not decide how much of a thin mist is seen", "[fog][cell]") {
    const world::MediumSlot m = groundMist();
    double reference = 0.0;
    for (int i = 0; i < 200; ++i) {
        reference += march(m, rayTo(i), 1024, 0.5f, false) / 200.0;
    }
    REQUIRE(reference > 0.1);
    for (const int steps : {6, 12}) { // the preview tier's half of a scene's twelve, and the twelve
        const Spread point = spreadOf(m, steps, false);
        const Spread cell = spreadOf(m, steps, true);
        INFO(steps << " steps: point " << point.relative << " of " << point.mean << ", cell " << cell.relative
                   << " of " << cell.mean << ", 1024 steps " << reference);
        CHECK(point.relative > (steps == 6 ? 0.5 : 0.1)); // the control: the fault is here to be fixed
        CHECK(cell.relative < 0.1);
        CHECK(cell.relative < point.relative / 5.0);
        CHECK(cell.mean == Approx(reference).epsilon(0.05)); // the same mist, as bright
    }
}

TEST_CASE("a step that resolves the fog is left to the march's own sample", "[fog][cell]") {
    const world::MediumSlot mist = groundMist();
    CHECK(world::fogCellSamples(mist, glm::vec3(0.0f)) == 1);
    CHECK(world::fogCellSamples(mist, glm::vec3(0.3f, -0.4f, 0.0f)) == 1);
    CHECK(world::fogCellSamples(mist, glm::vec3(8.0f, 0.0f, 0.0f)) == 1); // along the bank, not through it
    CHECK(world::fogCellSamples(mist, glm::vec3(3.0f, -5.0f, 3.0f)) > 4);
    // More samples for a longer step, and never past the array the shader keeps them in.
    std::uint32_t last = 1;
    for (int i = 1; i < 200; ++i) {
        const std::uint32_t n = world::fogCellSamples(mist, glm::vec3(0.0f, -0.2f * static_cast<float>(i), 0.0f));
        CHECK(n >= last);
        CHECK(n <= world::kFogCellMax);
        last = n;
    }
    CHECK(last == world::kFogCellMax);
}

TEST_CASE("a cell says where in the step the fog is and how dense it is there", "[fog][cell]") {
    // No detail and no curve, so the answers are the shape's alone. A step straight down from 8 m above
    // the densest layer (at -3.2 m) to 8 m below it: the fog is in the middle and slightly above.
    const world::MediumSlot m = groundMist(1.0f, 0.0f);
    const glm::vec3 span(0.0f, -16.0f, 0.0f);
    const world::FogCell cell = world::fogCellAt(m, glm::vec3(0.0f, 4.8f, 0.0f), span, 16, 0.5f, 0.0f, span);
    CHECK(cell.at < 0.5f);
    CHECK(cell.at > 0.35f);
    // The colour is keyed on the fog's density, not on the mean of a step that is mostly clear air.
    CHECK(cell.keys.x > 1.5f * world::fogColourKeys(cell.shape).x);
    CHECK(cell.keys.y > 0.1f);
    CHECK(world::fogColourKeys(cell.shape).y == 0.0f); // the accent the mean alone would have lost
    // And a step in clear air holds nothing.
    CHECK(world::fogCellAt(m, glm::vec3(0.0f, 90.0f, 0.0f), span, 16, 0.5f, 0.0f, span).shape == 0.0f);
}
