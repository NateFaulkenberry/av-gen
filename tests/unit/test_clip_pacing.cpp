// The clip player's pacing (ADR-2730 "Playback"): the frame the clock names, the decoder's read-on-or-reposition
// choice, and the ring of decoded frames. Pure logic; the player that uses it is tested in avgen_render_tests.

#include "ui/kit/clip_pacing.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <random>
#include <vector>

using namespace avgen::ui::kit;

namespace {

// Pumps at `hz` with up to `jitter` seconds of noise on each pump, for `seconds`; the frames a clip at `fps` shows.
std::vector<std::uint64_t> shown(double hz, double fps, double seconds, double jitter, std::uint32_t seed = 7) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> noise(-jitter, jitter);
    clip::PumpPeriod period;
    std::vector<std::uint64_t> out;
    double last = 0.0;
    const auto pumps = static_cast<int>(seconds * hz);
    for (int i = 1; i <= pumps; ++i) {
        const double now = i / hz + noise(rng);
        period.add(now - last);
        last = now;
        out.push_back(clip::frameAt(0, now, fps, period.seconds(), 100000));
    }
    return out;
}

struct Cadence {
    int repeats = 0; // a pump that showed the same frame as the one before
    int skips = 0;   // a pump that jumped over a frame
};
Cadence cadence(const std::vector<std::uint64_t>& frames) {
    Cadence c;
    for (std::size_t i = 1; i < frames.size(); ++i) {
        if (frames[i] == frames[i - 1]) {
            ++c.repeats;
        } else if (frames[i] > frames[i - 1] + 1) {
            ++c.skips;
        }
    }
    return c;
}

} // namespace

TEST_CASE("Clip pacing: a 60 fps clip on a 60 Hz display shows every frame once, through a pump's jitter", "[clip-pacing]") {
    // A pump lands on the clip's frame boundaries exactly when the rates match; reading the clock there makes each
    // half-millisecond of jitter a repeat and a skip (the choppiness the owner saw).
    const auto c = cadence(shown(60.0, 60.0, 3.0, 0.0008));
    CHECK(c.repeats == 0);
    CHECK(c.skips == 0);
}

TEST_CASE("Clip pacing: a 60 fps clip on a 120 Hz display changes frame every second pump, steadily", "[clip-pacing]") {
    const auto f = shown(120.0, 60.0, 3.0, 0.0008);
    const auto c = cadence(f);
    CHECK(c.skips == 0);
    // Exactly one repeat per frame: the cadence is 2,2,2..., never 1 then 3.
    int runs13 = 0;
    std::size_t run = 1;
    for (std::size_t i = 1; i < f.size(); ++i) {
        if (f[i] == f[i - 1]) {
            ++run;
        } else {
            if (run != 2 && i > 2) {
                ++runs13;
            }
            run = 1;
        }
    }
    CHECK(runs13 == 0);
}

TEST_CASE("Clip pacing: a 30 fps clip on a 60 Hz display holds each frame for two pumps", "[clip-pacing]") {
    const auto c = cadence(shown(60.0, 30.0, 3.0, 0.0008));
    CHECK(c.skips == 0);
}

TEST_CASE("Clip pacing: a slow display drops frames on the clip's clock and never slows the clip", "[clip-pacing]") {
    // 20 pumps a second (a loaded machine) on a 60 fps clip: 3 frames a pump, and after 3 s the playhead is at 180.
    clip::PumpPeriod period;
    std::uint64_t f = 0;
    double last = 0.0;
    for (int i = 1; i <= 60; ++i) {
        const double now = i / 20.0;
        period.add(now - last);
        last = now;
        const std::uint64_t next = clip::frameAt(0, now, 60.0, period.seconds(), 100000);
        CHECK(next >= f);
        f = next;
    }
    CHECK(f >= 179);
    CHECK(f <= 181);
}

TEST_CASE("Clip pacing: the frame for a time starts on the start frame and stops on the last", "[clip-pacing]") {
    CHECK(clip::frameAt(10, 0.0, 60.0, 1.0 / 60.0, 100) == 10);
    CHECK(clip::frameAt(10, 1.0, 60.0, 1.0 / 60.0, 100) == 70);
    CHECK(clip::frameAt(10, 100.0, 60.0, 1.0 / 60.0, 100) == 99);
    CHECK(clip::frameAt(0, 0.5, 0.0, 1.0 / 60.0, 100) == 0);
    CHECK(clip::frameAt(5, 0.5, 30.0, 1.0 / 60.0, 0) == 0);
}

