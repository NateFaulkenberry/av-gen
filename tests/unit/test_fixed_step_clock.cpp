// The render's clock steps exactly 1/fps (ADR-990).
//
// FixedStepClock used to hand out deltaTime = next instant - previous instant. That differs from
// 1/fps in the last bits, while a seek's replay, the cast trace and the test harness all step
// exactly 1/fps. The autonomous cast is chaotic enough to grow the difference: on Glowmere Valley 3
// a render from 0 was 0.7 mm from a seek of the same film at 6.28 s and up to 114 m by 168 s.

#include "core/grid_instant.hpp"
#include "core/time.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <vector>

using namespace avgen;

namespace {
// ADR-2383: where frame f of a clock started at `start` must be -- on the film's frame grid when the start is on it.
double expected(double start, double fps, int f) {
    const double n = std::round(start * fps);
    return std::abs(start * fps - n) <= 1.0e-6 ? (n + f) / fps : start + static_cast<double>(f) / fps;
}
} // namespace

TEST_CASE("the render's clock hands out exactly one step per frame", "[time][clock][adr990]") {
    for (const double fps : {24.0, 30.0, 59.94, 60.0, 120.0}) {
        for (const double start : {0.0, 12.5, 168.5}) {
            FixedStepClock clock(fps, start);
            const FrameTime first = clock.tick();
            CHECK(first.deltaTime == 0.0);
            CHECK(first.renderTime == expected(start, fps, 0));
            int differing = 0; // frames where the old delta (a difference of instants) was not 1/fps
            double previous = first.renderTime;
            for (int f = 1; f <= 20000; ++f) {
                const FrameTime t = clock.tick();
                REQUIRE(t.deltaTime == 1.0 / fps);
                REQUIRE(t.renderTime == expected(start, fps, f));
                REQUIRE(t.frameIndex == static_cast<std::uint64_t>(f));
                if (t.renderTime - previous != 1.0 / fps) {
                    ++differing;
                }
                previous = t.renderTime;
            }
            // The control: the old formula really does differ, so this case would have caught it.
            INFO("fps " << fps << " start " << start);
            CHECK(differing > 0);
        }
    }
}

TEST_CASE("a seek or a restart leaves the render's clock stepping exactly 1/fps", "[time][clock][adr990]") {
    FixedStepClock clock(60.0);
    clock.tick();
    clock.tick();
    clock.seek(90.25);
    for (int f = 1; f <= 600; ++f) {
        const FrameTime t = clock.tick();
        REQUIRE(t.deltaTime == 1.0 / 60.0);
        REQUIRE(t.renderTime == expected(90.25, 60.0, f));
    }
    clock.restartAt(10.0);
    const FrameTime again = clock.tick();
    CHECK(again.deltaTime == 0.0);
    CHECK(again.renderTime == 10.0);
    CHECK(clock.tick().deltaTime == 1.0 / 60.0);
}

TEST_CASE("a clock started on the frame grid steps on the film's own instants", "[time][clock][adr2383]") {
    // A pre-roll for a range at 2.8 s, 25 frames back: its start is 2.8 - 25/30 = 1.9666666666666663, a hair below
    // frame 59's 1.9666666666666666. Stepped as start + k/fps it read the timeline 1 ulp early on 22 of 30 frames -- at
    // "2.0 s" 1.9999999999999998, where a step key at 2.0 has not switched yet and floor(300 t) is 599, not 600: the
    // rocket's spawns differed from a render from 0 (test_particle_preroll_gpu). On the grid it is the same double.
    FixedStepClock full(30.0);
    std::vector<double> film;
    for (int f = 0; f < 120; ++f) {
        film.push_back(full.tick().renderTime);
    }
    FixedStepClock range(30.0);
    range.restartAt(frameInstant(2.8 - 25.0 / 30.0, 30.0, 0)); // a film's caller snaps its start; the clock hands it back
    int ulpOff = 0;
    for (int k = 0; k < 30; ++k) {
        const FrameTime t = range.tick();
        REQUIRE(t.renderTime == film[59 + k]);
        ulpOff += (2.8 - 25.0 / 30.0) + k / 30.0 != film[59 + k] ? 1 : 0;
    }
    CHECK(ulpOff > 0); // the old formula really is off on these frames, so the REQUIRE above can fail
    // A start off the grid keeps ADR-990's start + k/fps.
    FixedStepClock off(30.0);
    off.restartAt(0.0125);
    CHECK(off.tick().renderTime == 0.0125);
    CHECK(off.tick().renderTime == 0.0125 + 1.0 / 30.0);
}

TEST_CASE("restartAt(t) then tick returns t exactly, on or off the fps grid", "[fixed_step_clock][adr2383]") {
    for (const double fps : {24.0, 30.0, 60.0}) {
        for (const double t : {0.0, 0.0125, 1.0 / 3.0, 2.8, 2.8 - 25.0 / 30.0, 59.0 / 30.0, 7.0 / 24.0, 101.0 / 60.0}) {
            FixedStepClock clock(fps);
            clock.restartAt(t);
            const FrameTime first = clock.tick();
            REQUIRE(first.frameIndex == 0);
            REQUIRE(first.renderTime == t);
            clock.seek(t);
            REQUIRE(clock.current().renderTime == t);
        }
    }
}

// ADR-2531: a replay's instants are the clock's own doubles at an NTSC rate. `k * (1 / fps)` is a different double for
// thousands of frames there, so the control below is what the replay used to spell and would fail the equality.
TEST_CASE("A replay's grid instant is the film clock's instant, at the NTSC rates too", "[core][time][adr2531]") {
    for (const double fps : {30000.0 / 1001.0, 24000.0 / 1001.0, 60000.0 / 1001.0, 24.0, 30.0, 60.0}) {
        int oldSpellingDiffers = 0;
        for (std::uint64_t k = 0; k < 20000; ++k) {
            CHECK(gridInstant(k, fps) == frameInstant(0.0, fps, k));
            oldSpellingDiffers += static_cast<double>(k) * (1.0 / fps) != gridInstant(k, fps) ? 1 : 0;
        }
        INFO("fps " << fps << ": the old spelling differed on " << oldSpellingDiffers << " of 20000 frames");
        if (fps == 30000.0 / 1001.0 || fps == 60000.0 / 1001.0) {
            CHECK(oldSpellingDiffers > 1000);
        }
    }
}
