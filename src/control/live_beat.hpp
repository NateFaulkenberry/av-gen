#pragma once

// The live beat clock (ADR-3359). While live, the beat is a position that moves at the current tempo: a MIDI clock's
// when one has a tempo, otherwise the transport's. Following a clock it is drawn onto the clock's ticks, so a clock
// that arrives, goes away or jitters never makes it jump or beat twice; only a relocation (Start, Continue, song
// position) or the player saying where beat 1 is moves it.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace avgen::control {

struct LiveBeatInput {
    double dt = 0.0;               // seconds since the previous frame
    double transportBpm = 120.0;
    bool clockPresent = false;     // clocks are arriving and give a tempo (running or not)
    double clockBpm = 0.0;
    bool clockPlaced = false;      // running, with a tick received: its position means something
    double clockPosition = 0.0;    // beats
    std::uint64_t relocations = 0; // grows when the clock's position was set from outside
    double sinceTickSeconds = 0.0;
};

struct LiveBeat {
    bool started = false;
    bool following = false;
    double position = 0.0; // beats; 0 is beat 1 of bar 1
    double offset = 0.0;   // whole beats between the clock's position and this one
    std::uint64_t relocations = 0;
    std::int64_t lastPulsed = -1;
    bool fromClock = false;
    double shownBpm = 0.0;    // the tempo to display and publish: steady under jitter
    double smoothedBpm = 0.0;
};

// The share of the tempo at which a difference from the clock's ticks is taken up.
inline constexpr double kLiveBeatSlew = 0.25;

// Moves the beat one frame. Returns true when a beat lands on this frame.
inline bool advanceLiveBeat(LiveBeat& s, const LiveBeatInput& in) {
    const bool present = in.clockPresent && in.clockBpm > 0.0;
    const double bpm = present ? in.clockBpm : in.transportBpm;
    s.fromClock = present;

    const auto tenth = [](double v) { return std::round(v * 10.0) / 10.0; };
    if (!present) {
        s.shownBpm = bpm;
        s.smoothedBpm = 0.0;
    } else if (s.smoothedBpm <= 0.0 || std::abs(bpm - s.smoothedBpm) > 2.0) {
        s.smoothedBpm = bpm;
        s.shownBpm = tenth(bpm);
    } else {
        s.smoothedBpm += (bpm - s.smoothedBpm) * std::min(1.0, in.dt);
        const double whole = std::round(s.smoothedBpm);
        if (std::abs(s.smoothedBpm - s.shownBpm) > 0.25) {
            s.shownBpm = tenth(s.smoothedBpm);
        } else if (std::abs(s.smoothedBpm - whole) < 0.1 && std::abs(s.smoothedBpm - s.shownBpm) > 0.15) {
            s.shownBpm = whole;
        }
    }

    const double step = s.started ? std::max(in.dt, 0.0) * bpm / 60.0 : 0.0;
    s.started = true;
    // Ticks that stopped arriving hold the clock's position still: do not follow it then.
    const bool follow = present && in.clockPlaced && in.sinceTickSeconds <= std::max(0.06, 2.5 * 60.0 / (bpm * 24.0));
    const bool relocated = follow && in.relocations != s.relocations;
    double next = s.position + step;
    if (relocated) {
        s.relocations = in.relocations;
        s.offset = 0.0;
        next = in.clockPosition;
    } else if (follow) {
        if (!s.following) {
            s.offset = std::round(next - in.clockPosition);
        }
        const double error = in.clockPosition + s.offset - next;
        const double most = step * kLiveBeatSlew;
        next += std::clamp(error, -most, most);
    }
    s.following = follow;
    s.position = next;

    const auto beat = static_cast<std::int64_t>(std::floor(next + 1e-9));
    if (relocated) {
        s.lastPulsed = beat;
        return next - static_cast<double>(beat) < 0.1;
    }
    if (beat > s.lastPulsed) {
        s.lastPulsed = beat;
        return true;
    }
    return false;
}

} // namespace avgen::control