TEST_CASE("Clip pacing: a pump period ignores stalls", "[clip-pacing]") {
    clip::PumpPeriod p;
    for (int i = 0; i < 100; ++i) {
        p.add(1.0 / 120.0);
    }
    p.add(0.8); // a stall
    p.add(0.0); // two pumps at once
    p.add(1.0 / 30.0); // one slow frame
    CHECK(p.seconds() > 1.0 / 125.0);
    CHECK(p.seconds() < 1.0 / 115.0);
    // A new rate (the window moved to a 60 Hz display) takes over within eight pumps.
    for (int i = 0; i < 8; ++i) {
        p.add(1.0 / 60.0);
    }
    CHECK(p.seconds() > 1.0 / 62.0);
    CHECK(p.seconds() < 1.0 / 58.0);
    CHECK(clip::PumpPeriod{}.seconds() > 0.0);
}

namespace {
std::vector<std::uint64_t> everyNth(std::uint64_t n, std::uint64_t frames) {
    std::vector<std::uint64_t> k;
    for (std::uint64_t f = 0; f < frames; f += n) {
        k.push_back(f);
    }
    return k;
}
} // namespace

TEST_CASE("Clip pacing: behind the clock the decoder shows late frames, then drops the frames nothing refers to, then "
          "goes to a keyframe ahead of the clock",
          "[clip-pacing]") {
    constexpr std::uint64_t kFrames = 1500;
    const auto keys = everyNth(100, kFrames); // a keyframe every 100 frames (the owner's clip has one every 117)
    const clip::DecoderCosts fast{0.002, 0.0006, 0.05}; // quiet: 2 ms a frame, 50 ms a reposition
    const clip::DecoderCosts slow{0.040, 0.012, 0.60};  // heavily loaded: 25 frames a second, 80 dropping
    const clip::DecoderCosts stuck{0.080, 0.030, 1.00}; // dropping is still slower than the clock
    // On time, or ahead within the read-ahead: every frame.
    auto s = clip::planPlaying(50, 50, 60.0, fast, keys, kFrames);
    CHECK_FALSE(s.seek);
    CHECK_FALSE(s.dropDisposable);
    s = clip::planPlaying(53, 50, 60.0, fast, keys, kFrames);
    CHECK_FALSE(s.seek);
    CHECK_FALSE(s.dropDisposable);
    // A few frames behind: every frame still, shown a moment late.
    s = clip::planPlaying(45, 50, 60.0, slow, keys, kFrames);
    CHECK_FALSE(s.seek);
    CHECK_FALSE(s.dropDisposable);
    // Twenty behind: read on dropping disposable frames; the old rule repositioned after eight, restarting a whole group
    // of pictures back and falling further behind.
    s = clip::planPlaying(30, 50, 60.0, slow, keys, kFrames);
    CHECK_FALSE(s.seek);
    CHECK(s.dropDisposable);
    // A whole second behind with a fast decoder (a long stall): it catches up reading on in a few milliseconds.
    s = clip::planPlaying(100, 160, 60.0, fast, keys, kFrames);
    CHECK_FALSE(s.seek);
    CHECK(s.dropDisposable);
    // A second behind with a decoder that drops but still gains slowly (80 clip frames a second against 60): more than
    // a quarter second to catch up, so land on the first keyframe the clock has not passed once the reposition is done
    // (0.6 s + a frame = 37 frames ahead of 160: frame 200).
    s = clip::planPlaying(100, 160, 60.0, slow, keys, kFrames);
    CHECK(s.seek);
    CHECK(s.seekTo == 200);
    CHECK_FALSE(s.dropDisposable);
    s = clip::planPlaying(130, 190, 60.0, stuck, keys, kFrames); // 1 s + 2 frames = 62 ahead of 190: frame 300
    CHECK(s.seek);
    CHECK(s.seekTo == 300);
    // No keyframe left: the clock's frame ahead, whatever it costs; never past the last frame.
    s = clip::planPlaying(1380, 1450, 60.0, slow, keys, kFrames);
    CHECK(s.seek);
    CHECK(s.seekTo == 1450 + 37);
    s = clip::planPlaying(1400, 1470, 60.0, stuck, keys, kFrames);
    CHECK(s.seekTo == 1499);
    // Past the clock (it jumped back): reposition on the clock's frame.
    s = clip::planPlaying(80, 50, 60.0, fast, keys, kFrames);
    CHECK(s.seek);
    CHECK(s.seekTo == 50);
}

