// ADR-3359: the live beat follower on its own.
#include "control/live_beat.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <random>

using avgen::control::advanceLiveBeat;
using avgen::control::LiveBeat;
using avgen::control::LiveBeatInput;
using Catch::Approx;

TEST_CASE("live beat: the shown tempo is steady under a clock's jitter and follows a real change",
          "[live-tempo][adr3359]") {
    LiveBeat beat;
    LiveBeatInput in;
    in.dt = 1.0 / 60.0;
    in.clockPresent = true;
    std::mt19937 random(7);
    std::uniform_real_distribution<double> jitter(-0.45, 0.45);
    const auto run = [&](double bpm, int frames) {
        int changes = 0;
        for (int i = 0; i < frames; ++i) {
            const double before = beat.shownBpm;
            in.clockBpm = bpm + jitter(random);
            advanceLiveBeat(beat, in);
            changes += beat.shownBpm != before ? 1 : 0;
        }
        return changes;
    };
    run(120.0, 300);
    CHECK(beat.shownBpm == Approx(120.0).margin(0.25));
    CHECK(run(120.0, 3000) <= 1);
    run(96.0, 1);
    CHECK(beat.shownBpm == Approx(96.0).margin(0.5));
}

TEST_CASE("live beat: the position never goes backwards unless the clock relocates", "[live-tempo][adr3359]") {
    LiveBeat beat;
    LiveBeatInput in;
    in.dt = 1.0 / 60.0;
    in.clockPresent = true;
    in.clockPlaced = true;
    in.clockBpm = 150.0;
    std::mt19937 random(11);
    std::uniform_real_distribution<double> jitter(-0.05, 0.05);
    double last = 0.0;
    int pulses = 0;
    for (int i = 0; i < 600; ++i) {
        in.clockPosition = i / 24.0 + jitter(random);
        pulses += advanceLiveBeat(beat, in) ? 1 : 0;
        CHECK(beat.position >= last);
        last = beat.position;
    }
    CHECK(pulses == 25);
    in.relocations = 1;
    in.clockPosition = 8.0;
    CHECK(advanceLiveBeat(beat, in));
    CHECK(beat.position == Approx(8.0));
}
