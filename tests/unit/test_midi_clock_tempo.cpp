// ADR-3359: the tempo read off a MIDI clock that does not arrive evenly. Made-up, stamped clocks fed to the tracker and
// read once a frame into the live beat, as the app does. The number checked is the one that goes on the screen.
#include "control/live_beat.hpp"
#include "control/midi_clock.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <random>
#include <vector>

using namespace avgen::control;

namespace {

struct Clocks {
    std::function<double(int)> bpm; // the sender's tempo at its k-th tick
    double jitterMs = 0.0;          // each stamp this much early or late, at most
    int burst = 0;                  // now and then this many ticks arrive together, with the last one's stamp
    int lose = -1;                  // this tick never arrives
    int silence = -1;               // the clock stops for a second before this tick
    int ticks = 1920;
    unsigned seed = 1;
};

struct Reading {
    int tick = 0;       // ticks the sender has sent
    double sent = 0.0;  // its tempo then
    double shown = 0.0; // the number on the screen
    double slip = 0.0;  // beats between the live beat's position and the ticks received
};

// `LiveBeatInput` as the engine fills it (the shown number where the follower takes one).
template <class Input, class Tracker> void takeShown(Input& in, const Tracker& tracker) {
    if constexpr (requires { in.clockShownBpm = tracker.shownBpm(); }) {
        in.clockShownBpm = tracker.shownBpm();
    }
}

std::vector<Reading> run(const Clocks& c) {
    std::mt19937 random(c.seed);
    std::uniform_real_distribution<double> late(-c.jitterMs * 1e6, c.jitterMs * 1e6);
    std::uniform_int_distribution<int> apart(100, 200);
    std::vector<double> stamps;
    double t = 1e9;
    for (int k = 0; k < c.ticks; ++k) {
        t += 60e9 / (c.bpm(k) * 24.0) + (k == c.silence ? 1e9 : 0.0);
        stamps.push_back(t + late(random));
    }
    if (c.burst > 0) {
        for (int k = 250; k + c.burst < c.ticks; k += apart(random)) {
            for (int j = 0; j < c.burst; ++j) {
                stamps[static_cast<std::size_t>(k + j)] = stamps[static_cast<std::size_t>(k + c.burst - 1)];
            }
        }
    }
    MidiClockTracker tracker;
    LiveBeat beat;
    std::vector<Reading> out;
    std::size_t next = 0;
    double received = 0.0;
    for (std::int64_t frame = 60; next < stamps.size(); ++frame) {
        const auto now = static_cast<std::uint64_t>(static_cast<double>(frame) * 1e9 / 60.0);
        for (; next < stamps.size() && stamps[next] <= static_cast<double>(now); ++next) {
            if (static_cast<int>(next) == c.lose) {
                continue;
            }
            MidiMessage m;
            m.kind = MidiKind::Clock;
            m.timestampNs = static_cast<std::uint64_t>(stamps[next]);
            tracker.feed(m, now);
            received += 1.0;
        }
        tracker.advance(now);
        LiveBeatInput in;
        in.dt = 1.0 / 60.0;
        in.clockPresent = tracker.present();
        in.clockBpm = tracker.bpm();
        takeShown(in, tracker);
        in.clockPlaced = tracker.placed();
        in.clockPosition = tracker.position();
        in.relocations = tracker.relocations();
        in.sinceTickSeconds = tracker.sinceTickSeconds();
        static_cast<void>(advanceLiveBeat(beat, in));
        if (in.clockPresent) { // without a clock the number is the transport's
            const int k = static_cast<int>(next) - 1;
            out.push_back({k, c.bpm(k), beat.shownBpm, beat.position - beat.offset - (received - 1.0) / 24.0});
        }
    }
    return out;
}

struct Steadiness {
    double worst = 0.0; // BPM from the sender's
    int changes = 0;    // times the number changed
};

Steadiness steadiness(const std::vector<Reading>& readings, int from) {
    Steadiness s;
    double last = -1.0;
    for (const Reading& r : readings) {
        if (r.tick < from) {
            continue;
        }
        s.worst = std::max(s.worst, std::abs(r.shown - r.sent));
        s.changes += last >= 0.0 && r.shown != last ? 1 : 0;
        last = r.shown;
    }
    return s;
}

std::function<double(int)> at(double bpm) {
    return [bpm](int) { return bpm; };
}

constexpr int kSettled = 8 * 24;

void checkSteady(int burst, int lose) {
    for (const double bpm : {60.0, 90.0, 150.0, 200.0}) {
        for (const double jitter : {1.0, 2.0, 5.0}) {
            for (unsigned seed = 1; seed <= 3; ++seed) {
                const Steadiness s = steadiness(
                    run({.bpm = at(bpm), .jitterMs = jitter, .burst = burst, .lose = lose, .seed = seed}), kSettled);
                INFO(bpm << " BPM, +-" << jitter << " ms, seed " << seed << ": out by " << s.worst << ", " << s.changes
                         << " changes");
                CHECK(s.worst <= 0.5);
                CHECK(s.changes <= 1);
            }
        }
    }
}

} // namespace