namespace {

// A decoder against a 60 fps clip with a keyframe every `gop` frames and a reference frame every 4th (the rest
// disposable B-frames), pumped at 60 Hz for `seconds`, choosing by planPlaying. Decoding a frame costs `decodeMs`
// (passing over a disposable one, `skipMs`); a reposition costs `seekMs` plus a decode for every reference frame from
// the keyframe at or before its frame. Returns the frames shown, the longest run of pumps with no new picture, and how
// far the last frame shown was behind the clock.
struct Played {
    int shown = 0;
    int longestHold = 0;
    std::int64_t lag = 0;
};
Played simulate(double decodeMs, double skipMs, double seekMs, std::uint64_t gop, double seconds) {
    const double fps = 60.0;
    const std::uint64_t frames = 100000;
    const auto keys = everyNth(gop, frames);
    const auto reference = [&](std::uint64_t f) { return f % gop == 0 || f % 4 == 0; };
    double decoderAt = 0.0; // ms: when the decoder is free
    std::uint64_t next = 0;
    clip::DecoderCosts costs{};
    std::vector<std::pair<std::uint64_t, double>> ready; // frame, ms it is ready
    Played out;
    std::uint64_t lastShown = 0;
    bool any = false;
    int hold = 0;
    const int pumps = static_cast<int>(seconds * 60.0);
    clip::PumpPeriod period;
    std::uint64_t want = 0;
    for (int p = 1; p <= pumps; ++p) {
        const double now = p * 1000.0 / 60.0;
        period.add(1.0 / 60.0);
        want = clip::frameAt(0, now / 1000.0, fps, period.seconds(), frames);
        // The decoder works until it reaches the pump's time, or the read-ahead limit.
        while (decoderAt < now && next <= want + clip::kAhead) {
            const auto step = clip::planPlaying(next, want, fps, costs, keys, frames);
            if (step.seek) {
                const std::uint64_t key = step.seekTo - step.seekTo % gop;
                double cost = seekMs;
                for (std::uint64_t f = key; f <= step.seekTo; ++f) {
                    cost += reference(f) || f == step.seekTo ? decodeMs : skipMs;
                }
                costs.seekSeconds = cost / 1000.0;
                decoderAt += cost;
                ready.emplace_back(step.seekTo, decoderAt);
                next = step.seekTo + 1;
                continue;
            }
            // One read: every frame, or on to the next reference frame.
            const std::uint64_t from = next;
            double cost = 0.0;
            while (step.dropDisposable && !reference(next)) {
                cost += skipMs;
                ++next;
            }
            cost += decodeMs;
            decoderAt += cost;
            ready.emplace_back(next, decoderAt);
            ++next;
            double& c = step.dropDisposable ? costs.dropSeconds : costs.frameSeconds;
            c = cost / 1000.0 / static_cast<double>(next - from);
        }
        decoderAt = std::max(decoderAt, now - 1000.0 / 60.0); // an idle decoder does not bank time
        // The pump shows the newest ready frame the clock has reached.
        std::uint64_t best = 0;
        bool have = false;
        for (const auto& [f, at] : ready) {
            if (at <= now && f <= want && (!have || f > best)) {
                best = f;
                have = true;
            }
        }
        std::erase_if(ready, [&](const auto& r) { return r.second <= now && r.first <= want; });
        if (have && (!any || best != lastShown)) {
            ++out.shown;
            lastShown = best;
            any = true;
            hold = 0;
        } else {
            out.longestHold = std::max(out.longestHold, ++hold);
        }
    }
    out.lag = static_cast<std::int64_t>(want) - static_cast<std::int64_t>(lastShown);
    return out;
}

} // namespace

TEST_CASE("Clip pacing: a decoder that keeps up shows every frame; a slow one drops frames on the clock and keeps the "
          "picture moving",
          "[clip-pacing]") {
    // Quiet: 2 ms a frame. Every frame, on time.
    const auto q = simulate(2.0, 0.1, 40.0, 117, 5.0);
    CHECK(q.shown >= 298);
    CHECK(q.longestHold <= 1);
    // Just slower than the clip (17.5 ms a frame against 16.7): it drops a few disposable frames now and then.
    const auto n = simulate(17.5, 0.2, 60.0, 117, 5.0);
    INFO("17.5 ms: " << n.shown << " shown, longest hold " << n.longestHold << " pumps, lag " << n.lag);
    CHECK(n.shown >= 200);
    CHECK(n.longestHold <= 6);
    CHECK(n.lag <= 30);
    // A heavily loaded machine (40 ms a frame, the bench's worst): the reference frames, on the clock.
    const auto s = simulate(40.0, 0.5, 200.0, 117, 5.0);
    INFO("40 ms: " << s.shown << " shown, longest hold " << s.longestHold << " pumps, lag " << s.lag);
    CHECK(s.shown >= 60);
    CHECK(s.longestHold <= 30);
    CHECK(s.lag <= 30);
}

