#pragma once
// What a passing body presses aside, as a function of the contact log and the time (ADR-3235): it holds no state, so a
// play, a scrub and a range render press the same grass the same way. The contact map draws these; a question about one
// plant asks `pushAt`, which is the same arithmetic.
#include "contact/contact_log.hpp"

#include <glm/glm.hpp>

#include <span>
#include <vector>

namespace avgen::contact {

struct Press {
    glm::vec2 at{0.0f};    // world xz, the middle
    glm::vec2 along{0.0f}; // the way the body went, times how much of the push goes that way (0..1)
    float radius = 0.5f;   // metres; nothing is pressed beyond it
    float amount = 0.0f;   // 1 pressed aside, 0 upright, under 0 swinging back past upright
};

// How far a plant is still leaning `age` seconds after what leant on it went by: it swings upright, a little past it,
// and rests.
[[nodiscard]] float springBack(float age);
inline constexpr float kSpringBackSeconds = 5.2f; // after which it is upright

// What a body pressed as it stood at one moment of its path.
[[nodiscard]] Press pressFrom(const PathSample& sample);

// Everything pressing at `now`, those present first. The order of the log makes no difference to what is drawn.
void pressesAt(const ContactLog& log, std::span<const Present> present, double now, std::vector<Press>& out);

// One of a crowd, whose path is not in the log: itself, and what it left behind `length` metres back at `speed`.
void trailOf(const Present& body, float speed, float length, std::vector<Press>& out);

// How far a plant `height` metres tall goes over for a push of 1, as a part of lying down: grass does, a bush gives, a
// tree does not. shaders/common.wgsl `pressLean` is the same.
[[nodiscard]] float plantGive(float height);

// How much of a vertex's own place counts when it asks the map which way to lean, against its plant's root: 0 the plant
// leans as one, 1 every vertex by itself. Under a body the push turns about within a hand's breadth, so a blade that
// lies across the middle would be pulled both ways (ADR-3259). Only a plant wide enough to be parted is read in places.
// shaders/common.wgsl `pressReadAt` is the same.
[[nodiscard]] float plantParts(float halfWidth);

// Where a point goes, `up` metres above the root of a plant `height` metres tall, for a push. common.wgsl `pressLean`.
[[nodiscard]] glm::vec3 leanOf(const glm::vec2& push, float up, float height, float givesWay = 1.0f);

// The push at a place: xz, a length of 0..1. Four one-sided amounts, the most of each from any press, so that two
// bodies on either side cancel and the order they are taken in cannot matter.
[[nodiscard]] glm::vec2 pushAt(std::span<const Press> presses, const glm::vec2& at);

} // namespace avgen::contact
