#pragma once

// Contacts somebody planned: a performance made for two says "these hands meet from 2.30 to 2.43 s" (ADR-3284). The
// plan says when; what was drawn says whether. Each becomes one ordinary record, in the one log, written by the
// recorder's step like every other.

#include "contact/contact_log.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <optional>
#include <string>

namespace avgen::scene {
struct AnimationClip;
struct Skeleton;
} // namespace avgen::scene

namespace avgen::contact {

struct PlannedSide {
    std::string node;     // the scene's node, or the entity that drives it
    std::string joint;
    glm::vec3 point{0.0f}; // in the joint's own space: a palm is not a wrist
    [[nodiscard]] bool operator==(const PlannedSide&) const = default;
};

struct Plan {
    PlannedSide who;
    PlannedSide with;
    std::string part;  // what to call the joint; empty: its name as a person would say it
    double from = 0.0; // the piece's seconds
    double to = 0.0;   // never past the cue that carries it
    // Both bodies draw their clips as made at `from`. Where the scene may move a hand after the clip has placed it,
    // the clip does not say where the hand was, and the record says so instead of guessing.
    bool exact = true;
    [[nodiscard]] bool operator==(const Plan&) const = default;
};

// What a plan has come to; saved with the recorder's snapshot.
struct PlanMemory {
    bool open = false;
    std::uint32_t record = 0;
    [[nodiscard]] bool operator==(const PlanMemory&) const = default;
};

// How far apart two planned points may be and still have touched, for a body this tall.
[[nodiscard]] float plannedReach(float height);
// How tall the recorder takes a body to be, in the model's own units.
[[nodiscard]] float plannedHeight(const scene::Skeleton& skeleton);

// `point` of `joint` in the model's space, `time` seconds into the clip. Nothing when the skeleton has no such joint.
[[nodiscard]] std::optional<glm::vec3> plannedPoint(const scene::Skeleton& skeleton, const scene::AnimationClip& clip, float time,
                                                    const PlannedSide& side);

} // namespace avgen::contact
