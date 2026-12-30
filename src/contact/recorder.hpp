#pragma once

// Runs the detectors, once for each simulation step, and owns what they remember between steps (ADR-3231).
//
// The host says what is in the world (`configure`) and where it all is at each step (`step`); this writes the log.
// It holds no pointer to anyone who reads it.

#include "contact/contact_log.hpp"
#include "contact/feet.hpp"
#include "contact/flight.hpp"
#include "contact/planned.hpp"
#include "contact/statics.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::contact {

// The surface under a point, whatever answers for it: the terrain or a model.
struct Ground {
    bool found = false;
    glm::vec3 point{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    std::string_view node;
    std::string_view surface;
    std::int32_t instance = -1;
    bool water = false;
    std::uint32_t drift = 0; // as `Floating::drift`
};
// The first surface straight down from `from`, no further than `reach`.
using GroundFn = std::function<Ground(const glm::vec3& from, float reach)>;

// Something that moves.
struct Body {
    std::string name;
    // A character: its skeleton and the joints that are its feet.
    const scene::Skeleton* skeleton = nullptr;
    std::vector<std::string> feet;
    std::vector<const scene::MeshData*> skins; // its meshes, for the shape of its soles; read by `configure` and not kept
    // A thing: its box, in its own space.
    glm::vec3 lo{0.0f}, hi{0.0f};
};

// What else a log was written among. One that is the same but for the ground and the plants goes on.
struct Among {
    std::string ground;            // the name contacts give the terrain
    std::uint64_t groundShape = 0; // another number when it is another terrain
    std::uint64_t others = 0;      // another number when the log must begin again whatever the bodies are
    Fingerprints planned;          // the things that plans name (ADR-3250)
};

struct Playing {
    const std::vector<scene::AnimationClip>* clips = nullptr;
    const std::vector<scene::ContactTrack>* contacts = nullptr; // the clip's own, when the rig has them
    std::size_t clip = 0;
    float time = 0.0f; // clip seconds
    float rate = 1.0f; // clip seconds in a second
    bool settled = true; // none of another clip is still in the picture
    double settledAt = -1.0; // the second it became so, where that is known
    float played = 0.0f; // clip seconds since it began: before that there was no earlier turn of a loop
};

struct BodyStep {
    glm::mat4 world{1.0f};
    bool active = true;
    bool feetPlanted = false; // the feet are put on the ground after the clip has placed them
    Playing playing;
    const Flight* flight = nullptr; // it was let go and is on its way, or lies where that ended: its landings are known
    double letGo = 0.0;             // the second it was
};

class Recorder {
public:
    void clear();
    // `plans` name bodies by their `name` (ADR-3284).
    // Among the same bodies, with the same plans, what has happened stays: an edit of a prop is not another piece. Only what
    // touched a thing that has changed since is forgotten, as its record would name a copy that is now another, or lie on
    // ground that is no longer there.
    void configure(std::vector<Body> bodies, PlantField plants, SolidMeshes solids, std::vector<Plan> plans = {}, const Among& among = {});
    // Back to nothing having happened.
    void reset();
    // One step, to `now`. Steps at or before the last instant seen say nothing new and are ignored: a paused
    // playhead draws the same second again and again.
    // `surface` answers for the things that plans name.
    void step(double now, std::span<const BodyStep> bodies, const GroundFn& ground, const SurfaceFn& surface = {});
    // Where what floats is from now on (ADR-3260): before `step`, and before anything asks about the ground at another second.
    void floatTo(const std::vector<glm::vec3>& drifts);

    // After `step`: how far the feet of `body` that are down were drawn from the ground, given where their joints were
    // drawn and which legs were straight. `out` is by record; each keeps the nearest its foot came.
    void measure(std::size_t body, const BodyStep& in, std::span<const glm::vec3> joints, std::span<const std::uint8_t> straight,
                 std::vector<DrawnFoot>& out);

    [[nodiscard]] bool begun() const { return last_ >= 0.0; } // a step has been recorded
    [[nodiscard]] const ContactLog& log() const { return log_; }
    // Another number whenever the log is not the one it was with more added to it.
    [[nodiscard]] std::uint64_t generation() const { return generation_; }
    [[nodiscard]] const std::vector<Body>& bodies() const { return bodies_; }
    [[nodiscard]] const std::vector<std::string>& parts(std::size_t body) const { return parts_[body]; } // as its `feet`
    [[nodiscard]] const PlantField& plants() const { return plants_; }
    [[nodiscard]] const SolidMeshes& solids() const { return solids_; }
    [[nodiscard]] FootLibrary& feet() { return feet_; }
    // The bodies as the last step left them.
    void present(std::vector<Present>& out) const;

