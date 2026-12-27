#pragma once

// Contacts somebody planned: a performance made for two says "these hands meet from 2.30 to 2.43 s" (ADR-3284), one made
// at a wall "this hand lies on it from 1.2 to 4 s" (ADR-3250). The
// plan says when; what was drawn says whether. Each becomes one ordinary record, in the one log, written by the
// recorder's step like every other.

#include "contact/contact_log.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <functional>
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

// The other side when it is a thing of the scene and not a body (ADR-3250). `with.node` names it.
struct PlannedThing {
    bool is = false;
    // One place on it: `with.point`, in the node's own space. Without it, the nearest of its surface.
    bool placed = false;
    glm::vec3 normal{0.0f};     // out of the surface at that place; zero when not said
    std::int32_t instance = -1; // which copy; -1: the nearest
    [[nodiscard]] bool operator==(const PlannedThing&) const = default;
};

struct Plan {
    PlannedSide who;
    PlannedSide with;
    PlannedThing thing;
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

// Where a hand meets a thing of the scene, as it is at one second.
struct Surface {
    bool there = false; // it is in the scene and shown
    bool found = false; // and has a surface to touch
    glm::vec3 point{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    std::string material; // what it is made of
    With with = With::Object;
    std::int32_t instance = -1;
};
// The surface of the thing `plan` names that is nearest to `from`.
using SurfaceFn = std::function<Surface(const Plan& plan, const glm::vec3& from)>;

// Metres from a surface: under zero is into it. Something this far or less from a thing touches it, for a body this tall.
// A sheet has no inside, so what is further behind a surface than a hand is thick is away from it, not in it.
[[nodiscard]] float surfaceGap(const Surface& surface, const glm::vec3& from, bool placed, float height);
[[nodiscard]] float surfaceReach(float height);

// How far apart two planned points may be and still have touched, for a body this tall.
[[nodiscard]] float plannedReach(float height);
// How tall the recorder takes a body to be, in the model's own units.
[[nodiscard]] float plannedHeight(const scene::Skeleton& skeleton);

// `point` of `joint` in the model's space, `time` seconds into the clip. Nothing when the skeleton has no such joint.
[[nodiscard]] std::optional<glm::vec3> plannedPoint(const scene::Skeleton& skeleton, const scene::AnimationClip& clip, float time,
                                                    const PlannedSide& side);

} // namespace avgen::contact
