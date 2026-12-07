// ADR-2235 (settle fix): the particle pre-roll's planner answers from an emission table, not a scan.
//
// `ParticlePreRoll::settleStart` walks back one frame at a time and, at each step, asks every exact system whether a
// track emits anywhere in the lifetime before it. That was a Track::evaluate scan of the whole window per step; on
// Neon Dreams mid-song (a range at 45.8 s) the plan did not finish in over an hour. The planner now builds one table of
// the track's frames and answers each window from a prefix sum. These cases hold it to the scan it replaced (the scan
// is kept here, verbatim, as the reference) and to a time budget. No GPU: the planner is a function of tracks.

#include "app/render_job.hpp"
#include "params/timeline.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

using namespace avgen;
using app::ParticlePreRoll;

namespace {

// The planner before the fix, verbatim.
bool refEmitsOnFrame(const params::Track& t, double at, double step) {
    for (const params::Key& k : t.keys) {
        if (k.value[0] > 0.0f && k.time >= at - 0.5 * step && k.time < at + 0.5 * step) {
            return true;
        }
    }
    return t.evaluate(at)[0] > 0.0f;
}
bool refEmitsWithin(const params::Track& t, double a, double b, double step) {
    a = std::max(0.0, a);
    for (const params::Key& k : t.keys) {
        if (k.value[0] > 0.0f && k.time >= a && k.time < b) {
            return true;
        }
    }
    for (double x = a; x < b; x += step) {
        if (t.evaluate(x)[0] > 0.0f) {
            return true;
        }
    }
    return false;
}
double refSettleStart(const ParticlePreRoll& p, double candidate, double fps) {
    const double step = 1.0 / fps;
    double s = candidate;
    for (int guard = 0; guard < 100000 && s > 0.0; ++guard) {
        bool moved = false;
        for (const auto& e : p.exact) {
            for (const params::Track* t : e.tracks) {
                if (refEmitsOnFrame(*t, s, step)) {
                    s -= step;
                    moved = true;
                } else if (refEmitsWithin(*t, s - e.life, s, step)) {
                    s -= step;
                    moved = true;
                }
                if (moved) {
                    break;
                }
            }
            if (moved) {
                break;
            }
        }
        if (!moved) {
            return s;
        }
    }
    return std::max(0.0, s);
}

params::Key key(double time, float value, params::KeyInterp interp = params::KeyInterp::Linear) {
    params::Key k;
    k.time = time;
    k.value[0] = value;
    k.interp = interp;
    return k;
}

// A burst track: zero, with one-frame pulses (a pulse is three keys, so it falls between two samples when it is
// narrower than a frame, which is what Neon Dreams' fireworks do).
params::Track pulses(const std::vector<double>& at, double width, params::KeyInterp interp = params::KeyInterp::Linear) {
    params::Track t;
    t.target = "particles/x/burst";
    t.keys.push_back(key(0.0, 0.0f, interp));
    for (const double a : at) {
        t.keys.push_back(key(a - 1.0e-4, 0.0f, interp));
        t.keys.push_back(key(a, 40.0f, interp));
        t.keys.push_back(key(a + width, 0.0f, interp));
    }
    std::sort(t.keys.begin(), t.keys.end(), [](const params::Key& l, const params::Key& r) { return l.time < r.time; });
    return t;
}

std::uint64_t lcg(std::uint64_t& s) {
    s = s * 6364136223846793005ull + 1442695040888963407ull;
    return s >> 33;
}

ParticlePreRoll planFor(const std::vector<params::Track>& tracks, double life) {
    ParticlePreRoll p;
    for (const params::Track& t : tracks) {
        p.exact.push_back({life, {&t}});
    }
    return p;
}

} // namespace

