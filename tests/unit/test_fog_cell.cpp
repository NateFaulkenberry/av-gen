// ADR-3366: a fog that changes within the march's step is read finer than the step.
//
// The march's own arithmetic, on the CPU: `marchSchedule` over the fog's bound with the environment's
// air on, then either one point sample a step (`fogShapeAt`, what the march did) or the cell
// (`fogCellAt`, what it does now). The subject is ground mist 3 m deep, seen from 45 m up, where a step is
// longer than the mist is thick, and from 2 m up inside it, where the flow bends the detail within a step.
//
//   1. Where the march's jitter puts its samples must not decide how much mist a pixel shows. The point
//      sample is the control: at six steps it misses the layer or hits it, so its spread is most of the
//      signal. Make `fogCellSamples` return 1 and the cell fails with it.
//   2. The cell is the SAME fog: its total agrees with a 1024-step march, so the shimmer did not go by
//      making the mist thinner.
//   3. A step that resolves the shape asks for one sample, so a scene that already took enough steps is
//      not touched.

#include "core/noise.hpp"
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

world::MediumSlot groundMist(float contrast = 1.9f, float detail = 1.0f, float turbulence = 0.0f) {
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
    e.values.setFloat("fog/turbulence", turbulence);
    e.values.setFloat("fog/turbulenceScale", 6.0f);
    world::MediumSlot slot{};
    world::packMediumSlot(e, 1.0f, slot);
    return slot;
}

struct Ray {
    glm::vec3 origin;
    glm::vec3 direction;
    float reach = 130.0f; // to the ground, or as far as the march goes
};

// The rays of a camera 45 m up looking down at the mist, from steep to slanting.
Ray rayTo(int i) {
    const float a = 0.7f * static_cast<float>(i);
    const float r = 45.0f * std::sqrt(static_cast<float>(i % 40) / 40.0f);
    const glm::vec3 eye(30.0f, 45.0f, 30.0f);
    return {eye, glm::normalize(glm::vec3(r * std::cos(a), -3.0f, r * std::sin(a)) - eye)};
}

// And of one 2 m up in the mist, to the ground 6 to 40 m ahead: the march ends there, so its steps are short.
Ray lowRayTo(int i) {
    const float a = 0.02f * static_cast<float>((i * 37) % 60 - 30);
    const float r = 6.0f + 34.0f * static_cast<float>(i % 40) / 40.0f;
    const glm::vec3 eye(3.0f, 0.0f, 28.0f); // the densest layer lies 3.2 m below the mist's centre
    const glm::vec3 to(eye.x + r * std::sin(a), -2.2f, eye.z - r * std::cos(a));
    return {eye, glm::normalize(to - eye), glm::length(to - eye)};
}

// Where the ray is between the bound's floor and its top (its cylinder's side is far outside these rays).
glm::vec2 crossing(const world::MediumSlot& m, const Ray& ray) {
    const world::MediumBound b = world::mediumBound(m);
    return {std::max((b.yTop - ray.origin.y) / ray.direction.y, 0.0f),
            std::min((b.yBot - ray.origin.y) / ray.direction.y, ray.reach)};
}

// The fog's own light along the ray: its density times a colour that grows with the density, as the
// march has it, so a cell that kept the amount and lost the bright folds would show here.
float glow(float shape, const glm::vec2& keys) { return shape * (0.2f + keys.x + 0.6f * keys.y); }

