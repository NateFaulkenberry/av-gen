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

// What becomes of a carried thing where the hand lets it go (ADR-3255). Not said: it stays there.
struct LettingGo {
    enum class How : std::uint8_t { Stays, Falls, Thrown };
    How how = How::Stays;
    glm::vec3 to{0.0f};          // where a throw first comes down, in the scene
    std::optional<float> height; // metres a throw rises over where the hand lets it go
    float bounce = kBounce;      // of the speed it meets the ground with, what it keeps
    std::optional<float> spin;   // turns a second, over forwards; not said: as the hand turned it
    static constexpr float kBounce = 0.25f;
    [[nodiscard]] bool operator==(const LettingGo&) const = default;
};

// The hand takes the thing with it for as long as the plan lasts (ADR-3254). What says where the hand is at any second:
// the clip on the model that plays it, and how the piece's seconds become the clip's.
struct Carrying {
    enum class Ends : std::uint8_t { AsPlanned, NextClip, Loops, HandsBack };
    bool is = false;
    std::string clip;      // the model's name for it
    double origin = 0.0;   // the piece's second at which this turn of the clip began
    double speed = 1.0;
    double length = 0.0;   // of the clip, its own seconds; 0: not known
    double asked = 0.0;    // where the plan ended before anything cut it short
    Ends ends = Ends::AsPlanned;
    LettingGo release;
    [[nodiscard]] bool operator==(const Carrying&) const = default;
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
    Carrying carry;
    [[nodiscard]] bool operator==(const Plan&) const = default;
};

// What a plan has come to; saved with the recorder's snapshot.
struct PlanMemory {
    bool open = false;
    std::uint32_t record = 0;
    std::int32_t plant = -1;   // the plant that a hand pushes, into the field of them (ADR-3261)
    glm::vec3 began{0.0f};     // and where the hand was as it met it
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
    // Set when it was worked out before, for the plan's own second: then this is the answer (ADR-3254).
    std::optional<float> gap;
    bool reached = false;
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

// `joint` in the model's space, `time` seconds into the clip. Nothing when the skeleton has no such joint.
[[nodiscard]] std::optional<glm::mat4> plannedJoint(const scene::Skeleton& skeleton, const scene::AnimationClip& clip, float time, const std::string& joint);
// `point` of `joint` in the model's space, `time` seconds into the clip. Nothing when the skeleton has no such joint.
[[nodiscard]] std::optional<glm::vec3> plannedPoint(const scene::Skeleton& skeleton, const scene::AnimationClip& clip, float time,
                                                    const PlannedSide& side);

} // namespace avgen::contact
