#pragma once

// A performance that goes somewhere (ADR-3281). Its clip is published in place, and where the body goes is given to the
// sequence: straight-line keys on the actor that plays the clip. The two were one movement cut in two, so at every
// published frame the body times the clip is the performance again, and a foot the clip holds still stays still in the
// world, played, sought or rendered at any rate -- both halves are functions of the timeline second and of nothing else.

#include "seq/sequence.hpp"

#include <glm/glm.hpp>

#include <span>
#include <vector>

namespace avgen::seq {

// Where the body is at one published frame, relative to where the performance starts: metres of the character at a scale
// of 1, x to its left and z ahead of it as it stood at the start, and its heading in degrees about +Y from there,
// continuous (a full turn is 360, not 0).
struct TravelPoint {
    double time = 0.0; // clip seconds
    glm::vec2 at{0.0f};
    float yawDegrees = 0.0f;
};

// Where a performance is put: the start, the heading it starts at, and how big and how fast it is played.
struct TravelPlace {
    double startSeconds = 0.0;
    glm::vec3 position{0.0f};
    float headingDegrees = 0.0f;
    float scale = 1.0f;
    float speed = 1.0f; // the cue's: clip seconds per timeline second
};

// The actor's keys for `points` (ascending in time), linear, with only the points kept that the line between their
// neighbours would miss by more than `tolerance` metres -- a turn counting for what it moves a foot `kTravelReach` from
// the body's middle. The first and the last point are always kept. Fewer than two points give no keys.
inline constexpr float kTravelReach = 0.5f;
[[nodiscard]] std::vector<ActorKey> travelKeys(std::span<const TravelPoint> points, const TravelPlace& place,
                                               float tolerance = 0.0005f);

} // namespace avgen::seq