TEST_CASE("Clip pacing: the frame ring gives the newest frame the clock has reached and frees what it passed",
          "[clip-pacing]") {
    clip::FrameRing ring(4);
    const auto fill = [&](std::uint64_t index, std::uint64_t gen) {
        const int s = ring.acquire();
        REQUIRE(s >= 0);
        ring.slot(s).pixels.assign(16, static_cast<std::uint8_t>(index));
        ring.publish(s, index, gen);
        return s;
    };
    fill(10, 1);
    fill(11, 1);
    fill(12, 1);
    CHECK(ring.ready() == 3);
    // Nothing at or before frame 9.
    CHECK(ring.take(9, 1) == -1);
    std::size_t dropped = 0;
    const int t = ring.take(11, 1, &dropped);
    REQUIRE(t >= 0);
    CHECK(ring.slot(t).index == 11);
    CHECK(dropped == 1);          // frame 10 was passed by the clock and never shown
    CHECK(ring.ready() == 1);     // 12 waits for its time
    fill(13, 1);
    fill(14, 1);
    CHECK_FALSE(ring.hasFree());  // 12, 13 and 14 wait, and 11 is still held for upload
    CHECK(ring.acquire() == -1);
    ring.release(t);
    CHECK(ring.hasFree());
    // A jump: frames of the old generation are never shown.
    fill(40, 2);
    const int u = ring.take(1000, 2, &dropped);
    REQUIRE(u >= 0);
    CHECK(ring.slot(u).index == 40);
    CHECK(dropped == 0);
    CHECK(ring.ready() == 0);     // 12, 13 and 14 (generation 1) went with the jump
    ring.release(u);
    // clear frees ready frames, not the one a thread holds.
    const int w = ring.acquire();
    fill(41, 2);
    ring.clear();
    CHECK(ring.ready() == 0);
    ring.abandon(w);
    CHECK(ring.ready(2) == 0);
    // The buffers are reused, not reallocated.
    const int a = ring.acquire();
    ring.slot(a).pixels.resize(1 << 20);
    const auto* p = ring.slot(a).pixels.data();
    ring.publish(a, 50, 3);
    const int b = ring.take(50, 3);
    CHECK(b == a);
    ring.release(b);
    int again = -1;
    for (std::size_t i = 0; i < ring.size(); ++i) {
        const int s = ring.acquire();
        if (s == a) {
            again = s;
        }
    }
    REQUIRE(again == a);
    CHECK(ring.slot(again).pixels.data() == p);
}

// ---- the sound (ADR-3379) ----

namespace {

struct Followed {
    double worst = 0.0; // the largest part between sound and picture after the first two seconds
    int shifts = 0;
    bool wholePeriods = true;
};

// 100 s of pumps at 60 Hz with a sound that runs at `rate` of the clock and is read in `buffer`-second steps.
Followed follow(double rate, double buffer) {
    clip::SoundFollow f;
    const double dt = 1.0 / 60.0;
    double correction = 0.0;
    Followed out;
    for (int i = 1; i <= 6000; ++i) {
        const double t = i * dt;
        const double sound = t * rate;
        const double seen = std::floor(sound / buffer) * buffer + buffer * 0.5; // a device's position moves in steps
        const double shift = f.update(seen - (t + correction), dt, dt);
        if (shift != 0.0) {
            ++out.shifts;
            out.wholePeriods = out.wholePeriods && std::abs(shift / dt - std::round(shift / dt)) < 1e-9;
            correction += shift;
        }
        if (t > 2.0) {
            out.worst = std::max(out.worst, std::abs(sound - (t + correction)));
        }
    }
    return out;
}

} // namespace

TEST_CASE("Clip pacing: the picture follows a sound that runs fast or slow, by whole pumps", "[clip-pacing][clip-sound]") {
    for (const double rate : {1.002, 0.998, 1.0005, 0.9995}) {
        for (const double buffer : {0.0107, 0.0427}) {
            INFO("sound at " << rate << " of the clock, in " << buffer * 1000.0 << " ms steps");
            const Followed r = follow(rate, buffer);
            CHECK(r.worst < 0.045);
            CHECK(r.wholePeriods);
            // 100 s of drift, a pump at a time, and no more than that.
            CHECK(r.shifts >= static_cast<int>(std::abs(rate - 1.0) * 100.0 * 60.0) - 3);
            CHECK(r.shifts <= static_cast<int>(std::abs(rate - 1.0) * 100.0 * 60.0) + 3);
        }
    }
    const Followed level = follow(1.0, 0.0107); // the same rate: nothing to correct
    CHECK(level.shifts == 0);
}
