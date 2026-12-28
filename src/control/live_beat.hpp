#pragma once

// The live beat clock (ADR-3359). While live, the beat is a position that moves at the current tempo: a MIDI clock's
// when one has a tempo, otherwise the transport's. Following a clock it is drawn onto the clock's ticks, so a clock
// that arrives, goes away or jitters never makes it jump or beat twice; only a relocation (Start, Continue, song
// position) or the player saying where beat 1 is moves it. A player's mark on a followed clock moves it by whole beats,
// so it stays on the clock's ticks.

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
    // A mark made since the previous frame: 0 says now is beat 1 of a bar, n says now is n beats after the last
    // such mark. Negative: none.
    int mark = -1;
    int downbeat = 0; // the meter's: the beat on which bar 1 begins
    int beatsPerBar = 4;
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
    double markedBar = 0.0;   // where the last mark of beat 1 put the position
    double sincePulse = 1e9;  // beats since the last pulse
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
    bool marked = false;
    if (in.mark >= 0 && !relocated) {
        const double from = follow ? std::round(next) : next;
        double to = s.markedBar + in.mark;
        if (in.mark == 0) {
            const double bar = std::max(in.beatsPerBar, 1);
            to = in.downbeat + bar * std::round((from - in.downbeat) / bar);
            while (to < 0.0) {
                to += bar;
            }
            s.markedBar = to;
        }
        if (follow) {
            const double whole = std::round(to - from);
            s.offset += whole;
            next += whole;
        } else {
            next = to;
        }
        next = std::max(next, 0.0);
        marked = true;
    }
    s.following = follow;
    s.position = next;
    s.sincePulse += step;

    const auto beat = static_cast<std::int64_t>(std::floor(next + 1e-9));
    bool pulse = false;
    if (relocated) {
        pulse = next - static_cast<double>(beat) < 0.1;
    } else if (marked) {
        // The mark is a beat of its own unless one has just been heard. Made a little before the clock's beat, that
        // beat is still to come.
        pulse = next - static_cast<double>(beat) < 0.5 && s.sincePulse >= 0.5;
    } else {
        pulse = beat > s.lastPulsed;
    }
    if (relocated || marked || pulse) {
        s.lastPulsed = beat;
    }
    if (pulse) {
        s.sincePulse = 0.0;
    }
    return pulse;
}

} // namespace avgen::control
