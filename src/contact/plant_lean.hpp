#pragma once
// How a plant goes over when something leans on it (ADR-3235, ADR-3261): only the shape of the bend, for what records a hand that
// pushes as well as for what draws and measures the plants.
#include <glm/glm.hpp>

namespace avgen::contact {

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

// The push that takes a point `up` metres above the root `far` metres aside; 1 when no push does.
[[nodiscard]] float pushFor(float far, float up, float height, float givesWay = 1.0f);

} // namespace avgen::contact