    struct FootMemory {
        bool down = false;
        bool recorded = false;
        bool waits = false;   // it has been down in a pose that was half another clip's, and is where it stands only after that
        bool printed = false; // since it came down, or since that
        std::uint32_t record = 0;
        glm::vec3 last{0.0f}; // where its print is, once this contact has one
        bool any = false;
        [[nodiscard]] bool operator==(const FootMemory&) const = default;
    };
    struct Touching {
        std::uint32_t what = 0; // a plant, or a body
        std::uint32_t record = 0;
        [[nodiscard]] bool operator==(const Touching&) const = default;
    };
    struct BodyMemory {
        bool seen = false;
        glm::mat4 world{1.0f};
        std::vector<FootMemory> feet;
        std::vector<Touching> plants; // ascending
        std::vector<Touching> bodies; // ascending; those later in the list than this one
        bool resting = false;
        bool anew = false; // what it rested on has changed: to be asked again, though it has not moved
        std::uint32_t restingRecord = 0;
        float gap = 0.0f; // a thing's, last step
        glm::vec3 lastSample{0.0f};
        bool sampled = false;
        float above = 0.0f; // from the ground, where the path was last sampled
        bool went = false;  // and how it had come there
        glm::vec3 way{0.0f, 0.0f, 1.0f};
        [[nodiscard]] bool operator==(const BodyMemory&) const = default;
    };
    // Everything the next step reads, and the log so far.
    struct Snapshot {
        ContactLog log;
        std::vector<BodyMemory> bodies;
        std::vector<PlanMemory> plans;
        double last = -1.0;
        std::vector<glm::vec3> drifts; // at `last`
        [[nodiscard]] std::size_t bytes() const;
    };
    [[nodiscard]] Snapshot snapshot() const { return {log_, memory_, planned_, last_, driftsBefore_}; }
    void restore(const Snapshot& snapshot);

private:
    struct Shape { // this step's, in metres
        glm::vec3 base{0.0f}; // under the middle of it, at its lowest
        float radius = 0.0f;
        float height = 0.0f;
        glm::vec3 facing{0.0f, 0.0f, 1.0f};
    };
    [[nodiscard]] Shape shapeOf(std::size_t body, const glm::mat4& world) const;
    void stepFeet(std::size_t body, double now, const BodyStep& in, const Shape& shape, const GroundFn& ground);
    void layPrint(std::size_t body, double now, const BodyStep& in, FootMemory& foot, const FootSpan& span, float elapsed,
                  const Shape& shape, const GroundFn& ground);
    void stepPlants(std::size_t body, double now, const Shape& from, const Shape& to);
    void stepBodies(double now, std::span<const BodyStep> bodies);
    void stepPlans(double now, std::span<const BodyStep> bodies, const SurfaceFn& surface); // planned.cpp
    void stepThing(std::size_t body, double now, const BodyStep& in, const Shape& shape, const GroundFn& ground);
    void stepFlight(std::size_t body, double now, const BodyStep& in, const Shape& shape, const GroundFn& ground, bool onGround);
    void samplePath(std::size_t body, double now, const Shape& shape, const GroundFn& ground);
    void leave(std::size_t body, double now);
    void carryOn(const Fingerprints& before, const Fingerprints& plannedBefore, const PlantField& plantsBefore);

    std::vector<Body> bodies_;
    std::vector<BodySize> sizes_;
    std::vector<std::shared_ptr<const Soles>> soles_; // copies of a model share them
    std::vector<const scene::Skeleton*> shape_; // the first body's of its kind: copies of a model share what is known of its clips
    std::vector<std::vector<std::string>> parts_;
    // How far a piece of ground went in this step.
    [[nodiscard]] glm::vec3 wentBy(std::uint32_t drift) const;

    PlantField plants_;
    SolidMeshes solids_;
    std::vector<glm::vec3> drifts_, driftsBefore_; // of what floats: now, and at `last_`
    std::vector<std::uint64_t> bones_; // of each body: its skeleton may be gone when the next ones are given
    Fingerprints things_;
    Fingerprints plannedThings_;
    std::uint64_t others_ = 0;
    FootLibrary feet_;
    ContactLog log_;
    std::vector<BodyMemory> memory_;
    std::vector<Plan> plans_;
    std::vector<PlanMemory> planned_; // as `plans_`
    [[nodiscard]] std::int32_t plantAt(const std::string& node, std::int32_t instance, const glm::vec3& point) const;
    void pushPlant(double now, const PlanMemory& m, const glm::vec3& hand);
    std::vector<Shape> shapes_, before_; // scratch
    std::vector<std::uint8_t> jumped_;
    std::vector<Touching> touching_;
    double last_ = -1.0;
    std::uint64_t generation_ = 0;
};

// 0..1: a footfall or a landing at `speed` metres a second by something `height` metres tall. A giant's foot comes
// down faster than a mouse's for the same step.
[[nodiscard]] float impactIntensity(float speed, float height);

} // namespace avgen::contact