TEST_CASE("the pre-roll planner settles a start exactly as the scan it replaced did", "[adr2235][settle]") {
    SECTION("pulses between samples, on samples, and on the frame grid") {
        for (const double fps : {24.0, 30.0, 60.0}) {
            std::vector<params::Track> tracks;
            tracks.push_back(pulses({2.8065, 14.5, 14.5 + 1.0 / fps, 31.0}, 0.01));
            tracks.push_back(pulses({5.0, 5.0 + 0.5 / fps, 22.25, 40.0}, 0.2));
            tracks.push_back(pulses({10.0, 11.0, 12.0, 13.0, 14.0, 15.0}, 1.0 / fps));
            for (const double life : {0.4, 1.5, 4.0, 7.3}) {
                const ParticlePreRoll plan = planFor(tracks, life);
                for (const double candidate : {58.9667, 45.8, 45.8 - 3.0, 30.0, 16.0, 12.55, 9.99, 3.3, 1.0, 0.0}) {
                    const double want = refSettleStart(plan, candidate, fps);
                    const double got = plan.settleStart(candidate, fps);
                    INFO("fps " << fps << " life " << life << " candidate " << candidate);
                    CHECK(got == want);
                }
            }
        }
    }
    SECTION("stepped, held and smooth tracks, and a rate that is on for a stretch") {
        std::vector<params::Track> tracks;
        for (const params::KeyInterp interp : {params::KeyInterp::Step, params::KeyInterp::Linear}) {
            params::Track t;
            t.target = "particles/y/spawnRate";
            t.keys = {key(0.0, 0.0f, interp), key(8.0, 0.0f, interp), key(8.0, 30.0f, interp), key(11.0, 30.0f, interp),
                      key(11.5, 0.0f, interp), key(33.0, 0.0f, interp), key(36.0, 12.0f, interp), key(38.0, 0.0f, interp)};
            tracks.push_back(t);
        }
        for (const double fps : {30.0, 60.0}) {
            for (const double life : {0.25, 3.0, 9.0, 40.0}) {
                const ParticlePreRoll plan = planFor(tracks, life);
                for (double candidate = 0.5; candidate < 60.0; candidate += 2.337) {
                    INFO("fps " << fps << " life " << life << " candidate " << candidate);
                    CHECK(plan.settleStart(candidate, fps) == refSettleStart(plan, candidate, fps));
                }
            }
        }
    }
    SECTION("random tracks, many systems") {
        std::uint64_t seed = 0x2235;
        for (int round = 0; round < 12; ++round) {
            std::vector<params::Track> tracks;
            const int count = 3 + static_cast<int>(lcg(seed) % 6);
            for (int i = 0; i < count; ++i) {
                std::vector<double> at;
                const int n = 1 + static_cast<int>(lcg(seed) % 8);
                for (int k = 0; k < n; ++k) {
                    at.push_back(static_cast<double>(lcg(seed) % 9000) / 100.0 + 0.5);
                }
                tracks.push_back(pulses(at, static_cast<double>(lcg(seed) % 8) / 100.0 + 0.001));
            }
            const double fps = round % 2 == 0 ? 30.0 : 60.0;
            const double life = 0.3 + static_cast<double>(lcg(seed) % 700) / 100.0;
            const ParticlePreRoll plan = planFor(tracks, life);
            for (int c = 0; c < 6; ++c) {
                const double candidate = static_cast<double>(lcg(seed) % 9500) / 100.0;
                INFO("round " << round << " fps " << fps << " life " << life << " candidate " << candidate);
                CHECK(plan.settleStart(candidate, fps) == refSettleStart(plan, candidate, fps));
            }
        }
    }
}

TEST_CASE("a mid-song plan over a Neon-Dreams-sized scene finishes in well under a second", "[adr2235][settle]") {
    // 88 systems, a burst track each, a pulse every few seconds through a 3-minute song, lifetimes of several seconds:
    // the shape of the scene on which the scan never finished. The first start is Neon Dreams' flyer still, the second
    // its reveal.
    std::vector<params::Track> tracks;
    std::uint64_t seed = 88;
    for (int i = 0; i < 88; ++i) {
        std::vector<double> at;
        for (double t = 1.0 + static_cast<double>(lcg(seed) % 300) / 100.0; t < 180.0;
             t += 2.0 + static_cast<double>(lcg(seed) % 600) / 100.0) {
            at.push_back(t);
        }
        tracks.push_back(pulses(at, 1.0 / 30.0));
    }
    const ParticlePreRoll plan = planFor(tracks, 9.0);
    for (const double start : {45.8, 58.966667}) {
        const auto began = std::chrono::steady_clock::now();
        const double settled = plan.settleStart(start - 9.0, 30.0);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        INFO("start " << start << " settled " << settled << " in " << seconds << " s");
        CHECK(seconds < 1.0);
        CHECK(settled >= 0.0);
        CHECK(settled <= start - 9.0);
    }
}
