#pragma once

// How a scripted walk gets up to speed (ADR-3253). A `motionScript` says how fast and for how long, and a body with weight is
// not at that speed in its first frame. On a character with `gait.firstStep` each walk that begins from standing gains its
// speed at `gait.accel`, and goes a little faster than written after that, so it is where the script says when the script
// says. Where its clip cannot keep up with that, or the walk is too short, it arrives later, and `late` says by how much.
//
// Everything here is a closed form of the script and the gait: a scrub reads the same place a play does.

#include "entity/gait.hpp"

#include <nlohmann/json_fwd.hpp>

#include <vector>

namespace avgen::entity {

struct ScriptSegment {
    float seconds = 1.0f;
    float speed = 0.0f;
    float turn = 0.0f;   // rad/s
    float strafe = 0.0f; // radians
};

// The segments a `motionScript` behaviour's settings spell, and whether it starts over at the end.
[[nodiscard]] std::vector<ScriptSegment> scriptSegments(const nlohmann::json& settings, bool& loop);

struct ScriptLeg {
    double start = 0.0;   // when it begins, script seconds
    double seconds = 0.0; // how long it takes
    float cruise = 0.0f;  // the speed it holds
    float accel = 0.0f;   // m/s^2 it gets there at; 0: at once
    double late = 0.0;    // how much later than written it ends
    [[nodiscard]] double distance(double t) const; // metres gone, `t` seconds into it
    [[nodiscard]] float speed(double t) const;
};

// One leg a segment. A stand after a late arrival is shortened to win the time back.
[[nodiscard]] std::vector<ScriptLeg> scriptLegs(const std::vector<ScriptSegment>& segments, bool loop, const GaitSettings& gait);

} // namespace avgen::entity