TEST_CASE("clock tempo: a jittering clock is shown steady", "[midi][clock-tempo][adr3359]") { checkSteady(0, -1); }

TEST_CASE("clock tempo: ticks that arrive late and together do not move the number", "[midi][clock-tempo][adr3359]") {
    checkSteady(5, -1);
}

TEST_CASE("clock tempo: a lost tick does not move the number", "[midi][clock-tempo][adr3359]") { checkSteady(0, 960); }

TEST_CASE("clock tempo: after a second's silence the number comes back as it was, or follows a new tempo",
          "[midi][clock-tempo][adr3359]") {
    constexpr int kAt = 960;
    for (const double jitter : {1.0, 5.0}) {
        for (unsigned seed = 1; seed <= 3; ++seed) {
            const Steadiness same = steadiness(
                run({.bpm = at(150.0), .jitterMs = jitter, .silence = kAt, .seed = seed}), kSettled);
            INFO("+-" << jitter << " ms, seed " << seed << ": out by " << same.worst << ", " << same.changes);
            CHECK(same.worst <= 0.5);
            CHECK(same.changes <= 1);
            const auto other = run({.bpm = [](int k) { return k < kAt ? 150.0 : 96.0; }, .jitterMs = jitter,
                                    .silence = kAt, .seed = seed});
            CHECK(steadiness(other, kAt + 4 * 24).worst <= 0.5);
        }
    }
}

TEST_CASE("clock tempo: a change of tempo is followed within three beats", "[midi][clock-tempo][adr3359]") {
    constexpr int kAt = 600;
    for (const auto& [from, to] : {std::pair{150.0, 180.0}, std::pair{150.0, 100.0}, std::pair{120.0, 126.0},
                                   std::pair{150.0, 153.0}, std::pair{90.0, 91.0}, std::pair{200.0, 60.0},
                                   std::pair{60.0, 200.0}}) {
        for (const double jitter : {1.0, 5.0}) {
            for (unsigned seed = 1; seed <= 3; ++seed) {
                const auto readings = run({.bpm = [from = from, to = to](int k) { return k < kAt ? from : to; },
                                           .jitterMs = jitter, .ticks = 1400, .seed = seed});
                const double near = std::max(0.5, 0.1 * std::abs(to - from)); // nine tenths of the way
                int last = kAt;
                for (const Reading& r : readings) {
                    if (r.tick >= kAt && std::abs(r.shown - to) > near) {
                        last = r.tick;
                    }
                }
                const double beats = (last - kAt) / 24.0;
                INFO(from << " to " << to << ", +-" << jitter << " ms, seed " << seed << ": " << beats << " beats");
                CHECK(beats <= 3.0);
                CHECK(std::abs(readings.back().shown - to) <= 0.5);
            }
        }
    }
}

TEST_CASE("clock tempo: a ramp is followed closely and lands on the new tempo", "[midi][clock-tempo][adr3359]") {
    constexpr int kAt = 600;
    constexpr int kOver = 16 * 24;
    struct Ramp {
        double from, to, most; // the furthest the number may fall behind on the way
    };
    for (const Ramp r : {Ramp{120.0, 124.0, 1.5}, Ramp{120.0, 140.0, 3.5}, Ramp{150.0, 100.0, 6.0}}) {
        for (const double jitter : {1.0, 5.0}) {
            const auto tempo = [r](int k) {
                return r.from + (r.to - r.from) * std::clamp((k - kAt) / static_cast<double>(kOver), 0.0, 1.0);
            };
            const auto readings = run({.bpm = tempo, .jitterMs = jitter, .ticks = kAt + kOver + 600});
            double behind = 0.0;
            for (const Reading& x : readings) {
                if (x.tick >= kAt + 48 && x.tick < kAt + kOver) {
                    behind = std::max(behind, std::abs(x.shown - x.sent));
                }
            }
            INFO(r.from << " to " << r.to << ", +-" << jitter << " ms: " << behind << " behind at most");
            CHECK(behind <= r.most);
            CHECK(std::abs(readings.back().shown - r.to) <= 0.5);
        }
    }
}

TEST_CASE("clock tempo: the beat does not drift from the ticks", "[midi][clock-tempo][adr3359]") {
    for (const double jitter : {1.0, 5.0}) {
        const auto readings = run({.bpm = at(150.0), .jitterMs = jitter, .burst = 5, .ticks = 9600});
        double worst = 0.0;
        for (const Reading& r : readings) {
            if (r.tick >= kSettled) {
                worst = std::max(worst, std::abs(r.slip));
            }
        }
        INFO("+-" << jitter << " ms: " << worst << " beats at most, " << readings.back().slip << " at the end");
        CHECK(worst <= 0.25);
        CHECK(std::abs(readings.back().slip) <= 0.08);
    }
}