float march(const world::MediumSlot& m, const Ray& ray, int steps, float jitter, bool cells) {
    std::array<glm::vec2, world::kMarchMaxIntervals> intervals;
    intervals.fill(glm::vec2(1.0f, -1.0f));
    const glm::vec2 iv = crossing(m, ray);
    intervals[0] = iv;
    const bool flows = m.lane[7].y > 0.0f;
    const bool sparse = cells && flows && steps < world::kFogSparseSteps;
    const world::MarchSchedule schedule = world::marchSchedule(intervals, ray.reach, sparse ? 2 * steps : steps, true);
    float flowEnd = -1.0f; // the last step's flow, for the slope across the next
    float flowAt = 0.0f;
    glm::vec3 flow(0.0f);
    float sum = 0.0f;
    for (std::uint32_t g = 0; g < schedule.segmentCount; ++g) {
        const world::MarchSegment& seg = schedule.segments[g];
        const glm::vec3 step = ray.direction * seg.step;
        for (int k = 0; k < seg.count; ++k) {
            const float start = seg.start + static_cast<float>(k) * seg.step;
            if (cells && (flows || world::fogCellSamples(m, step) > 1)) {
                const float enter = std::max(start, iv.x);
                const float leave = std::min(start + seg.step, iv.y);
                const glm::vec3 p0 = ray.origin + ray.direction * enter;
                const glm::vec3 span = ray.direction * (leave - enter);
                const float densest = leave > enter ? (flows ? world::fogCellDensest(m, p0, span, 0.0f) : 1.0f) : 0.0f;
                if (densest <= 0.0f) {
                    continue;
                }
                const float middle = 0.5f * (enter + leave);
                const glm::vec3 d = world::fogTurbulence(m, p0 + span * 0.5f, 0.0f, step);
                const glm::vec3 turn = flowEnd == enter ? (d - flow) * (0.5f * (leave - enter) / (middle - flowAt))
                                                        : glm::vec3(0.0f);
                flowEnd = leave;
                flowAt = middle;
                flow = d;
                const world::FogCell cell = world::fogCellAt(
                    m, p0, span, d - turn, d + turn, world::fogCellSamples(m, span + 2.0f * turn, densest), jitter, 0.0f);
                sum += glow(cell.shape, cell.keys) * (leave - enter);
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

Spread spreadOf(const world::MediumSlot& m, int steps, bool cells, Ray (*rays)(int) = rayTo) {
    constexpr int kRays = 200;
    constexpr int kPhases = 16;
    Spread out;
    double variance = 0.0;
    for (int i = 0; i < kRays; ++i) {
        const Ray ray = rays(i);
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

TEST_CASE("the flow and the detail inside a step do not decide it either", "[fog][cell]") {
    const world::MediumSlot m = groundMist(1.9f, 1.0f, 0.5f);
    double reference = 0.0;
    for (int i = 0; i < 200; ++i) {
        reference += march(m, lowRayTo(i), 2048, 0.5f, false) / 200.0;
    }
    REQUIRE(reference > 0.1);
    for (const int steps : {6, 12, 32}) {
        const Spread point = spreadOf(m, steps, false, lowRayTo);
        const Spread cell = spreadOf(m, steps, true, lowRayTo);
        INFO(steps << " steps: point " << point.relative << " of " << point.mean << ", cell " << cell.relative
                   << " of " << cell.mean << ", 2048 steps " << reference);
        CHECK(point.relative > 0.06); // the control
        CHECK(cell.relative < point.relative * 0.4);
        CHECK(cell.mean == Approx(reference).epsilon(0.07));
    }
}

TEST_CASE("a step that resolves the fog is left to the march's own sample", "[fog][cell]") {
    const world::MediumSlot mist = groundMist(1.9f, 0.0f);
    CHECK(world::fogCellSamples(mist, glm::vec3(0.0f)) == 1);
    CHECK(world::fogCellSamples(mist, glm::vec3(0.3f, -0.4f, 0.0f)) == 1);
    CHECK(world::fogCellSamples(mist, glm::vec3(8.0f, 0.0f, 0.0f)) == 1); // along the bank, not through it
    CHECK(world::fogCellSamples(mist, glm::vec3(3.0f, -5.0f, 3.0f)) > 4);
    // The detail has its own say, by as much as there is of it.
    CHECK(world::fogCellSamples(groundMist(), glm::vec3(8.0f, 0.0f, 0.0f)) == 3);
    CHECK(world::fogCellSamples(groundMist(1.9f, 0.2f), glm::vec3(8.0f, 0.0f, 0.0f)) == 1);
    // A step the fog is faint in is read less.
    CHECK(world::fogCellSamples(mist, glm::vec3(3.0f, -5.0f, 3.0f), 0.05f) == 1);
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

TEST_CASE("a step is skipped only where the flow can bring no fog worth reading", "[fog][cell]") {
    // The bound has to hold for the fog itself, read at every point of the step, on every primitive.
    int skipped = 0;
    int held = 0;
    for (int shape = 0; shape < world::kFogShapeCount; ++shape) {
        world::MediumSlot m = groundMist(1.9f, 0.7f, 0.5f);
        m.lane[12].y = static_cast<float>(shape);
        for (int i = 0; i < 4000; ++i) {
            const auto at = [&](int k, float scale) { return scale * (2.0f * noise::hash01(i, k, shape, 9u) - 1.0f); };
            const bool tall = shape == 1 || i % 4 == 0; // the sphere is as tall as it is wide
            const glm::vec3 p0(at(1, 90.0f), at(2, tall ? 80.0f : 8.0f), at(3, 90.0f));
            const glm::vec3 span(at(4, 6.0f), at(5, 3.0f), at(6, 6.0f));
            const float densest = world::fogCellDensest(m, p0, span, 1.5f);
            float most = 0.0f;
            for (int k = 0; k <= 8; ++k) {
                most = std::max(most, world::fogShapeAt(m, p0 + span * (static_cast<float>(k) / 8.0f), 1.5f, span));
            }
            INFO("shape " << shape << " at " << p0.x << ", " << p0.y << ", " << p0.z);
            CHECK(most <= std::max(densest, world::kFogCellFaint) + 1e-5f);
            skipped += densest <= 0.0f ? 1 : 0;
            held += most > world::kFogCellFaint ? 1 : 0;
        }
    }
    CHECK(skipped > 4000);
    CHECK(held > 1000);
}

TEST_CASE("a cell says where in the step the fog is and how dense it is there", "[fog][cell]") {
    // No detail and no curve, so the answers are the shape's alone. A step straight down from 8 m above
    // the densest layer (at -3.2 m) to 8 m below it: the fog is in the middle and slightly above.
    const world::MediumSlot m = groundMist(1.0f, 0.0f);
    const glm::vec3 span(0.0f, -16.0f, 0.0f);
    const world::FogCell cell = world::fogCellAt(m, glm::vec3(0.0f, 4.8f, 0.0f), span, glm::vec3(0.0f), glm::vec3(0.0f), 16, 0.5f, 0.0f);
    CHECK(cell.at < 0.5f);
    CHECK(cell.at > 0.35f);
    // The colour is keyed on the fog's density, not on the mean of a step that is mostly clear air.
    CHECK(cell.keys.x > 1.5f * world::fogColourKeys(cell.shape).x);
    CHECK(cell.keys.y > 0.1f);
    CHECK(world::fogColourKeys(cell.shape).y == 0.0f); // the accent the mean alone would have lost
    // And a step in clear air holds nothing.
    CHECK(world::fogCellAt(m, glm::vec3(0.0f, 90.0f, 0.0f), span, glm::vec3(0.0f), glm::vec3(0.0f), 16, 0.5f, 0.0f).shape == 0.0f);
}
