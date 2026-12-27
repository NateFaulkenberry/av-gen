#include "entity/behavior.hpp"
#include "entity/tile_nav.hpp"

#include "core/log.hpp"
#include "core/noise.hpp"
#include "core/rng.hpp"
#include "entity/entity.hpp"
#include "entity/airborne.hpp"
#include "entity/grounding.hpp"
#include "entity/decision.hpp"
#include "entity/mind.hpp"
#include "entity/nav_grid.hpp"
#include "entity/script_walk.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <span>

namespace avgen::entity {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 2.0f * kPi;
constexpr float kDegrees = 180.0f / kPi;

float readFloat(const nlohmann::json* j, const char* key, float fallback) {
    if (j == nullptr || !j->is_object() || !j->contains(key) || !(*j)[key].is_number()) {
        return fallback;
    }
    return (*j)[key].get<float>();
}

std::string readString(const nlohmann::json* j, const char* key, std::string fallback) {
    if (j == nullptr || !j->is_object() || !j->contains(key) || !(*j)[key].is_string()) {
        return fallback;
    }
    return (*j)[key].get<std::string>();
}

std::vector<std::string> readStrings(const nlohmann::json* j, const char* key) {
    std::vector<std::string> out;
    if (j == nullptr || !j->is_object() || !j->contains(key)) {
        return out;
    }
    const nlohmann::json& v = (*j)[key];
    if (v.is_string()) {
        out.push_back(v.get<std::string>());
    } else if (v.is_array()) {
        for (const auto& item : v) {
            if (item.is_string()) {
                out.push_back(item.get<std::string>());
            }
        }
    }
    return out;
}

params::ParamDesc<float> floatDesc(std::string path, float def, float lo, float hi) {
    return params::ParamDesc<float>{.path = std::move(path), .defaultValue = def, .hardMin = lo, .hardMax = hi};
}

// The same, with the words the Parameters panel shows instead of the path's last segment -- what the
// viewer sees and the unit it is in, so an artist can find the control from the picture (the UI
// reach rule). ADR-907 to 909's controls use it; the older ones still show their key.
params::ParamDesc<float> floatDesc(std::string path, float def, float lo, float hi, std::string label) {
    return params::ParamDesc<float>{
        .path = std::move(path), .defaultValue = def, .hardMin = lo, .hardMax = hi, .label = std::move(label)};
}

// The heading error, in radians (about 6 degrees), above which a walk-through mover checks the way it
// is actually travelling before it walks it (ADR-908; the action tier's twin is in action.cpp).
constexpr float kHeadingCheck = 0.1f;

// Smallest signed angle from `from` to `to`, in radians.
float angleDelta(float from, float to) {
    float d = std::fmod(to - from + kPi, kTwoPi);
    if (d < 0.0f) {
        d += kTwoPi;
    }
    return d - kPi;
}

// ADR-162's walk back onto the navigable set, shared by every behaviour that steers (ADR-240).
//
// The situation it exists for: a body ends up just outside the navigable set -- a step down, the
// edge of the water, a slope that tipped over the limit on the way down it. From there `pathClear`
// fails in *every* direction, because it samples navigability from the body's own position
// outward, so the steering fan finds nothing however wide it reaches. The planner is no help
// either: it snaps an unwalkable start to the nearest walkable cell and returns a perfectly good
// route from a place the body is not, and nobody ever tells the body where it snapped to.
//
// So the body is walked toward the nearest point the *navigator* calls navigable, found by an
// outward spiral and clamped to a walking step so it reads as picking its way back onto the path
// rather than as a teleport. The predicate is the navigator's rather than the grid's on purpose:
// the grid is baked once from one sample per cell and the obstacle set moves afterwards, so
// grid-walkable is a claim about build time and `navigable` is a claim about now. An escape that
// satisfies the wrong predicate escapes to somewhere it is still stuck.
//
// **It turns onto the way out before travelling along it**, exactly as the ordinary walk does. The
// first version of this translated the body along the escape vector while leaving `yaw` untouched,
// and -- because it also wrote `speed` and `Activity::Walk` -- told the animation layer the body
// was walking while it did. That is the one branch in the whole locomotion path where the facing
// did not follow the body, and ADR-204's decomposition mistook its steps for pushes out of solids,
// which are a different mechanism making a different guarantee.
//
// False when the body is on navigable ground (so this is not its problem) or when no navigable
// point is within reach; the caller then does whatever it did before.
// The refuge a body is currently walking back to, remembered across frames.
//
// It has to be remembered, and that is the price of turning onto the way out rather than sliding
// along it. The spiral returns the first navigable candidate at the smallest radius that has one,
// and which candidate that is flips as the body moves -- so a body that re-asked every frame turned
// toward a new answer every frame and, with travel gated on facing the way it is going, spent its
// whole time pivoting and covered no ground. Measured on the shipped scene before this: one sheep
// fell from 63.6 m of travel in ninety seconds to 24.3 m, with 745 frames of a walk gait at an
// unrepresentable speed.
struct EscapeMemory {
    glm::vec2 refuge{0.0f};
    bool active = false;
    void reset() { active = false; }
};

bool escapeToNavigable(const Navigator* navigator, EscapeMemory& memory, EntityState& state,
                       float speed, float turnRate, double dt) {
    if (navigator == nullptr) {
        memory.reset();
        return false;
    }
    const glm::vec3 wedged = state.position();
    const glm::vec2 here(wedged.x, wedged.z);
    if (navigator->navigable(here)) {
        memory.reset();
        return false;
    }
    // Keep walking to the one already chosen while it is still somewhere worth walking to. Re-asked
    // only when there is no answer yet, when the answer stopped being navigable (the obstacle set
    // moves; that is the whole reason this predicate is the navigator's and not the grid's), or
    // when the body has arrived at it and is somehow still off the set.
    if (!memory.active || !navigator->navigable(memory.refuge) ||
        glm::length(memory.refuge - here) < 0.75f) {
        // The spiral lives on the navigator (ADR-908), where the action tier's `move` asks it too.
        memory.active = navigator->refuge(here, memory.refuge);
    }
    if (!memory.active) {
        return false;
    }
    const glm::vec2 away = memory.refuge - here;
    const float span = glm::length(away);
    if (span <= 1e-4f) {
        memory.reset();
        return false;
    }
    const auto step = static_cast<float>(dt);
    const float wanted = std::atan2(away.x, away.y);
    const float delta = angleDelta(state.yaw, wanted);
    const float turned = std::clamp(delta, -turnRate * step, turnRate * step);
    state.yaw += turned;
    state.turnRate = turned / std::max(step, 1e-4f);
    // Travel along the body's own heading, at the fraction of the step the facing error allows, so
    // a body that has to turn round pivots first and walks out after. Every metre it covers is a
    // metre along the way it is drawn facing.
    const float alignment = std::max(0.0f, std::cos(angleDelta(state.yaw, wanted)));
    const float limit = std::min(span, std::max(speed, 1.0f) * step) * alignment;
    const glm::vec2 heading(std::sin(state.yaw), std::cos(state.yaw));
    state.travel.x += heading.x * limit;
    state.travel.z += heading.y * limit;
    state.speed = limit / std::max(step, 1e-4f);
    state.activity = state.speed > 0.05f ? Activity::Walk : Activity::Turn;
    return true;
}

// Two octaves of value-noise over time, decorrelated per channel. Deterministic (a pure function of
// time and seed), aperiodic, and -- unlike a sine -- it never lands on the same value at the same
// phase twice, which is the difference between a craft that hangs in the air and one that bobs.
glm::vec3 slowNoise(double time, float rate, std::uint32_t seed, float offset) {
    const auto t = static_cast<float>(time) * rate;
    const glm::vec3 a = noise::fbm3Vec(glm::vec3(t, offset, 0.0f), seed);
    const glm::vec3 b = noise::fbm3Vec(glm::vec3(t * 0.37f, offset + 11.0f, 0.0f), seed ^ 0x9E3779B9u);
    return a * 0.62f + b * 0.38f;
}

// A one-pole coefficient for a time constant in milliseconds, frame-rate independent. The same
// shape params::smoothingCoefficient uses; repeated here so behaviours do not depend on the
// modulation chain's internals.
float lerpRate(float ms, double dt) {
    if (ms <= 0.0f) {
        return 1.0f;
    }
    return 1.0f - std::exp(-static_cast<float>(dt) / (ms * 0.001f));
}

// ---- checkpoints (ADR-700) ---------------------------------------------------------------------
//
// Every behaviour is copied whole, by the copy constructor and copy assignment the compiler writes,
// so a checkpoint holds every member it has -- including one added after this was written. A
// behaviour that cannot be copied (it grew a `unique_ptr`, a reference, a `const` member) fails to
// compile here rather than silently leaving its state out of a checkpoint.
template <class Derived>
class CheckpointedBehavior : public IBehavior {
public:
    [[nodiscard]] std::unique_ptr<IBehavior> clone() const final {
        return std::make_unique<Derived>(static_cast<const Derived&>(*this));
    }
    void assignState(const IBehavior& from) final {
        const auto* same = dynamic_cast<const Derived*>(&from);
        if (same == nullptr) {
            // The lists are matched by position and kind before this is called; reaching here is
            // a checkpoint restored into a different entity set, which the input key forbids.
            log::error("checkpoint: behaviour '{}' restored from a '{}'", kind(), from.kind());
            return;
        }
        static_cast<Derived&>(*this) = *same;
    }
};

// ---- hover -----------------------------------------------------------------------------------
//
// Low-frequency vertical float with a matching tilt, both driven by the same noise field so the
// craft leans the way it drifts instead of nodding independently of it. The brief for this one is
// "cinematic, massive, mysterious": slow, small, and never repeating.
class Hover final : public CheckpointedBehavior<Hover> {
public:
    explicit Hover(const nlohmann::json* s)
        : amplitudeDefault_(readFloat(s, "amplitude", 0.6f)),
          rateDefault_(readFloat(s, "rate", 0.08f)),
          tiltDefault_(readFloat(s, "tilt", 1.6f)),
          seedOffset_(readFloat(s, "phase", 0.0f)) {}

    [[nodiscard]] std::string_view kind() const override { return "hover"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        amplitude_ = &params.add(floatDesc(prefix + "amplitude", amplitudeDefault_, 0.0f, 200.0f));
        rate_ = &params.add(floatDesc(prefix + "rate", rateDefault_, 0.0f, 8.0f));
        tilt_ = &params.add(floatDesc(prefix + "tilt", tiltDefault_, 0.0f, 90.0f));
        paths_ = {prefix + "amplitude", prefix + "rate", prefix + "tilt"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }
    void reset(Rng& rng) override { seed_ = rng.nextU32(); }

    // `slowNoise(ctx.time, ...)` and nothing else: the offset at t is a function of t, the seed the
    // reset drew, and three parameters. There is no state between one update and the next to
    // accumulate, so a replay of the preceding ninety seconds produces a value the last step throws
    // away. The one step is the answer.
    [[nodiscard]] int historySteps() const override { return 1; }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        const float amplitude = amplitude_ != nullptr ? amplitude_->value() : amplitudeDefault_;
        const float rate = rate_ != nullptr ? rate_->value() : rateDefault_;
        const float tilt = tilt_ != nullptr ? tilt_->value() : tiltDefault_;
        const glm::vec3 n = slowNoise(ctx.time, rate, seed_, seedOffset_);
        motion.position.y += n.x * amplitude;
        motion.rotation.x += n.y * tilt;
        motion.rotation.z += n.z * tilt;
        (void)state;
    }

private:
    float amplitudeDefault_, rateDefault_, tiltDefault_, seedOffset_;
    params::Parameter<float>* amplitude_ = nullptr;
    params::Parameter<float>* rate_ = nullptr;
    params::Parameter<float>* tilt_ = nullptr;
    std::vector<std::string> paths_;
    std::uint32_t seed_ = 1u;
};

// ---- liveliness ------------------------------------------------------------------------------
//
// Secondary motion: the small movement a body has that its animation clips do not (ADR-198).
//
// The alien pack's clips are good and they are also *finite* -- one walk cycle, played identically
// every stride, on four characters at once. What makes a crowd read as alive is not more clips, it
// is that no two bodies are doing exactly the same thing at exactly the same moment. This adds that
// without touching the skeleton: it writes `MotionOffset`, the additive channel the entity layer
// already composes on top of the authored pose, so the underlying animation is untouched and an
// author's own rotation still survives.
//
// **What it deliberately does not do.** Lean into a turn is `bank`, which already exists and does it
// properly with a response time. A second knob for the same thing on the same body would fight it.
// **STALE (ADR-615): the reason below no longer holds, and this comment now argues against
// building the right thing.** `ISkeletonQuery` IS implemented -- `Composition::AnimationSink` --
// and a head can be addressed two ways: `PoseLayerKind::Aim` with a pivot, and
// `PoseLayerDrive::Look`. So a head knob on `Liveliness` is buildable, and the whole-body nod is a
// choice rather than the only honest option. Someone reading the paragraph below and building a
// second whole-body approximation would be doing it for a reason that expired.
//
// And "head movement" is not here, because nothing can address a head: `ISkeletonQuery` is declared,
// stored, and never implemented, so every socket resolves against the entity origin. A whole-body
// nod is what is honestly available, and that is what `nod` is.
//
// **The bounce is the interesting one.** Its rate follows the body's own speed rather than a fixed
// frequency, so a running character bobs faster than a walking one without anybody authoring the
// relationship -- and because `explore/speed` is a registered parameter that a scene already drives
// from `audio.rms`, the bounce becomes music-reactive through the chain that exists rather than
// through a second one. That is the whole audio story here: no signal is read in this file.
class Liveliness final : public CheckpointedBehavior<Liveliness> {
public:
    explicit Liveliness(const nlohmann::json* s)
        : bounceDefault_(readFloat(s, "bounce", 0.0f)),
          bounceRateDefault_(readFloat(s, "bounceRate", 0.9f)),
          swayDefault_(readFloat(s, "sway", 0.0f)),
          swayRateDefault_(readFloat(s, "swayRate", 0.15f)),
          nodDefault_(readFloat(s, "nod", 0.0f)),
          strideDefault_(readFloat(s, "stride", 1.6f)) {}

    [[nodiscard]] std::string_view kind() const override { return "liveliness"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        // Every one registered: these are exactly the knobs an author wants under a signal. The
        // amount of life a character has is a performance decision, not a property of the model.
        bounce_ = &params.add(floatDesc(prefix + "bounce", bounceDefault_, 0.0f, 20.0f));
        bounceRate_ = &params.add(floatDesc(prefix + "bounceRate", bounceRateDefault_, 0.0f, 8.0f));
        sway_ = &params.add(floatDesc(prefix + "sway", swayDefault_, 0.0f, 45.0f));
        swayRate_ = &params.add(floatDesc(prefix + "swayRate", swayRateDefault_, 0.0f, 4.0f));
        nod_ = &params.add(floatDesc(prefix + "nod", nodDefault_, 0.0f, 45.0f));
        paths_ = {prefix + "bounce", prefix + "bounceRate", prefix + "sway", prefix + "swayRate",
                  prefix + "nod"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }
    void reset(Rng& rng) override {
        seed_ = rng.nextU32();
        // The stride's own phase, per body. Four characters walking at the same speed with the same
        // bounce would rise and fall together, which reads as one animation on four puppets rather
        // than as four creatures. This is the entire difference and it costs one number.
        phase_ = rng.range(0.0f, 6.2831853f);
        strength_ = 0.0f;
    }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        const float bounce = param(bounce_, bounceDefault_);
        const float sway = param(sway_, swayDefault_);
        const float nod = param(nod_, nodDefault_);

        // The stride bob. Twice a stride, because a body rises on each foot rather than once a
        // cycle, and scaled by how fast it is actually going -- a standing body does not bob, which
        // is what stops this fighting the idle clip.
        if (bounce > 0.0f && strideDefault_ > 0.0f) {
            const float travel = std::max(state.speed, 0.0f);
            const float cycles = travel / strideDefault_;
            phase_ += static_cast<float>(ctx.dt) * cycles * param(bounceRate_, bounceRateDefault_) *
                      6.2831853f;
            // Normalised against the clip's own authored speed, so `bounce` is "how much at a
            // normal walk" rather than a number that means something different per character.
            //
            // And eased, never stepped. A decider that wants a sharp turn drops its speed to almost
            // nothing in a single step -- the intent and the body's measured travel both -- and a
            // bob scaled by that fell from its crest to the ground in one frame: 0.31 m in 1/60 s
            // on Glowmere's Ember, a drop the foot IK then swallowed as a 0.19 m jump in both feet.
            // ADR-830's benchmark caught it the day a terrain fix for Glowmere Valley 3 sent Ember
            // a different way. The body stopping dead is the locomotion's to answer; the bob letting
            // a drawn body fall its whole height in a frame is this behaviour's, and a settle of a
            // quarter of a second is how a real body comes off a stride.
            const float target = std::min(travel / strideDefault_, 2.0f);
            strength_ += (target - strength_) * lerpRate(kBobSettleMs, ctx.dt);
            const float strength = strength_;
            // A rise from ground contact, not an oscillation about it.
            //
            // This was `sin(phase * 2)`, which is symmetric, and a symmetric bob on a *grounded*
            // body is a body drawn underground for half of every stride. Grounding cannot see it:
            // grounding writes `state.travel.y`, the simulation position, and this writes
            // `motion.position.y`, the visual offset added to it afterwards. The two never meet, so
            // the simulation reports a perfectly grounded character while the renderer draws it
            // buried. Measured on Glowmere's own numbers (bounce 0.32, stride 5.35 -- the `ember`
            // and `vane` aliens) the drawn body sank 0.1819 m below its own ground and rose
            // 0.1838 m above it, while `state().position()` never left the surface by more than
            // 0.0030 m. That gap is the whole lesson: the convenient variable was clean.
            //
            // `(1 - cos) / 2` has the same period as the sine it replaces and the same peak, so
            // `bounce` still means what an author tuned it to mean and the stride still reads as
            // twice a cycle. What changes is the phase reference: the trough is now ground contact
            // -- where a walking body's lowest point actually is, both feet planted -- instead of
            // the midpoint of a swing with nothing holding up its bottom half.
            //
            // The halving is not cosmetic and was not in the first version of this fix. `1 - cos`
            // spans [0, 2] where `sin` spanned [-1, 1]: lifting the trough to the ground without it
            // also doubles the peak, and measurement said exactly that -- the drawn rise went from
            // 0.1838 m to 0.3641 m, so every walking character in Glowmere bobbed twice as high as
            // anyone had asked it to. Fixing a floor is not a licence to move a ceiling.
            //
            // `hover` above keeps its symmetric noise deliberately: a craft oscillates about a
            // hover height and has no ground contact to be the floor of.
            motion.position.y += 0.5f * (1.0f - std::cos(phase_ * 2.0f)) * bounce * strength;
        }

        // The idle drift, on noise rather than a sine for the reason `slowNoise` gives: a sine lands
        // on the same value at the same phase every cycle, and a body that does that is a metronome.
        // Strongest when standing, because a walking body already has motion of its own.
        if (sway > 0.0f || nod > 0.0f) {
            const float still = 1.0f - std::min(std::max(state.speed, 0.0f) / std::max(strideDefault_, 0.1f), 1.0f);
            const glm::vec3 n = slowNoise(ctx.time, param(swayRate_, swayRateDefault_), seed_, 3.0f);
            motion.rotation.y += n.x * sway * (0.35f + 0.65f * still);
            motion.rotation.x += n.y * nod * (0.35f + 0.65f * still);
        }
    }

private:
    [[nodiscard]] static float param(const params::Parameter<float>* p, float fallback) {
        return p != nullptr ? p->value() : fallback;
    }

    float bounceDefault_, bounceRateDefault_, swayDefault_, swayRateDefault_, nodDefault_, strideDefault_;
    params::Parameter<float>* bounce_ = nullptr;
    params::Parameter<float>* bounceRate_ = nullptr;
    params::Parameter<float>* sway_ = nullptr;
    params::Parameter<float>* swayRate_ = nullptr;
    params::Parameter<float>* nod_ = nullptr;
    std::vector<std::string> paths_;
    static constexpr float kBobSettleMs = 250.0f;
    std::uint32_t seed_ = 1u;
    float phase_ = 0.0f;
    float strength_ = 0.0f; // the bob's eased amplitude, as a fraction of a normal walk's
};

// ---- drift -----------------------------------------------------------------------------------
//
// Lateral wander inside a radius, on its own noise field. Separate from `hover` because vertical
// and horizontal motion have different scales and different rates on anything that flies, and
// folding them into one knob makes both wrong.
class Drift final : public CheckpointedBehavior<Drift> {
public:
    explicit Drift(const nlohmann::json* s)
        : radiusDefault_(readFloat(s, "radius", 2.0f)), rateDefault_(readFloat(s, "rate", 0.045f)) {}

    [[nodiscard]] std::string_view kind() const override { return "drift"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        radius_ = &params.add(floatDesc(prefix + "radius", radiusDefault_, 0.0f, 500.0f));
        rate_ = &params.add(floatDesc(prefix + "rate", rateDefault_, 0.0f, 8.0f));
        paths_ = {prefix + "radius", prefix + "rate"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }
    void reset(Rng& rng) override {
        seed_ = rng.nextU32();
        previous_ = glm::vec2(0.0f);
        started_ = false;
    }

    // Two, not one. The offset is a pure function of the clock like `hover`'s, but the velocity it
    // publishes for `bank` is a backward difference against the previous step -- so the step before
    // the target has to have run, and `started_` has to be true, or a scrubbed frame reports a
    // stationary craft that a played one reports as moving. The step before is enough: `previous_`
    // after it holds `offset(t - dt)`, which is exactly what a full replay would have left there.
    [[nodiscard]] int historySteps() const override { return 2; }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        const float radius = radius_ != nullptr ? radius_->value() : radiusDefault_;
        const float rate = rate_ != nullptr ? rate_->value() : rateDefault_;
        const glm::vec3 n = slowNoise(ctx.time, rate, seed_, 3.5f);
        const glm::vec2 offset(n.x * radius, n.z * radius);
        motion.position.x += offset.x;
        motion.position.z += offset.y;
        // The drift velocity is what `bank` leans into. Publishing it on the state rather than
        // recomputing it there keeps the two behaviours agreeing about which way the craft is
        // going even when an author changes the radius mid-shot.
        if (started_ && ctx.dt > 1e-6) {
            const glm::vec2 v = (offset - previous_) / static_cast<float>(ctx.dt);
            state.speed = glm::length(v);
            driftVelocity_ = v;
        }
        previous_ = offset;
        started_ = true;
    }

    [[nodiscard]] glm::vec2 velocity() const { return driftVelocity_; }

private:
    float radiusDefault_, rateDefault_;
    params::Parameter<float>* radius_ = nullptr;
    params::Parameter<float>* rate_ = nullptr;
    std::vector<std::string> paths_;
    std::uint32_t seed_ = 1u;
    glm::vec2 previous_{0.0f};
    glm::vec2 driftVelocity_{0.0f};
    bool started_ = false;
};

// ---- bank ------------------------------------------------------------------------------------
//
// Lean into the direction of travel. This is the cheapest thing that makes a floating object read
// as having mass: a craft that translates without leaning looks like a sprite being slid across
// the frame. Smoothed, because the lean should lag the movement, not track it.
class Bank final : public CheckpointedBehavior<Bank> {
public:
    explicit Bank(const nlohmann::json* s)
        : degreesDefault_(readFloat(s, "degrees", 6.0f)),
          responseDefault_(readFloat(s, "responseMs", 900.0f)) {}

    [[nodiscard]] std::string_view kind() const override { return "bank"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        degrees_ = &params.add(floatDesc(prefix + "degrees", degreesDefault_, 0.0f, 90.0f));
        response_ = &params.add(floatDesc(prefix + "responseMs", responseDefault_, 1.0f, 60000.0f));
        paths_ = {prefix + "degrees", prefix + "responseMs"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }
    void reset(Rng&) override {
        lean_ = glm::vec2(0.0f);
        previous_ = glm::vec3(0.0f);
        started_ = false;
    }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        const float degrees = degrees_ != nullptr ? degrees_->value() : degreesDefault_;
        const float responseMs = response_ != nullptr ? response_->value() : responseDefault_;
        // Whatever the behaviours before this one produced, including navigation travel: bank
        // reads the accumulated motion rather than any one source, so it leans into a walk and a
        // drift alike.
        const glm::vec3 here = motion.position + state.travel;
        glm::vec2 target(0.0f);
        if (started_ && ctx.dt > 1e-6) {
            const glm::vec3 v = (here - previous_) / static_cast<float>(ctx.dt);
            target = glm::vec2(v.x, v.z) * degrees;
        }
        previous_ = here;
        started_ = true;
        const float k = lerpRate(responseMs, ctx.dt);
        lean_ += (target - lean_) * k;
        const float limit = std::max(degrees, 0.0f);
        lean_ = glm::clamp(lean_, glm::vec2(-limit), glm::vec2(limit));
        // Roll about Z for sideways travel, pitch about X for forward travel, nose down into the
        // direction of movement.
        motion.rotation.z += -lean_.x;
        motion.rotation.x += lean_.y;
    }

private:
    float degreesDefault_, responseDefault_;
    params::Parameter<float>* degrees_ = nullptr;
    params::Parameter<float>* response_ = nullptr;
    std::vector<std::string> paths_;
    glm::vec2 lean_{0.0f};
    glm::vec3 previous_{0.0f};
    bool started_ = false;
};

// ---- spin ------------------------------------------------------------------------------------
//
// A yaw *rate* that events push and damping pulls back, rather than a constant rotation. The
// difference is the whole point: a constant spin is a turntable, and an object that accelerates on
// a beat and coasts between them is reacting to the music. `baseRate` is deliberately 0 by default.
class Spin final : public CheckpointedBehavior<Spin> {
public:
    explicit Spin(const nlohmann::json* s)
        : signal_(readString(s, "signal", "audio.beat")),
          baseDefault_(readFloat(s, "baseRate", 0.0f)),
          impulseDefault_(readFloat(s, "impulse", 22.0f)),
          dampingDefault_(readFloat(s, "damping", 0.55f)),
          maxDefault_(readFloat(s, "maxRate", 90.0f)) {}

    [[nodiscard]] std::string_view kind() const override { return "spin"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        base_ = &params.add(floatDesc(prefix + "baseRate", baseDefault_, -720.0f, 720.0f));
        impulse_ = &params.add(floatDesc(prefix + "impulse", impulseDefault_, -720.0f, 720.0f));
        damping_ = &params.add(floatDesc(prefix + "damping", dampingDefault_, 0.0f, 20.0f));
        max_ = &params.add(floatDesc(prefix + "maxRate", maxDefault_, 0.0f, 2000.0f));
        paths_ = {prefix + "baseRate", prefix + "impulse", prefix + "damping", prefix + "maxRate"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }
    void reset(Rng&) override {
        angle_ = 0.0f;
        rate_ = 0.0f;
    }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        const float base = base_ != nullptr ? base_->value() : baseDefault_;
        const float impulse = impulse_ != nullptr ? impulse_->value() : impulseDefault_;
        const float damping = damping_ != nullptr ? damping_->value() : dampingDefault_;
        const float maxRate = max_ != nullptr ? max_->value() : maxDefault_;
        if (ctx.event(signal_)) {
            rate_ += impulse * std::max(ctx.signal(signal_), 0.25f);
        }
        // Exponential return to the base rate; frame-rate independent so a 30 fps offline render
        // and a 120 fps window decelerate identically.
        const float k = 1.0f - std::exp(-damping * static_cast<float>(ctx.dt));
        rate_ += (base - rate_) * k;
        rate_ = std::clamp(rate_, -maxRate, maxRate);
        angle_ += rate_ * static_cast<float>(ctx.dt);
        angle_ = std::fmod(angle_, 360.0f);
        motion.rotation.y += angle_;
        state.turnRate = rate_ / kDegrees;
    }

private:
    std::string signal_;
    float baseDefault_, impulseDefault_, dampingDefault_, maxDefault_;
    params::Parameter<float>* base_ = nullptr;
    params::Parameter<float>* impulse_ = nullptr;
    params::Parameter<float>* damping_ = nullptr;
    params::Parameter<float>* max_ = nullptr;
    std::vector<std::string> paths_;
    float angle_ = 0.0f;
    float rate_ = 0.0f;
};

// ---- wander ----------------------------------------------------------------------------------
//
// Pick somewhere navigable, walk there, pause, repeat. The navigation layer answers "may I stand
// here" and "which way do I go"; this decides when to ask. Seeded throughout: the same scene, the
// same seed and the same frame produce the same walk, which is what an offline render needs.
// **Walking out of a crowd, for anything that stands on the ground (ADR-240, ADR-351).**
//
// Lifted out of `Explore` verbatim -- the same expressions in the same order, with the same
// constant -- because `Explore` was the only thing in the engine that did it, and ADR-333 moved
// the decider out of `Explore` without moving the body. A `decide` character declared no radius
// and was pushed by nobody, so two of them walked through each other: measured on
// `glowmere-valley-3`, the `watcher` and the `elder` closed to 0.238 m with a combined width of
// 1.8 m.
//
// Separation rather than avoidance: a body that planned around everyone else would replan every
// time anyone walked past, and two bodies that each waited for the other would deadlock.
//
// A *speed*, not a step. `crowdSeparation` returns half the overlap and moving the body that far
// in one frame is frame-rate dependent and enormous -- ADR-240 measured two bodies travelling
// against their own facing on a fifth of their moving frames, every one of them a crowd overlap.
// Each body walks out of its own half of the overlap over half a second, integrated against the
// real dt, and never faster than it walks.
//
// Costs nothing and does nothing where `state.radius` is 0, which is every body in this
// repository that does not ask for it.
//
// ADR-831: `stepping` is the fraction of a stride the body is taking this frame -- 1 for `ground`
// and for a walk, the mover's facing alignment while it pivots. A body does not walk backwards out
// of an overlap: the push used to run at its 1 m/s floor through a turn in place, and Rook slid
// 0.26 m backwards past Tide across an `Idle_turn` with his feet still.
void separateFromCrowd(const BehaviorContext& ctx, EntityState& state, float speed, float dt,
                       float stepping = 1.0f) {
    if (ctx.world == nullptr || state.radius <= 0.0f || dt <= 0.0f) {
        return;
    }
    const glm::vec3 among = state.position();
    const glm::vec2 apart =
        ctx.world->crowdSeparation(ctx.self, glm::vec2(among.x, among.z), state.radius);
    const float distance = glm::length(apart);
    if (distance <= 1e-4f) {
        return;
    }
    constexpr float kSeparationSeconds = 0.5f;
    const float apartSpeed = std::min(distance / kSeparationSeconds, std::max(speed, 1.0f));
    const float limit = std::min(distance, apartSpeed * dt);
    glm::vec2 push = apart / distance * limit;
    // ADR-831: the part of the push that would carry the body backwards waits for the body to be
    // stepping. Sideways and forwards it still makes room at once -- two bodies must not stand in
    // each other (§11) -- but a pivot is not a moonwalk.
    const glm::vec2 facing(std::sin(state.yaw), std::cos(state.yaw));
    const float along = glm::dot(push, facing);
    if (along < 0.0f) {
        push -= facing * (along * (1.0f - std::clamp(stepping, 0.0f, 1.0f)));
    }
    state.travel.x += push.x;
    state.travel.z += push.y;
    // ADR-835 (Phase B §39): the correction is also published as what it is -- a velocity the body
    // was given on top of the one it asked for -- so the motion tier, which is handed
    // `desiredVelocity + steering`, sees the body moving the way it actually moves rather than
    // walking straight while the crowd slides it sideways.
    state.intent.steering += glm::vec3(push.x, 0.0f, push.y) / dt;
}

class Wander final : public CheckpointedBehavior<Wander> {
public:
    explicit Wander(const nlohmann::json* s)
        : speedDefault_(readFloat(s, "speed", 1.6f)),
          runSpeedDefault_(readFloat(s, "runSpeed", 4.0f)),
          turnDefault_(readFloat(s, "turnRate", 140.0f)),
          arriveDefault_(readFloat(s, "arrive", 1.2f)),
          minRangeDefault_(readFloat(s, "minRange", 8.0f)),
          maxRangeDefault_(readFloat(s, "maxRange", 30.0f)),
          pauseMinDefault_(readFloat(s, "pauseMin", 1.5f)),
          pauseMaxDefault_(readFloat(s, "pauseMax", 6.0f)),
          homeDefault_(readFloat(s, "homeRadius", 0.0f)),
          // ADR-907 and 908. See `update` for what each one changes and why its default is what
          // it is; every one of them is a registered parameter, so a scene can keyframe it.
          spreadDefault_(readFloat(s, "headingSpread", 60.0f)),
          // 12 degrees by default: the line ADR-910's analyzer calls steep, so a wanderer nobody
          // tuned keeps its destinations and its walks off ground a viewer reads as a hillside (the
          // owner's §11). 0 is the world's own cliff rule and nothing more, for a scene whose
          // creatures climb.
          maxSlopeDefault_(readFloat(s, "maxSlope", 12.0f)),
          radiusDefault_(readFloat(s, "turnRadius", 0.0f)),
          arrivalDefault_(readFloat(s, "arrival", 2.0f)) {}

    [[nodiscard]] std::string_view kind() const override { return "wander"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        // Every knob in words (the UI reach rule): these are what an artist watching an animal
        // graze reaches for, and a slider reading "pauseMax" says nothing about the picture.
        speed_ = &params.add(
            floatDesc(prefix + "speed", speedDefault_, 0.0f, 40.0f, "walking speed (metres a second)"));
        runSpeed_ = &params.add(
            floatDesc(prefix + "runSpeed", runSpeedDefault_, 0.0f, 60.0f, "running speed (metres a second)"));
        turn_ = &params.add(
            floatDesc(prefix + "turnRate", turnDefault_, 1.0f, 1440.0f, "turn rate (degrees a second)"));
        arrive_ = &params.add(
            floatDesc(prefix + "arrive", arriveDefault_, 0.05f, 20.0f, "counts as arrived within (m)"));
        minRange_ =
            &params.add(floatDesc(prefix + "minRange", minRangeDefault_, 0.0f, 500.0f, "shortest walk (m)"));
        maxRange_ =
            &params.add(floatDesc(prefix + "maxRange", maxRangeDefault_, 0.5f, 1000.0f, "longest walk (m)"));
        pauseMin_ = &params.add(
            floatDesc(prefix + "pauseMin", pauseMinDefault_, 0.0f, 300.0f, "shortest pause between walks (s)"));
        pauseMax_ = &params.add(
            floatDesc(prefix + "pauseMax", pauseMaxDefault_, 0.0f, 600.0f, "longest pause between walks (s)"));
        home_ = &params.add(
            floatDesc(prefix + "homeRadius", homeDefault_, 0.0f, 4000.0f, "stays this near home (m, 0 = roams)"));
        spread_ = &params.add(floatDesc(prefix + "headingSpread", spreadDefault_, 0.0f, 180.0f,
                                        "how far off straight ahead it wanders (deg)"));
        maxSlope_ = &params.add(floatDesc(prefix + "maxSlope", maxSlopeDefault_, 0.0f, 89.0f,
                                          "steepest ground it walks on (deg, 0 = any)"));
        radius_ = &params.add(floatDesc(prefix + "turnRadius", radiusDefault_, 0.0f, 100.0f,
                                        "turn radius (m, 0 = from speed and turn rate)"));
        arrival_ = &params.add(floatDesc(prefix + "arrival", arrivalDefault_, 0.0f, 100.0f,
                                         "slows down over the last (m)"));
        paths_ = {prefix + "speed",         prefix + "runSpeed", prefix + "turnRate",   prefix + "arrive",
                  prefix + "minRange",      prefix + "maxRange", prefix + "pauseMin",   prefix + "pauseMax",
                  prefix + "homeRadius",    prefix + "headingSpread", prefix + "maxSlope",
                  prefix + "turnRadius",    prefix + "arrival"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }
    void reset(Rng& rng) override {
        hasDestination_ = false;
        pause_ = rng.range(0.0f, 2.0f);
        pace_ = 0.0f;
        escape_.reset();
    }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        (void)motion;
        // A higher authority is driving this body: an action, a schedule or a director override
        // (ADR-091, ADR-096). Yield by *keeping everything*: the destination and the pause timer
        // are untouched, so when the order ends the walk carries on to the same place rather than
        // picking a new one. Speed is deliberately not zeroed here -- whoever is driving has
        // already written it, and overwriting it would make a directed walk stand still.
        //
        // ADR-907: and the pace is *taken* from whoever is driving, so a body handed back mid-walk
        // eases on from the speed it has rather than from a standstill or from a stale pace of its
        // own.
        if (state.driven) {
            pace_ = std::max(0.0f, state.speed);
            return;
        }
        // Something with the character's attention has it. Travel is what a character does when
        // nothing else is happening, so it yields rather than competing: the destination and the
        // pause timer are kept, and the walk resumes from where it stopped.
        if (state.activity == Activity::Observe || state.activity == Activity::React) {
            state.speed = 0.0f;
            pace_ = 0.0f;
            return;
        }
        const float speed = param(speed_, speedDefault_);
        const float arrive = param(arrive_, arriveDefault_);
        const float turnRate = param(turn_, turnDefault_) / kDegrees;
        const glm::vec3 here = state.position();
        const glm::vec2 flat(here.x, here.z);
        const GaitSettings gait = ctx.gait != nullptr ? *ctx.gait : GaitSettings{};
        const auto dt = static_cast<float>(ctx.dt);
        // ADR-908: the circle this body turns on while it walks. 0 is not "no circle" here, it is
        // the circle the body's own speed and turn rate already describe -- speed / turnRate, the
        // tightest turn it could make at full pace -- so a wanderer nobody tuned still walks through
        // its turns and never stops to pivot out of one. An author who wants a wider, heavier turn
        // says how wide.
        const float authoredRadius = param(radius_, radiusDefault_);
        const TurnSettings turning{turnRate, authoredRadius > 0.0f ? authoredRadius
                                             : (turnRate > 1e-4f ? speed / turnRate : 0.0f)};

        if (pause_ > 0.0f) {
            pause_ -= dt;
            escape_.reset();
            coast(ctx, state, gait);
            return;
        }
        if (!hasDestination_) {
            if (pick(ctx, state, flat, turning)) {
                hasDestination_ = true;
            } else if (escapeToNavigable(ctx.nav, escape_, state, speed, turnRate, ctx.dt)) {
                // Not boxed in: *off the navigable set*, where the rejection sampler can find
                // nothing in the annulus because the body's own neighbourhood is not walkable.
                // ADR-162's walk back onto the path, which `explore` has had since then and
                // `wander` never did -- see the note on the steering branch below.
                pace_ = state.speed;
                return;
            } else {
                // Nowhere to go. Wait a beat and ask again rather than retrying every frame: a
                // character boxed in by terrain should stand still, not burn the frame on
                // rejection sampling.
                //
                // And *say* it is standing still. `EntityState::speed` is not cleared between
                // frames -- whoever is driving owns it -- so returning without writing it leaves
                // last frame's number standing, and the gait picks a walk clip from it. A body
                // playing a walk cycle and going nowhere is the `sage` defect (ADR-199), in
                // miniature and repeated: measured over the shipped farm it was 54% of the frames
                // an animal was "commanded to move".
                pause_ = 1.0f;
                pace_ = 0.0f;
                state.speed = 0.0f;
                state.activity = Activity::Idle;
                return;
            }
        }

        const glm::vec2 toGoal = destination_ - flat;
        const float distance = glm::length(toGoal);
        if (distance <= arrive) {
            arrived(ctx, state, gait);
            return;
        }

        glm::vec2 direction = toGoal / distance;
        if (ctx.nav != nullptr && ctx.nav->valid()) {
            // ADR-908: looking at least a turn and a half ahead, so a body that has to walk round
            // something has room to do it on its circle rather than finding the trunk inside it.
            const float lookahead = std::max({speed * 1.5f, 2.0f, turning.radius * 1.5f});
            const glm::vec2 steered = ctx.nav->steer(flat, destination_, lookahead);
            if (glm::length(steered) > 0.5f) {
                direction = steered;
            } else if (escapeToNavigable(ctx.nav, escape_, state, speed, turnRate, ctx.dt)) {
                // Not blocked by the world: standing *off the navigable set*, where `pathClear`
                // samples from the body's own position outward and so every ray fails whichever
                // way it points, however wide the fan reaches (ADR-162). The two branches are
                // indistinguishable from inside the steering fan and they are not the same
                // situation: one is a pause and the other is a wedge. `explore` was given the walk
                // back onto the path when ADR-162 found this and `wander` never was, so a farm
                // animal that stepped off the walkable set stood still in half-second increments
                // until something else moved it -- measured on the shipped scene at **22.28 s**
                // for one chick, against a worst of one authored pause for every other animal
                // (ADR-240).
                //
                // Both conditions are required, and the pair is what keeps this rare: a body can
                // be off the navigable set and still perfectly able to walk, because `pathClear`
                // starts sampling a quarter of a metre *ahead* of it. Firing on the predicate
                // alone hijacks a body that was travelling fine -- measured, it took one sheep
                // from 63.6 m of travel in ninety seconds to 24.3 m.
                //
                // The destination is kept: it may still be reachable once the body is back on the
                // path, and re-picking one every frame is rejection sampling nobody asked for.
                pace_ = state.speed;
                return;
            } else {
                // Every way out is blocked. Drop the destination rather than grinding into a
                // hillside; the next pick will be somewhere else -- and stop claiming to be moving,
                // for the reason above. A hard stop, deliberately: easing on into a way that is
                // blocked is walking into it.
                hasDestination_ = false;
                pause_ = 0.5f;
                pace_ = 0.0f;
                state.speed = 0.0f;
                state.activity = Activity::Idle;
                return;
            }
        }

        // **The turn (ADR-908).** The old rule turned toward the heading at `turnRate` and travelled
        // at the cosine of what was left, so every turn over 90 degrees -- and a uniformly random
        // destination is over 90 degrees half the time -- was a dead stop and a pivot on the spot:
        // measured on GV3's twelve animals, 27 to 44% of all the turning they did was done
        // standing. Now a moving body turns no faster than its pace allows on its circle and keeps
        // at least half its pace through the turn; only a body at rest pivots.
        const float wanted = std::atan2(direction.x, direction.y); // direction is XZ in a vec2
        const float error = angleDelta(state.yaw, wanted);
        // A destination the body cannot reach on its circle -- a steering detour swung it wide, or
        // it was drawn on the circle's edge -- is reached. It was only ever somewhere to walk
        // toward, and pivoting to make it exact is the thing ADR-908 exists to stop.
        if (insideTurn(turning, pace_, distance, error)) {
            arrived(ctx, state, gait);
            return;
        }

        // **The pace (ADR-907).** Eased by the body's own gait, the numbers the action tier has
        // always eased with: up at `accel`, down at `decel`. And slowed into the destination --
        // never faster than it can still stop from in the distance left, and inside `arrival`
        // metres in proportion to what is left of them, Reynolds' arrive -- so an animal walks
        // up to the place it was going to and settles rather than halting in one frame while its
        // legs, which the speed limiter ramps separately, go on walking for another half second.
        float desired = speed * turnPace(turning, pace_, error);
        // The steering fan checked `direction`; a body walking through its turn travels along its
        // heading, which is not `direction` until the turn is done. Where the heading is not clear
        // for as far as the body needs to stop, the turn is not walked: it brakes, and at rest
        // pivots onto the checked way -- the action tier's rule (action.cpp), which found a GV3 alien
        // standing off the walkable set after walking a turn into ground nobody had looked at. Only
        // for a body on the walkable set, for the reason given there: from off it every line fails.
        if (desired > 0.0f && std::abs(error) > kHeadingCheck && ctx.nav != nullptr && ctx.nav->valid() &&
            ctx.nav->navigable(flat)) {
            const glm::vec2 facing(std::sin(state.yaw), std::cos(state.yaw));
            const float stopping = pace_ * pace_ / (2.0f * std::max(gait.decel, 0.1f));
            if (!ctx.nav->pathClear(flat, flat + facing * std::max(1.0f, stopping + 0.5f))) {
                desired = 0.0f;
            }
        }
        const float beyond = std::max(0.0f, distance - arrive);
        desired = std::min(desired, std::sqrt(2.0f * std::max(gait.decel, 0.0f) * beyond));
        const float arrival = param(arrival_, arrivalDefault_);
        if (arrival > 0.0f) {
            desired = std::min(desired, speed * std::clamp(beyond / arrival, 0.2f, 1.0f));
        }
        const float before = pace_;
        pace_ = Gait::approach(pace_, desired, gait.accel, gait.decel, ctx.dt);
        // Then the turn: no tighter than the circle at the slower of the two paces, or a pivot for
        // a body that is at rest this step (gait.hpp).
        const float cap = turnCap(turning, before, pace_) * dt;
        const float turned = std::clamp(error, -cap, cap);
        state.yaw += turned;
        state.turnRate = turned / std::max(dt, 1e-4f);
        const float travelSpeed = std::min(pace_, distance / std::max(dt, 1e-4f));
        const glm::vec2 heading(std::sin(state.yaw), std::cos(state.yaw));
        const glm::vec2 move = heading * travelSpeed * dt;
        state.travel.x += move.x;
        state.travel.z += move.y;
        state.speed = travelSpeed;
        const float runSpeed = param(runSpeed_, runSpeedDefault_);
        state.activity = travelSpeed > runSpeed * 0.75f ? Activity::Run
                         : travelSpeed > 0.05f          ? Activity::Walk
                                                        : Activity::Turn;
        groundTo(ctx, state);
    }

private:
    [[nodiscard]] static float param(const params::Parameter<float>* p, float fallback) {
        return p != nullptr ? p->value() : fallback;
    }

    // Stay on the ground. The navigator's height query is the same one the terrain mesh was built
    // from, so a walker never floats above or sinks into the surface it is standing on.
    static void groundTo(const BehaviorContext& ctx, EntityState& state) {
        if (ctx.nav != nullptr && ctx.nav->valid()) {
            const glm::vec3 p = state.position();
            state.travel.y = ctx.nav->groundHeight(glm::vec2(p.x, p.z)) - state.anchor.y;
        }
    }

    // The destination is reached: pause, and let the pace run down rather than stopping dead.
    void arrived(const BehaviorContext& ctx, EntityState& state, const GaitSettings& gait) {
        hasDestination_ = false;
        const float lo = param(pauseMin_, pauseMinDefault_);
        const float hi = param(pauseMax_, pauseMaxDefault_);
        pause_ = ctx.rng != nullptr ? ctx.rng->range(std::min(lo, hi), std::max(lo, hi)) : lo;
        coast(ctx, state, gait);
    }

    // **ADR-907: a stop is finished, not imposed.** Whatever pace the body still has when it
    // arrives runs down at its own `decel` along the way it is facing. The arrival above has
    // already slowed it to almost nothing, so this is centimetres; what it removes is the frame in
    // which a walking body became a standing one.
    void coast(const BehaviorContext& ctx, EntityState& state, const GaitSettings& gait) {
        if (pace_ <= 0.0f) {
            state.speed = 0.0f;
            if (state.activity == Activity::Walk || state.activity == Activity::Run) {
                state.activity = Activity::Idle;
            }
            return;
        }
        pace_ = Gait::approach(pace_, 0.0f, gait.accel, gait.decel, ctx.dt);
        const auto dt = static_cast<float>(ctx.dt);
        const glm::vec2 heading(std::sin(state.yaw), std::cos(state.yaw));
        state.travel.x += heading.x * pace_ * dt;
        state.travel.z += heading.y * pace_ * dt;
        state.speed = pace_;
        state.activity = pace_ > 0.05f ? Activity::Walk : Activity::Idle;
        groundTo(ctx, state);
    }

    // **Where next (ADR-907).** The old draw was a uniformly random direction, re-centred on home
    // once the body was past its radius -- so half of all destinations lay behind the body and
    // every one drawn from outside home was a trip straight back to it. Measured over GV3's twelve
    // animals: 128 of 258 stops were followed by a turn of more than 90 degrees, and each of those
    // began with a dead stop and a pivot.
    //
    // Now the draw is a cone about the way the body is facing, `headingSpread` either side, which
    // **leans** toward home as the body nears the edge of its territory rather than jumping to it:
    // the lean starts at half the home radius and is complete at the edge. Cone and lean together
    // never reach past 90 degrees from the way the body faces, and that number is chosen, not
    // tuned: a walk-through mover at rest pivots only while its way is more than 90 degrees off
    // (`turnPace`), so a destination within 90 degrees is walked out to on a curve from the first
    // step and one beyond it is not. Measured on the regression gate, capping the lean at 135
    // degrees instead left 7% of a wanderer's turning done standing; at 90 it is 0.2%, and a body
    // far from home comes back round in two or three legs on a curve rather than in one reversal.
    // Candidates the body could only reach by a pivot (inside its turning circle), ones that would
    // take it further out of its territory, and -- with `maxSlope` -- ones whose ground or straight
    // walk is steeper than the body should be on, are not offered.
    //
    // A cone can come up empty where a whole circle would not: a body facing a river bank, the
    // world's edge, a cliff, a flank steeper than `maxSlope`. Then the whole circle is asked, with
    // no turning circle -- the walk out of a dead end is allowed to start with a pivot.
    //
    // With a slope limit and nothing gentle anywhere in reach -- a body standing on a flank, where
    // every walk starts on steep ground -- it settles for the gentlest ground to stand on
    // (`DestinationRequest::gentlestFallback`), in this order:
    //   * ahead, on its circle, and no steeper than where it stands: it keeps walking, down or along
    //     the hill, and never up it;
    //   * anywhere, no steeper than where it stands: the way down is behind it, and it turns;
    //   * anywhere at all: somewhere steeper is the only way on, which is rare.
    // Only when even that is empty is the body boxed in. The first cut asked the whole circle for
    // the gentlest *walk* straight away: on GV2-multicam's four flank-anchored animals, every walk
    // off a flank is as steep as the flank, so the pick was at random -- behind the body as often as
    // ahead -- and they paced between the same few spots (horse-2's A->B->A revisits went from 5 to
    // 10, cow-23's turns over 90 degrees at a stop from 13 to 17) while standing on the flank as
    // long as before.
    bool pick(const BehaviorContext& ctx, const EntityState& state, glm::vec2 flat, const TurnSettings& turning) {
        if (ctx.nav == nullptr || ctx.rng == nullptr) {
            return false;
        }
        constexpr float kPiF = 3.14159265358979323846f;
        DestinationRequest request;
        request.minRadius = param(minRange_, minRangeDefault_);
        request.maxRadius = param(maxRange_, maxRangeDefault_);
        request.spread = std::clamp(param(spread_, spreadDefault_), 0.0f, 180.0f) / kDegrees;
        request.turnRadius = turning.radius;
        request.maxSlopeDegrees = param(maxSlope_, maxSlopeDefault_);
        request.heading = state.yaw;
        const float home = param(home_, homeDefault_);
        if (home > 0.0f) {
            const glm::vec2 anchor(state.anchor.x, state.anchor.z);
            request.home = anchor;
            request.homeRadius = home;
            const glm::vec2 toHome = anchor - flat;
            const float away = glm::length(toHome);
            if (away > 1e-3f) {
                const float weight = std::clamp((away / home - 0.5f) / 0.5f, 0.0f, 1.0f);
                const float most = std::clamp(0.5f * kPiF - request.spread, 0.0f, 0.5f * kPiF);
                const float toward = angleDelta(state.yaw, std::atan2(toHome.x, toHome.y));
                request.heading = state.yaw + std::clamp(weight * toward, -most, most);
            }
        }
        if (ctx.nav->pickDestination(*ctx.rng, flat, request, destination_)) {
            return true;
        }
        const float cone = request.spread;
        request.turnRadius = 0.0f;
        if (request.spread < kPiF) {
            request.spread = kPiF;
            if (ctx.nav->pickDestination(*ctx.rng, flat, request, destination_)) {
                return true;
            }
        }
        if (request.maxSlopeDegrees <= 0.0f) {
            return false;
        }
        // Nothing gentle anywhere in reach: the gentlest ground to stand on, ahead first, and never
        // up the hill while any other way is on offer. Half a degree of allowance so the contour of
        // a hill counts as level with the spot the body is standing on.
        request.gentlestFallback = true;
        request.fallbackCeilingDegrees = ctx.nav->slopeDegrees(flat) + 0.5f;
        if (cone < kPiF) {
            request.spread = cone;
            request.turnRadius = turning.radius;
            if (ctx.nav->pickDestination(*ctx.rng, flat, request, destination_)) {
                return true;
            }
            request.spread = kPiF;
            request.turnRadius = 0.0f;
        }
        if (ctx.nav->pickDestination(*ctx.rng, flat, request, destination_)) {
            return true;
        }
        request.fallbackCeilingDegrees = std::numeric_limits<float>::infinity();
        return ctx.nav->pickDestination(*ctx.rng, flat, request, destination_);
    }

    float speedDefault_, runSpeedDefault_, turnDefault_, arriveDefault_;
    float minRangeDefault_, maxRangeDefault_, pauseMinDefault_, pauseMaxDefault_, homeDefault_;
    float spreadDefault_, maxSlopeDefault_, radiusDefault_, arrivalDefault_;
    params::Parameter<float>* speed_ = nullptr;
    params::Parameter<float>* runSpeed_ = nullptr;
    params::Parameter<float>* turn_ = nullptr;
    params::Parameter<float>* arrive_ = nullptr;
    params::Parameter<float>* minRange_ = nullptr;
    params::Parameter<float>* maxRange_ = nullptr;
    params::Parameter<float>* pauseMin_ = nullptr;
    params::Parameter<float>* pauseMax_ = nullptr;
    params::Parameter<float>* home_ = nullptr;
    params::Parameter<float>* spread_ = nullptr;
    params::Parameter<float>* maxSlope_ = nullptr;
    params::Parameter<float>* radius_ = nullptr;
    params::Parameter<float>* arrival_ = nullptr;
    std::vector<std::string> paths_;
    glm::vec2 destination_{0.0f};
    bool hasDestination_ = false;
    float pause_ = 0.0f;
    // ADR-907: the pace the body is actually walking at, eased by its gait. Checkpointed with the
    // rest of the behaviour (ADR-700 copies it whole) and reset with it on a seek.
    float pace_ = 0.0f;
    EscapeMemory escape_;
};

// ---- lookAt ----------------------------------------------------------------------------------
//
// Turn to face something, at a limited rate. Reads `state.lookTarget` when another behaviour has
// set one this frame, and falls back to a fixed target named in the scene file. Writes yaw rather
// than a rotation offset so navigation and facing agree about which way the body points.
class LookAt final : public CheckpointedBehavior<LookAt> {
public:
    explicit LookAt(const nlohmann::json* s)
        : target_(readString(s, "target", "")),
          turnDefault_(readFloat(s, "turnRate", 70.0f)),
          weightDefault_(readFloat(s, "weight", 1.0f)) {}

    [[nodiscard]] std::string_view kind() const override { return "lookAt"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        turn_ = &params.add(floatDesc(prefix + "turnRate", turnDefault_, 0.0f, 1440.0f));
        weight_ = &params.add(floatDesc(prefix + "weight", weightDefault_, 0.0f, 1.0f));
        paths_ = {prefix + "turnRate", prefix + "weight"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }
    void reset(Rng&) override {}

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        (void)motion;
        glm::vec3 point{0.0f};
        bool have = state.hasLookTarget;
        if (have) {
            point = state.lookTarget;
        } else if (!target_.empty() && ctx.world != nullptr) {
            have = ctx.world->pointOfInterest(target_, point);
            if (have) {
                state.lookTarget = point;
                state.hasLookTarget = true;
            }
        }
        if (!have) {
            return;
        }
        // A character that is going somewhere faces where it is going. Turning the *body* towards
        // something while walking elsewhere is not a compromise between the two, it is a character
        // that strafes -- and worse, it drives the travel speed to zero, because locomotion scales
        // its pace by how well the body is aligned with its heading. So while travelling this
        // publishes the look target and leaves the yaw alone: where the eyes and head go on top of
        // a walk cycle is the animation layer's business, and LocomotionState carries it there.
        if (state.activity == Activity::Walk || state.activity == Activity::Run) {
            return;
        }
        // And the same again when an action owns the body. A character told to walk to the
        // nightstand may look at the window on the way; it may not turn to face it.
        if (state.driven) {
            return;
        }
        const float weight = weight_ != nullptr ? weight_->value() : weightDefault_;
        if (weight <= 0.0f) {
            return;
        }
        const glm::vec3 here = state.position();
        const glm::vec2 delta(point.x - here.x, point.z - here.z);
        if (glm::length(delta) < 1e-3f) {
            return;
        }
        const float wanted = std::atan2(delta.x, delta.y);
        const float turnRate = (turn_ != nullptr ? turn_->value() : turnDefault_) / kDegrees;
        const float step = turnRate * weight * static_cast<float>(ctx.dt);
        const float d = angleDelta(state.yaw, wanted);
        const float applied = std::clamp(d, -step, step);
        state.yaw += applied;
        // **Publish the rate as well as the activity, because the consumer reads the rate.**
        //
        // `Gait::select` does not trust a locomotor proposal -- `Activity::Turn` is one, so it is
        // discarded and re-derived from `speed` and `turnRate`. This was the only turner in the
        // engine that wrote the activity and not the field, so a standing body rotating at
        // 120 deg/s came out `Idle` on 599 of 600 frames (ADR-619). **Writing the activity alone
        // is not publishing a turn.**
        //
        // Both writes are guarded on nothing else driving the body -- `LookAt` defers, and a
        // character that is walking already has a turn rate from the behaviour walking it -- but
        // **on different quantities, and that distinction is the whole of the fix.** The activity
        // is claimed when there is a meaningful angle still to cover (`d`, the remaining error).
        // The rate reports what the body **actually did** (`applied`), which is not the same
        // thing: a character tracking a moving target holds a small error while turning steadily,
        // so a rate guarded on the error goes unpublished on exactly the frames it is turning
        // hardest. The first version of this fix made that mistake and read as correct only
        // because `turnRate` was still latching a stale value from an earlier frame.
        if (state.activity == Activity::Idle) {
            if (std::abs(applied) > 1e-6f) {
                state.turnRate = applied / std::max(static_cast<float>(ctx.dt), 1e-4f);
            }
            if (std::abs(d) > 0.05f) {
                state.activity = Activity::Turn;
            }
        }
    }

private:
    std::string target_;
    float turnDefault_, weightDefault_;
    params::Parameter<float>* turn_ = nullptr;
    params::Parameter<float>* weight_ = nullptr;
    std::vector<std::string> paths_;
};

// ---- interest --------------------------------------------------------------------------------
//
// What makes a character read as inhabited rather than driven: it stops for no reason anyone can
// see, looks at something, and carries on. Probabilistic with randomised dwell times, and seeded
// so an offline render of the same second is the same second every time.
//
// A strong audio event turns it towards whatever it finds interesting -- which is the reusable
// shape of "react to the music" for any character, not a rule about this one.
class Interest final : public CheckpointedBehavior<Interest> {
public:
    explicit Interest(const nlohmann::json* s)
        : signal_(readString(s, "signal", "music.impact")),
          subjects_(readStrings(s, "subjects")),
          observeDefault_(readFloat(s, "observeChance", 0.45f)),
          minDwellDefault_(readFloat(s, "minDwell", 2.0f)),
          maxDwellDefault_(readFloat(s, "maxDwell", 7.0f)),
          thresholdDefault_(readFloat(s, "alertThreshold", 0.45f)),
          decayDefault_(readFloat(s, "reactionDecay", 1.4f)),
          cooldownDefault_(readFloat(s, "reactionCooldown", 3.0f)) {}

    [[nodiscard]] std::string_view kind() const override { return "interest"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        observe_ = &params.add(floatDesc(prefix + "observeChance", observeDefault_, 0.0f, 1.0f));
        minDwell_ = &params.add(floatDesc(prefix + "minDwell", minDwellDefault_, 0.0f, 300.0f));
        maxDwell_ = &params.add(floatDesc(prefix + "maxDwell", maxDwellDefault_, 0.0f, 600.0f));
        threshold_ = &params.add(floatDesc(prefix + "alertThreshold", thresholdDefault_, 0.0f, 4.0f));
        decay_ = &params.add(floatDesc(prefix + "reactionDecay", decayDefault_, 0.01f, 40.0f));
        cooldown_ = &params.add(floatDesc(prefix + "reactionCooldown", cooldownDefault_, 0.0f, 120.0f));
        paths_ = {prefix + "observeChance",  prefix + "minDwell",      prefix + "maxDwell",
                  prefix + "alertThreshold", prefix + "reactionDecay", prefix + "reactionCooldown"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }
    void reset(Rng& rng) override {
        observing_ = false;
        dwell_ = rng.range(0.5f, 3.0f);
        subject_ = subjects_.empty() ? 0 : rng.nextU32() % static_cast<std::uint32_t>(subjects_.size());
        reaction_ = 0.0f;
        cooldownLeft_ = 0.0f;
    }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        (void)motion;
        const float decay = decay_ != nullptr ? decay_->value() : decayDefault_;
        reaction_ = std::max(0.0f, reaction_ - decay * static_cast<float>(ctx.dt));

        // A strong event turns the character's attention, briefly. Deliberately *not* a state
        // change: an earlier version set `observing_` here and re-rolled the dwell, which on a
        // percussive track meant every impact interrupted the one before it and the character
        // never walked again -- it stood still for ninety seconds looking startled. A reaction is
        // punctuation. It decays on its own, it does not stop a walk (the animation layer blends a
        // flinch over whatever gait is playing, which is what LocomotionState::reaction is for),
        // and a cooldown stops a dense passage from firing it continuously.
        const float threshold = threshold_ != nullptr ? threshold_->value() : thresholdDefault_;
        cooldownLeft_ = std::max(0.0f, cooldownLeft_ - static_cast<float>(ctx.dt));
        if (cooldownLeft_ <= 0.0f && ctx.event(signal_) && ctx.signal(signal_) >= threshold) {
            reaction_ = std::min(1.0f, ctx.signal(signal_));
            cooldownLeft_ = cooldown_ != nullptr ? cooldown_->value() : cooldownDefault_;
            if (!subjects_.empty() && ctx.rng != nullptr) {
                subject_ = ctx.rng->nextU32() % static_cast<std::uint32_t>(subjects_.size());
                startled_ = true;
            }
        }

        dwell_ -= static_cast<float>(ctx.dt);
        if (dwell_ <= 0.0f) {
            const float chance = observe_ != nullptr ? observe_->value() : observeDefault_;
            const float roll = ctx.rng != nullptr ? ctx.rng->nextFloat() : 0.0f;
            observing_ = roll < chance;
            dwell_ = pickDwell(ctx);
            if (observing_ && !subjects_.empty() && ctx.rng != nullptr) {
                subject_ = ctx.rng->nextU32() % static_cast<std::uint32_t>(subjects_.size());
            }
        }

        state.reaction = std::max(state.reaction, reaction_);
        if (reaction_ <= 0.15f) {
            startled_ = false;
        }
        // Attend while observing, or while a fresh reaction is still fading. Only *observing*
        // stops the feet; a reaction turns the head and lets the walk carry on.
        if (!observing_ && !startled_) {
            return;
        }
        // Under orders, interest still names a subject and still raises a reaction -- a directed
        // character can flinch at a drum hit and glance at a window -- but it does not stop the
        // feet. Stopping is a decision, and the decision is not this behaviour's to make while
        // something above it is driving.
        if (observing_ && !state.driven) {
            state.speed = 0.0f;
            state.activity = Activity::Observe;
        }
        // What is worth attending to. `lookAt` does the turning; this only names the subject,
        // which is the division that lets either be replaced without touching the other.
        if (subjects_.empty() || ctx.world == nullptr) {
            return;
        }
        glm::vec3 point{0.0f};
        if (ctx.world->pointOfInterest(subjects_[subject_], point)) {
            state.lookTarget = point;
            state.hasLookTarget = true;
        }
    }

private:
    [[nodiscard]] float pickDwell(const BehaviorContext& ctx) const {
        const float lo = minDwell_ != nullptr ? minDwell_->value() : minDwellDefault_;
        const float hi = maxDwell_ != nullptr ? maxDwell_->value() : maxDwellDefault_;
        if (ctx.rng == nullptr) {
            return lo;
        }
        return ctx.rng->range(std::min(lo, hi), std::max(lo, hi));
    }

    std::string signal_;
    std::vector<std::string> subjects_;
    float observeDefault_, minDwellDefault_, maxDwellDefault_, thresholdDefault_, decayDefault_;
    float cooldownDefault_;
    params::Parameter<float>* observe_ = nullptr;
    params::Parameter<float>* minDwell_ = nullptr;
    params::Parameter<float>* maxDwell_ = nullptr;
    params::Parameter<float>* threshold_ = nullptr;
    params::Parameter<float>* decay_ = nullptr;
    params::Parameter<float>* cooldown_ = nullptr;
    std::vector<std::string> paths_;
    bool observing_ = false;
    bool startled_ = false;
    float cooldownLeft_ = 0.0f;
    float dwell_ = 0.0f;
    float reaction_ = 0.0f;
    std::uint32_t subject_ = 0;
};

// ---- explore ---------------------------------------------------------------------------------
//
// The loop §6 asks for: IDLE -> SELECT INTEREST -> NAVIGATE -> WALK -> ARRIVE -> OBSERVE -> IDLE.
//
// `wander` is kept and is still the right behaviour for a background creature that should mill
// about near where it was placed. This is the other thing: a character that crosses a world on
// purpose, because something over there is worth looking at.
//
// What separates it from a waypoint debugger, which §6 is explicit about not wanting:
//
//   * It goes somewhere *for a reason*. Destinations are drawn from the interest registry -- the
//     heroes, the craft, a shoreline, a high point -- weighted by the character's own taste, with
//     recently visited places suppressed so it does not pace between two favourites.
//   * It plans. A route comes from the navigation graph, so a lake or a ridge is walked around
//     rather than discovered, refused and re-rolled. That is the difference between travelling and
//     the rejection-sampling twitch that was here before.
//   * Every duration is sampled, every branch is a roll. Two characters with the same behaviour and
//     different seeds do not do the same thing at the same time, and neither does the same
//     character twice around the loop.
//   * It arrives rather than stopping: it slows over the last few metres and turns to face what it
//     came for before it stands still.
//
// Seeded throughout, through `ctx.rng`. No wall clock anywhere.
class Explore final : public CheckpointedBehavior<Explore> {
public:
    explicit Explore(const nlohmann::json* s)
        : speedDefault_(readFloat(s, "speed", 1.7f)),
          runSpeedDefault_(readFloat(s, "runSpeed", 4.2f)),
          turnDefault_(readFloat(s, "turnRate", 150.0f)),
          arriveDefault_(readFloat(s, "arrive", 1.6f)),
          idleMinDefault_(readFloat(s, "idleMin", 0.6f)),
          idleMaxDefault_(readFloat(s, "idleMax", 3.0f)),
          observeDefault_(readFloat(s, "observeChance", 0.55f)),
          observeMinDefault_(readFloat(s, "observeMin", 2.0f)),
          observeMaxDefault_(readFloat(s, "observeMax", 6.5f)),
          minRangeDefault_(readFloat(s, "minRange", 12.0f)),
          maxRangeDefault_(readFloat(s, "maxRange", 160.0f)),
          homeDefault_(readFloat(s, "homeRadius", 0.0f)),
          runChanceDefault_(readFloat(s, "runChance", 0.18f)),
          slopeAlignDefault_(readFloat(s, "slopeAlign", 0.55f)),
          footDropDefault_(readFloat(s, "footDrop", 0.0f)),
          wadeDragDefault_(readFloat(s, "wadeDrag", 0.55f)),
          bodyRadiusDefault_(readFloat(s, "bodyRadius", 0.0f)),
          headroomDefault_(readFloat(s, "headroom", 0.0f)),
          footprintDefault_(readFloat(s, "footprint", 0.55f)),
          strollChance_(readFloat(s, "strollChance", 0.3f)),
          waypointRadius_(readFloat(s, "waypointRadius", 2.2f)),
          repathSeconds_(readFloat(s, "repathSeconds", 6.0f)),
          stuckSeconds_(readFloat(s, "stuckSeconds", 2.5f)),
          // ADR-194. Read here and held, like the affinities: the *shape* of a hop is a property of
          // the body -- how a particular creature moves -- while how far it will leap is the knob
          // registered above, because that is the one an author might put under a signal.
          jumpRangeDefault_(readFloat(s, "jumpRange", 0.0f)),
          jumpSignal_(readString(s, "jumpSignal", "")) {
        // Taste, and the novelty radius that goes with it. Read once and held, rather than
        // registered: an author sets what a character cares about when they build it, and "how
        // much does it like water" is not a thing anybody automates on a timeline.
        //
        // **They live on a considerer now** (ADR-333). The five affinities, the distance falloff
        // and the visited-place suppression were `Explore`'s goal model, inlined in `pickGoal`;
        // `entity::goalWeight` is that arithmetic with a name, and this class holds an
        // `InterestConsiderer` over it the way a character with a `decide` behaviour does. The
        // three range knobs stay registered parameters and are copied onto the taste each
        // selection, because those *are* things a scene keyframes.
        GoalTaste taste;
        taste.weight[0] = readFloat(s, "landmarkAffinity", 1.0f);
        taste.weight[1] = readFloat(s, "characterAffinity", 1.3f);
        taste.weight[2] = readFloat(s, "glowAffinity", 1.2f);
        taste.weight[3] = readFloat(s, "waterAffinity", 0.9f);
        taste.weight[4] = readFloat(s, "vistaAffinity", 0.7f);
        taste.noveltyRadius = readFloat(s, "noveltyRadius", 22.0f);
        goals_.setTaste(taste);
        // The omniscient list, deliberately and for now. ADR-270's finding is that reading
        // `interestPoints()` is why two characters in one world walk the same route, and the
        // considerer can read percepts instead with one word -- but `Explore` is what five
        // Glowmere characters are, and changing which list it scores is a changed film. The lab's
        // case 6 is the before-arm and case 14's explorer is the after; moving `Explore` across is
        // an owner's decision, not a refactor's.
        goals_.setSource(InterestConsiderer::Source::Omniscient);
        // ADR-822: the hop's shape is the CHARACTER's (`EntityDesc::jump`), read each step in
        // `stepWalk`; only how far this behaviour chooses to leap (`jumpRange`) is its own.
        jump_.maxDistance = jumpRangeDefault_;
    }

    [[nodiscard]] std::string_view kind() const override { return "explore"; }

    // What this character is doing, for a debug overlay (§46) and for a diagnostic. The editor owns
    // the drawing; navigation owes it the data, and a route nobody outside this class can see is a
    // route nobody can tell is wrong.
    [[nodiscard]] std::span<const glm::vec2> route() const { return path_; }
    [[nodiscard]] std::size_t routeLeg() const { return leg_; }
    [[nodiscard]] glm::vec3 destination() const { return goal_; }
    [[nodiscard]] bool hasDestination() const { return hasGoal_; }
    [[nodiscard]] PathStatus lastPathStatus() const { return lastStatus_; }
    [[nodiscard]] std::string_view phaseName() const {
        switch (phase_) {
        case Phase::Idle: return "idle";
        case Phase::Select: return "select";
        case Phase::Navigate: return "navigate";
        case Phase::Walk: return "walk";
        case Phase::Arrive: return "arrive";
        case Phase::Observe: return "observe";
        }
        return "idle";
    }

    // The same six facts through the interface, so a caller that holds an IBehavior and cannot
    // name this class gets them (ADR-197). The accessors above stay: they are what a diagnostic
    // inside this file reads, and they are the definition this is a view of.
    [[nodiscard]] bool navDebug(NavDebug& out) const override {
        out.route = path_;
        out.leg = leg_;
        out.destination = goal_;
        out.hasDestination = hasGoal_;
        out.status = lastStatus_;
        out.confinedFor = confinedFor_;
        out.stuckFor = stuckFor_;
        out.phase = phaseName();
        out.goalName = goalName_;
        out.goalKind = interestKindName(goalKind_);
        return true;
    }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        speed_ = &params.add(floatDesc(prefix + "speed", speedDefault_, 0.0f, 40.0f));
        runSpeed_ = &params.add(floatDesc(prefix + "runSpeed", runSpeedDefault_, 0.0f, 60.0f));
        turn_ = &params.add(floatDesc(prefix + "turnRate", turnDefault_, 1.0f, 1440.0f));
        arrive_ = &params.add(floatDesc(prefix + "arrive", arriveDefault_, 0.05f, 20.0f));
        idleMin_ = &params.add(floatDesc(prefix + "idleMin", idleMinDefault_, 0.0f, 300.0f));
        idleMax_ = &params.add(floatDesc(prefix + "idleMax", idleMaxDefault_, 0.0f, 600.0f));
        observe_ = &params.add(floatDesc(prefix + "observeChance", observeDefault_, 0.0f, 1.0f));
        observeMin_ = &params.add(floatDesc(prefix + "observeMin", observeMinDefault_, 0.0f, 300.0f));
        observeMax_ = &params.add(floatDesc(prefix + "observeMax", observeMaxDefault_, 0.0f, 600.0f));
        minRange_ = &params.add(floatDesc(prefix + "minRange", minRangeDefault_, 0.0f, 1000.0f));
        maxRange_ = &params.add(floatDesc(prefix + "maxRange", maxRangeDefault_, 0.5f, 4000.0f));
        home_ = &params.add(floatDesc(prefix + "homeRadius", homeDefault_, 0.0f, 4000.0f));
        runChance_ = &params.add(floatDesc(prefix + "runChance", runChanceDefault_, 0.0f, 1.0f));
        slopeAlign_ = &params.add(floatDesc(prefix + "slopeAlign", slopeAlignDefault_, 0.0f, 1.0f));
        footDrop_ = &params.add(floatDesc(prefix + "footDrop", footDropDefault_, 0.0f, 1.0f));
        // How much the water slows this character down, at the deepest water it will enter. A
        // parameter rather than a constant for the same reason `speed` is one: it is the kind of
        // thing a scene modulates -- something heavy fords a river at a crawl and something
        // long-legged hardly notices -- and the whole point of ADR-011 is that anything a shot
        // wants to shape over time can be keyframed rather than re-authored.
        //
        // Unlike `bodyRadius`, 0 here does not mean "take the world's number": it means water does
        // not slow this character at all. The default of 0.55 is deliberately non-zero, because a
        // scene that turned wading on and got a character skimming across a river at running speed
        // would have had to find and set a second knob to get the behaviour it asked for. It costs
        // nothing where nobody wades: depth is 0 on dry land, so the scale is exactly 1.
        wadeDrag_ = &params.add(floatDesc(prefix + "wadeDrag", wadeDragDefault_, 0.0f, 1.0f));
        // How big this character is. A world's navigator carries defaults for a person-sized
        // walker, and Glowmere's is nearly ten metres tall: it has to keep further from a trunk
        // than a person does, and it does not duck under anything. 0 keeps the world's own number,
        // so a scene that says nothing behaves exactly as it did.
        bodyRadius_ = &params.add(floatDesc(prefix + "bodyRadius", bodyRadiusDefault_, 0.0f, 40.0f));
        headroom_ = &params.add(floatDesc(prefix + "headroom", headroomDefault_, 0.0f, 60.0f));
        footprint_ = &params.add(floatDesc(prefix + "footprint", footprintDefault_, 0.0f, 20.0f));
        // ADR-194: how far this body will leap. 0 -- the default -- is a body that does not jump,
        // so every scene written before this behaves exactly as it did, and a hop is something an
        // author turns on for a character they meant to be able to.
        jumpRange_ = &params.add(floatDesc(prefix + "jumpRange", jumpRangeDefault_, 0.0f, 40.0f));
        paths_ = {prefix + "speed",         prefix + "runSpeed",   prefix + "turnRate",
                  prefix + "arrive",        prefix + "idleMin",    prefix + "idleMax",
                  prefix + "observeChance", prefix + "observeMin", prefix + "observeMax",
                  prefix + "minRange",      prefix + "maxRange",   prefix + "homeRadius",
                  prefix + "runChance",     prefix + "slopeAlign",  prefix + "footDrop",
                  prefix + "bodyRadius",
                  prefix + "headroom",      prefix + "footprint",  prefix + "jumpRange",
                  prefix + "wadeDrag"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }

    void reset(Rng& rng) override {
        phase_ = Phase::Idle;
        timer_ = rng.range(0.0f, 1.5f);
        path_.clear();
        leg_ = 0;
        hasGoal_ = false;
        goalName_.clear();
        goalKind_ = InterestKind::Vista;
        sinceRepath_ = 0.0f;
        stuckFor_ = 0.0f;
        escape_.reset();
        bestProgress_ = std::numeric_limits<float>::max();
        failures_ = 0;
        running_ = false;
        confined_ = false;
        confinedFor_ = 0.0f;
        lastStatus_ = PathStatus::Ok;
        recent_.clear();
        ground_.reset();
        air_.reset(); // a seek must not carry an arc into a second the body never jumped in
        jumpArmed_ = 0.0f;
    }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        refreshWalker(ctx);
        // Declare a body, so other characters have something to walk around (§11). Zero -- the
        // default -- means "not a body", which is the right answer for anything that flies.
        state.radius = param(bodyRadius_, bodyRadiusDefault_);
        // Another behaviour has stopped the feet -- `interest` looking at something, a scripted
        // beat. Travel yields rather than competing: the route and the phase are kept, and the walk
        // resumes from where it stopped rather than being re-rolled.
        if (state.activity == Activity::Observe) {
            state.speed = 0.0f;
            applyGrounding(ctx, state, motion, 0.0f);
            return;
        }
        // The phases are a chain, not a list: selecting a goal should plan a route in the same
        // frame, and planning one should start walking in it. The guard is what keeps a bug in a
        // transition from becoming an infinite loop inside one frame.
        if (confined_) {
            confinedFor_ += static_cast<float>(ctx.dt);
        }
        for (int guard = 0; guard < 5; ++guard) {
            if (!step(ctx, state, motion)) {
                break;
            }
        }
        // ADR-822: a body in the air is not grounded. This used to run on every step, flight
        // included, and `applyGrounding` assigns the height outright -- so every hop since ADR-194
        // was a skid: the arc's height written, then overwritten with the terrain's on the same
        // step. Measured: a 2.6 m hop (Glowmere's Ember and Vane on the beat) peaked at 0.00. The
        // tests counted `Jump` frames, which the skid had plenty of, and never asked how high.
        if (air_.airborne()) {
            state.airborne = true;
            state.hasGroundPlane = false;
            return;
        }
        applyGrounding(ctx, state, motion, state.speed);
    }

private:
    enum class Phase : std::uint8_t { Idle, Select, Navigate, Walk, Arrive, Observe };

    // The navigator this character should be using: the world's, resized to its own body. Rebuilt
    // only when something it depends on changed, because both of those are keyframeable and a
    // per-frame copy would be a per-frame copy for nothing.
    void refreshWalker(const BehaviorContext& ctx) {
        if (ctx.nav == nullptr) {
            return;
        }
        const float radius = param(bodyRadius_, bodyRadiusDefault_);
        const float headroom = param(headroom_, headroomDefault_);
        if (radius <= 0.0f && headroom <= 0.0f) {
            walkerSource_ = nullptr; // this character takes the world's defaults
            return;
        }
        if (walkerSource_ == ctx.nav && walkerRadius_ == radius && walkerHeadroom_ == headroom) {
            return;
        }
        walker_ = *ctx.nav;
        NavSettings settings = walker_.settings();
        if (radius > 0.0f) {
            settings.bodyRadius = radius;
            // Something this wide steps over more than a person does, and its stride is longer.
            settings.stepOver = std::max(settings.stepOver, radius * 0.75f);
            settings.stepHeight = std::max(settings.stepHeight, radius * 1.6f);
        }
        if (headroom > 0.0f) {
            settings.headroom = headroom;
            // The thicket band is "too tall to wade through, too low to walk under". Raising the
            // ceiling without raising the floor would turn every shrub into a wall, which is
            // precisely the bug that kept the old walker standing still in a meadow.
            settings.walkableVegetation = std::max(settings.walkableVegetation, headroom * 0.36f);
        }
        walker_.setSettings(settings);
        walkerSource_ = ctx.nav;
        walkerRadius_ = radius;
        walkerHeadroom_ = headroom;
    }
    [[nodiscard]] const Navigator* nav(const BehaviorContext& ctx) const {
        return walkerSource_ != nullptr ? &walker_ : ctx.nav;
    }

    // How much of its speed this character keeps at `p`. 1 on dry land, and 1 everywhere in a
    // world whose walker does not wade -- that early-out is also what keeps this free: without it
    // every walking frame of every existing scene would pay a water query to be told the answer is
    // zero.
    //
    // Linear in depth over the wade band, which is the honest shape: the resistance a body pushes
    // through is its submerged cross-section, and over ankle-to-thigh that is very close to linear
    // in depth. It is also the shape `NavPathCost::wadePenalty` was priced against, and the two
    // have to describe the same water or the planner and the mover disagree about which way is
    // quicker.
    //
    // Floored rather than allowed to reach zero. A drag of 1.0 at full depth would stop the
    // character dead in the middle of the ford, the stuck watchdog would fire, it would replan,
    // and it would walk back into the same water -- a knob at its documented maximum producing a
    // character that cannot move is a knob that is wrong at the end of its range.
    [[nodiscard]] float wadeScale(const Navigator* navigator, glm::vec2 p) const {
        if (navigator == nullptr || !navigator->valid()) {
            return 1.0f;
        }
        const float band = navigator->settings().wadeDepth;
        const float drag = param(wadeDrag_, wadeDragDefault_);
        if (band <= 0.0f || drag <= 0.0f) {
            return 1.0f;
        }
        const float depth = navigator->terrain().waterDepthAt(p);
        if (depth <= 0.0f) {
            return 1.0f;
        }
        return std::max(1.0f - drag * std::clamp(depth / band, 0.0f, 1.0f), 0.15f);
    }

    [[nodiscard]] float param(const params::Parameter<float>* p, float fallback) const {
        return p != nullptr ? p->value() : fallback;
    }
    [[nodiscard]] float sample(const BehaviorContext& ctx, float lo, float hi) const {
        if (ctx.rng == nullptr) {
            return lo;
        }
        return ctx.rng->range(std::min(lo, hi), std::max(lo, hi));
    }

    // Runs one phase. Returns true when the phase changed and the new one should run immediately.
    bool step(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) {
        switch (phase_) {
        case Phase::Idle: return stepIdle(ctx, state);
        case Phase::Select: return stepSelect(ctx, state);
        case Phase::Navigate: return stepNavigate(ctx, state);
        case Phase::Walk: return stepWalk(ctx, state, motion);
        case Phase::Arrive: return stepArrive(ctx, state);
        case Phase::Observe: return stepObserve(ctx, state);
        }
        return false;
    }

    bool stepIdle(const BehaviorContext& ctx, EntityState& state) {
        state.speed = 0.0f;
        state.activity = Activity::Idle;
        timer_ -= static_cast<float>(ctx.dt);
        if (timer_ > 0.0f) {
            return false;
        }
        phase_ = Phase::Select;
        return true;
    }

    bool stepSelect(const BehaviorContext& ctx, EntityState& state) {
        state.speed = 0.0f;
        if (!pickGoal(ctx, state)) {
            // Nowhere to go. Stand a moment and ask again rather than burning the frame on
            // rejection sampling, which is what the previous navigation did and why it never moved.
            //
            // And say so, because standing a moment and standing forever look identical from
            // outside (ADR-296). A body with nowhere to go never reaches `requestPath`, so no
            // `PathStatus` is ever published and the overlay reads whatever the last errand left
            // there. `confined_` is that fact, and `confinedFor_` is how long it has been true.
            confined_ = true;
            timer_ = sample(ctx, 0.8f, 2.0f);
            phase_ = Phase::Idle;
            return false;
        }
        confined_ = false;
        confinedFor_ = 0.0f;
        // Whether this trip is a walk or a run is decided once, on departure, rather than per
        // frame -- a character that re-rolled its gait every frame would flicker between them.
        running_ = ctx.rng != nullptr && ctx.rng->nextFloat() < param(runChance_, runChanceDefault_);
        phase_ = Phase::Navigate;
        return true;
    }

    bool stepNavigate(const BehaviorContext& ctx, EntityState& state) {
        state.speed = 0.0f;
        const glm::vec3 here = state.position();
        const glm::vec2 flat(here.x, here.z);
        const glm::vec2 target(goal_.x, goal_.z);
        const Navigator* navigator = nav(ctx);
        if (navigator == nullptr) {
            phase_ = Phase::Idle;
            timer_ = 1.0f;
            return false;
        }
        PathRequest request;
        request.from = flat;
        request.to = target;
        request.goalTolerance = param(arrive_, arriveDefault_) * 2.0f;
        const PathResult route = navigator->requestPath(request);
        lastStatus_ = route.status;
        if (route.ok() && !route.waypoints.empty()) {
            path_ = route.waypoints;
            goal_ = glm::vec3(route.goal.x, navigator->groundHeight(route.goal), route.goal.y);
            leg_ = 0;
            sinceRepath_ = 0.0f;
            stuckFor_ = 0.0f;
            bestProgress_ = glm::length(route.goal - flat);
            failures_ = 0;
            phase_ = Phase::Walk;
            return true;
        }
        if (route.status == PathStatus::AlreadyThere) {
            phase_ = Phase::Arrive;
            timer_ = 1.0f;
            return true;
        }
        // No route, and *why* decides what to do about it -- which is the whole reason the seam
        // returns a reason. §6: a character must not freeze when its destination becomes
        // unavailable, and one told only "no" has nothing to change.
        ++failures_;
        // An unreachable goal is not bad luck, it is a fact about the world: this character is on
        // one side of something and the goal is on the other, and re-rolling will keep landing over
        // there. Remembering it is what stops the loop from picking the same island repeatedly.
        if (route.status == PathStatus::Unreachable || route.status == PathStatus::NoGoal) {
            remember(goal_);
        }
        if (failures_ >= 3) {
            failures_ = 0;
            hasGoal_ = false;
            timer_ = sample(ctx, 0.6f, 1.8f);
            phase_ = Phase::Idle;
            return false;
        }
        phase_ = Phase::Select;
        return true;
    }

    bool stepWalk(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) {
        (void)motion;
        const auto dt = static_cast<float>(ctx.dt);
        sinceRepath_ += dt;
        const glm::vec3 here = state.position();
        const glm::vec2 flat(here.x, here.z);
        // ADR-822: the body's jump capability, from its one authored block. `maxDistance` stays this
        // behaviour's reach (set below, capped by the capability), so it is kept across the copy.
        if (ctx.world != nullptr && ctx.self < ctx.world->entities().size()) {
            const float reach = jump_.maxDistance;
            jump_ = ctx.world->entities()[ctx.self]->desc().jump;
            jumpCap_ = jump_.maxDistance;
            jump_.maxDistance = std::min(reach, jumpCap_);
        }

        // ADR-194. A hop in progress owns the body: the arc is the movement, so nothing below --
        // steering, separation, the penetration resolve, the ground follower -- may touch it until
        // the feet are down. Committed rather than interruptible, which is what a jump is.
        if (const Navigator* airNav = nav(ctx); air_.active() && airNav != nullptr) {
            glm::vec3 at = here;
            if (air_.update(*airNav, ctx.dt, at, jump_)) {
                state.travel = at - state.anchor;
                state.speed = glm::length(glm::vec2(air_.position().x - here.x, air_.position().z - here.z)) /
                              std::max(dt, 1e-4f);
                state.activity = air_.activity();
                return false;
            }
            // Down. The ground follower has been ignored for the whole arc and still holds the
            // height the body left from, so it has to be re-primed or it glides down to the
            // surface from take-off height -- which its own header warns about in as many words.
            ground_.reset();
        }

        // A goal that moves. The craft drifts and hovers, and a character walking to where it was
        // a minute ago is a character walking to nothing.
        if (goalKind_ == InterestKind::Character && !goalName_.empty() && ctx.world != nullptr) {
            glm::vec3 now{0.0f};
            if (ctx.world->pointOfInterest(goalName_, now) &&
                glm::length(glm::vec2(now.x - goal_.x, now.z - goal_.z)) > 6.0f) {
                goal_ = now;
                phase_ = Phase::Navigate;
                return true;
            }
        }
        if (leg_ >= path_.size()) {
            phase_ = Phase::Arrive;
            return true;
        }

        const bool finalLeg = leg_ + 1 >= path_.size();
        const float arrive = param(arrive_, arriveDefault_);
        const glm::vec2 waypoint = path_[leg_];
        const float toWaypoint = glm::length(waypoint - flat);
        const float reached = finalLeg ? arrive : std::max(waypointRadius_, 0.5f);
        if (toWaypoint <= reached) {
            if (finalLeg) {
                phase_ = Phase::Arrive;
                return true;
            }
            ++leg_;
            return true; // take the next leg in this same frame rather than idling a step
        }

        const Navigator* navigator = nav(ctx);
        const float speed = running_ ? param(runSpeed_, runSpeedDefault_) : param(speed_, speedDefault_);
        const float turnRate = param(turn_, turnDefault_) / kDegrees;
        glm::vec2 direction = (waypoint - flat) / std::max(toWaypoint, 1e-4f);
        if (navigator != nullptr && navigator->valid()) {
            // Local steering on top of the plan. The route says which way the world is open; this
            // says which way the next four metres are, and the two together are what lets a
            // character walk a straight line between two trunks the grid called one open cell.
            const glm::vec2 steered = navigator->steer(flat, waypoint, std::max(speed * 1.6f, 3.0f));
            if (glm::length(steered) > 0.5f) {
                direction = steered;
            } else {
                // Every local way out is blocked. Re-plan rather than grinding, and count it: a
                // character that cannot make progress must eventually choose somewhere else.
                stuckFor_ += dt;
                // ...unless the body is not blocked but *off the navigable set*, where every ray
                // out of it fails because `pathClear` samples from the body outward. ADR-162's
                // walk back onto the path, now shared with `wander` (ADR-240) and, since ADR-240,
                // turning onto the way out before travelling along it.
                if (escapeToNavigable(navigator, escape_, state, speed, turnRate, dt)) {
                    return false;
                }
                if (stuckFor_ > stuckSeconds_) {
                    stuckFor_ = 0.0f;
                    phase_ = Phase::Navigate;
                    return true;
                }
                state.speed = 0.0f;
                state.activity = Activity::Idle;
                return false;
            }
        }

        // Turn towards the heading before travelling along it, and travel at the fraction of full
        // speed the facing error allows, so a character pivots rather than strafing.
        const float wanted = std::atan2(direction.x, direction.y);
        const float delta = angleDelta(state.yaw, wanted);
        const float step = turnRate * dt;
        const float turned = std::clamp(delta, -step, step);
        state.yaw += turned;
        state.turnRate = turned / std::max(dt, 1e-4f);

        const float alignment = std::max(0.0f, std::cos(angleDelta(state.yaw, wanted)));
        float travelSpeed = speed * alignment;
        // Slow into the last couple of metres instead of stopping dead on the waypoint.
        if (finalLeg) {
            travelSpeed *= std::clamp(toWaypoint / std::max(arrive * 2.5f, 0.5f), 0.25f, 1.0f);
        }
        travelSpeed *= wadeScale(navigator, flat);
        travelSpeed = std::min(travelSpeed, toWaypoint / std::max(dt, 1e-4f));
        const glm::vec2 heading(std::sin(state.yaw), std::cos(state.yaw));
        const glm::vec2 move = heading * travelSpeed * dt;

        // ADR-194: a gap the body could clear. Probed only when actually travelling and roughly
        // facing the way it is going -- a character does not leap sideways out of a turn -- and only
        // forwards along its own heading, so this cannot fire on the separation push or on the
        // penetration resolve below.
        //
        // The probe is two questions of the navigator the walk already asks every frame: is the
        // ground just ahead unwalkable, and is there walkable ground beyond it inside the body's
        // reach? That is a gap by definition, and it needs no gap-detection machinery of its own.
        const float jumpReach = param(jumpRange_, jumpRangeDefault_);

        // ADR-194: a hop because the music said so. Edge-triggered on the signal rising past a
        // half, with the previous value remembered, so a signal that sits high does not launch a
        // hop every frame -- the same shape `spin` uses for an impulse.
        //
        // Deliberately *not* conditional on there being a gap: this is the author's jump, and the
        // body hops forward along the way it is already going. A character that only ever jumped
        // when the terrain demanded it would be an obstacle-avoider rather than a performer.
        if (!jumpSignal_.empty() && jumpReach > 0.0f && navigator != nullptr && !air_.active()) {
            const float now = ctx.signal(jumpSignal_);
            const bool rising = now > 0.5f && jumpArmed_ <= 0.5f;
            jumpArmed_ = now;
            if (rising) {
                const float distance = std::min(std::min(jumpReach, jumpCap_), std::max(travelSpeed, speed) * 0.55f);
                const glm::vec2 landing = flat + heading * distance;
                const NavSample beyond = navigator->sample(landing);
                // Only onto ground it can stand on. A hop that lands in a lake is worse than no
                // hop, and the navigator already knows the difference.
                if (beyond.navigable) {
                    jump_.maxDistance = std::min(jumpReach, jumpCap_);
                    const glm::vec3 target(landing.x, beyond.ground, landing.y);
                    if (air_.launch(here, target, jump_)) {
                        state.speed = travelSpeed;
                        state.activity = air_.activity();
                        return false;
                    }
                }
            }
        }

        if (jumpReach > 0.0f && navigator != nullptr && travelSpeed > speed * 0.5f &&
            alignment > 0.8f && !air_.active()) {
            // The arc's reach follows the live parameter, so a signal raising `jumpRange` mid-scene
            // raises how far the body will actually commit to rather than only how far it looks.
            jump_.maxDistance = std::min(jumpReach, jumpCap_);
            const float probe = std::max(state.radius, 0.5f) + travelSpeed * 0.25f;
            const glm::vec2 ahead = flat + heading * probe;
            if (!navigator->sample(ahead).navigable) {
                // Step out along the heading until the far side appears. Coarse on purpose: the
                // arc lands where the ground is, and a metre of resolution is finer than the body.
                const float reach = param(jumpRange_, jumpRangeDefault_);
                for (float d = probe + 1.0f; d <= reach; d += 1.0f) {
                    const glm::vec2 landing = flat + heading * d;
                    if (!navigator->sample(landing).navigable) {
                        continue;
                    }
                    const glm::vec3 target(landing.x, navigator->groundHeight(landing), landing.y);
                    if (air_.launch(here, target, jump_)) {
                        state.speed = travelSpeed;
                        state.activity = air_.activity();
                        return false;
                    }
                    break; // the near side of the far bank; nothing beyond it is a better landing
                }
            }
        }

        state.travel.x += move.x;
        state.travel.z += move.y;

        // Other characters. The arithmetic is `separateFromCrowd` above, which this used to hold
        // inline; it is shared with `ground` so that a `decide` character is a body too.
        separateFromCrowd(ctx, state, speed, dt, alignment);

        // Whatever the steering did not prevent, the field corrects. This is the guarantee rather
        // than the effort: a body may not end a frame inside a solid, however it got there --
        // terrain regenerated under it, an author dropped a rock on it, a seek put it somewhere.
        // Last, so a push out of a crowd can never leave a body inside a rock.
        if (navigator != nullptr) {
            const glm::vec3 after = state.position();
            const glm::vec2 push =
                navigator->resolvePenetration(glm::vec2(after.x, after.z), after.y);
            const float pushLength = glm::length(push);
            if (pushLength > 1e-4f) {
                // Clamped, so a body that somehow ends up deep inside something walks out over a
                // few frames rather than being flung across the valley in one.
                const float limit = std::min(pushLength, std::max(speed, 1.0f) * dt * 2.0f);
                state.travel.x += push.x / pushLength * limit;
                state.travel.z += push.y / pushLength * limit;
            }
        }

        state.speed = travelSpeed;
        const float runSpeed = param(runSpeed_, runSpeedDefault_);
        state.activity = travelSpeed > runSpeed * 0.7f  ? Activity::Run
                         : travelSpeed > 0.05f          ? Activity::Walk
                                                        : Activity::Turn;

        // Progress, and the watchdog on it. Measured against the goal rather than the waypoint, so
        // a character shuffling back and forth between two legs is still recognised as stuck.
        const glm::vec3 nowAt = state.position();
        const float remaining = glm::length(glm::vec2(goal_.x - nowAt.x, goal_.z - nowAt.z));
        if (remaining < bestProgress_ - 0.25f) {
            bestProgress_ = remaining;
            stuckFor_ = 0.0f;
        } else {
            stuckFor_ += dt;
        }
        if (stuckFor_ > stuckSeconds_) {
            stuckFor_ = 0.0f;
            phase_ = Phase::Navigate;
            return false;
        }
        // Re-plan when the route stops being walkable, rather than only on a timer. The world is
        // not static: the craft moves, an editor drops a rock across a leg, terrain is regenerated
        // under a character mid-walk. Checked on the timer's cadence because it re-walks the
        // remaining legs, which is cheap next to a search and not free.
        if (sinceRepath_ > std::max(repathSeconds_, 1.0f)) {
            if (navigator == nullptr || !navigator->pathValid(flat, path_, leg_)) {
                phase_ = Phase::Navigate;
                return false;
            }
            sinceRepath_ = 0.0f;
        }
        return false;
    }

    bool stepArrive(const BehaviorContext& ctx, EntityState& state) {
        const auto dt = static_cast<float>(ctx.dt);
        state.speed = 0.0f;
        const glm::vec3 here = state.position();
        // Turn to face what it came for. An arrival that ends facing whichever way the last leg
        // happened to point is the single clearest tell of a waypoint system.
        const glm::vec2 toGoal(goal_.x - here.x, goal_.z - here.z);
        const float distance = glm::length(toGoal);
        bool facing = true;
        if (distance > 0.3f) {
            const float wanted = std::atan2(toGoal.x, toGoal.y);
            const float delta = angleDelta(state.yaw, wanted);
            const float step = (param(turn_, turnDefault_) / kDegrees) * dt;
            const float turned = std::clamp(delta, -step, step);
            state.yaw += turned;
            state.turnRate = turned / std::max(dt, 1e-4f);
            state.activity = std::abs(delta) > 0.12f ? Activity::Turn : Activity::Idle;
            facing = std::abs(angleDelta(state.yaw, wanted)) <= 0.2f;
        } else {
            state.activity = Activity::Idle;
        }
        timer_ -= dt;
        if (!facing && timer_ > -1.5f) {
            return false; // still turning, and not yet out of patience
        }
        remember(goal_);
        if (ctx.rng != nullptr && ctx.rng->nextFloat() < param(observe_, observeDefault_)) {
            timer_ = sample(ctx, param(observeMin_, observeMinDefault_), param(observeMax_, observeMaxDefault_));
            phase_ = Phase::Observe;
            return true;
        }
        timer_ = sample(ctx, param(idleMin_, idleMinDefault_), param(idleMax_, idleMaxDefault_));
        phase_ = Phase::Idle;
        hasGoal_ = false;
        return false;
    }

    bool stepObserve(const BehaviorContext& ctx, EntityState& state) {
        state.speed = 0.0f;
        state.activity = Activity::Observe;
        // Name the subject; `lookAt` does the turning. The same division `interest` uses, so either
        // can be replaced without touching the other.
        state.lookTarget = goal_;
        state.hasLookTarget = true;
        if (goalKind_ == InterestKind::Character && !goalName_.empty() && ctx.world != nullptr) {
            glm::vec3 now{0.0f};
            if (ctx.world->pointOfInterest(goalName_, now)) {
                state.lookTarget = now; // it is watching the craft, and the craft is moving
            }
        }
        timer_ -= static_cast<float>(ctx.dt);
        if (timer_ > 0.0f) {
            return false;
        }
        hasGoal_ = false;
        timer_ = sample(ctx, param(idleMin_, idleMinDefault_), param(idleMax_, idleMaxDefault_));
        phase_ = Phase::Idle;
        return false;
    }

    void applyGrounding(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion,
                        float speed) {
        // ADR-359: cleared first, set below only when a surface was actually read. A foot IK layer
        // reads this every frame and a stale `true` is a body planting its feet on ground it has
        // left -- the same defect `airborne` exists to stop, one field along.
        state.hasGroundPlane = false;
        state.groundTilt = glm::vec2(0.0f);
        if (ctx.nav == nullptr) {
            return;
        }
        GroundSettings settings;
        settings.slopeAlign = param(slopeAlign_, slopeAlignDefault_);
        settings.footDrop = param(footDrop_, footDropDefault_); // ADR-359, zero unless asked
        // A body reads the ground over its own width. A ten-metre creature bridges what a person
        // trips on, and grounding it on a half-metre disc makes it follow detail it would not feel.
        settings.footprint = std::max(param(footprint_, footprintDefault_), 0.0f);
        if (state.setDownAt) {
            ground_.setDown(*state.setDownAt);
            state.setDownAt.reset();
        }
        const glm::vec3 here = state.position();
        const GroundResult ground = ground_.update(*nav(ctx), glm::vec2(here.x, here.z), state.yaw,
                                                   speed, ctx.dt, settings);
        state.travel.y = ground.height - state.anchor.y;
        state.groundPoint = glm::vec3(here.x, ground.surfaceHeight, here.z);
        state.groundNormal = ground.surfaceNormal;
        state.hasGroundPlane = ground.grounded;
        // Pitch and roll ride on the motion offset rather than on the state's yaw, because the
        // entity composes the two differently: yaw is the body's facing and these are a lean on top
        // of it, and an author's authored rotation has to survive both.
        motion.rotation.x += ground.pitch;
        motion.rotation.z += ground.roll;
        state.groundTilt = glm::vec2(ground.pitch, ground.roll);
    }

    void remember(const glm::vec3& place) {
        recent_.push_back(place);
        if (recent_.size() > kRecent) {
            recent_.erase(recent_.begin());
        }
    }

    // Choose somewhere to go. Weighted over the interest registry, with a chance of simply going
    // for a walk instead -- a character that only ever moved between named places would visit the
    // same five spots forever, which is §6's "looks like a debugging waypoint system" in another
    // costume.
    bool pickGoal(const BehaviorContext& ctx, const EntityState& state) {
        const glm::vec3 here = state.position();
        const glm::vec2 flat(here.x, here.z);
        const float lo = param(minRange_, minRangeDefault_);
        const float hi = std::max(param(maxRange_, maxRangeDefault_), lo + 1.0f);
        const float home = param(home_, homeDefault_);
        const glm::vec2 anchor(state.anchor.x, state.anchor.z);

        const bool stroll = ctx.rng != nullptr && ctx.rng->nextFloat() < strollChance_;
        if (!stroll && ctx.world != nullptr) {
            // **The goal model, which now lives in `entity::goalWeight`** (ADR-333 §3). What was
            // here was the affinity switch, the distance falloff and the visited-place scan, all
            // inlined; what is here now is the same arithmetic called by name, so a guard and an
            // explorer weigh a place with one function instead of two copies of one.
            //
            // The three registered knobs are copied onto the taste each selection rather than
            // held, because a scene may drive `maxRange` from a signal and a taste read once would
            // be the thing ADR-225 calls a decoration.
            GoalTaste taste = goals_.taste();
            taste.minRange = lo;
            taste.maxRange = hi;
            taste.homeRadius = home;
            DecisionContext dctx;
            dctx.time = ctx.time;
            dctx.dt = ctx.dt;
            dctx.self = ctx.self;
            dctx.state = &state;
            dctx.visited = recent_;
            dctx.nav = ctx.nav;
            dctx.world = ctx.world;
            dctx.bus = ctx.bus;
            candidates_.clear();
            goals_.candidates(dctx, taste, candidates_);
            float total = 0.0f;
            for (const GoalCandidate& candidate : candidates_) {
                total += candidate.weight;
            }
            // **The weighted roll stays here, and that is not laziness.** ADR-269's selector takes
            // the highest score subject to a dwell and a margin; `Explore` takes a weighted draw
            // from `ctx.rng`, which is a *stream*. Replacing the draw with an argmax would change
            // every route in Glowmere, and moving the draw anywhere that consumed a different
            // number of values from the stream would re-cast every later choice it makes -- D2 is
            // the rule that exists because of exactly this. So the extraction is of the model and
            // not of the choice, and `tests/unit/test_decision_extraction.cpp` is what says the
            // difference is nothing at all. ADR-333 §4 is the argument for leaving the stream
            // where it is and what it would cost to unify.
            if (total > 0.0f && ctx.rng != nullptr) {
                float roll = ctx.rng->nextFloat() * total;
                for (std::size_t i = 0; i < candidates_.size(); ++i) {
                    roll -= candidates_[i].weight;
                    if (roll <= 0.0f) {
                        goal_ = candidates_[i].position;
                        goalName_ = candidates_[i].name;
                        goalKind_ = candidates_[i].kind;
                        hasGoal_ = true;
                        return true;
                    }
                }
                // Floating point ran out before the list did. Take the last one rather than
                // reporting failure, which would make a rounding error look like an empty world.
                goal_ = candidates_.back().position;
                goalName_ = candidates_.back().name;
                goalKind_ = candidates_.back().kind;
                hasGoal_ = true;
                return true;
            }
        }

        // A walk for its own sake, and the fallback when nothing in the registry is reachable.
        const Navigator* navigator = nav(ctx);
        if (navigator == nullptr || ctx.rng == nullptr) {
            return false;
        }
        const glm::vec2 from = (home > 0.0f && glm::length(flat - anchor) > home) ? anchor : flat;
        // Strolls are shorter than pilgrimages: a random point a hundred metres away is not a
        // stroll, and choosing one is how a character ends up crossing the world for nothing.
        const float strollHi = std::min(hi, std::max(lo + 8.0f, 45.0f));
        glm::vec2 destination{0.0f};
        if (!navigator->pickDestination(*ctx.rng, from, lo, home > 0.0f ? std::min(strollHi, home) : strollHi,
                                        destination)) {
            return false;
        }
        goal_ = glm::vec3(destination.x, navigator->groundHeight(destination), destination.y);
        goalName_.clear();
        goalKind_ = InterestKind::Vista;
        hasGoal_ = true;
        return true;
    }

    static constexpr std::size_t kRecent = 5;

    float speedDefault_, runSpeedDefault_, turnDefault_, arriveDefault_;
    float idleMinDefault_, idleMaxDefault_, observeDefault_, observeMinDefault_, observeMaxDefault_;
    float minRangeDefault_, maxRangeDefault_, homeDefault_, runChanceDefault_, slopeAlignDefault_;
    float footDropDefault_ = 0.0f;
    float bodyRadiusDefault_, headroomDefault_, footprintDefault_, wadeDragDefault_;
    float strollChance_, waypointRadius_, repathSeconds_, stuckSeconds_;
    // The goal model (ADR-333). Held by value because it is configuration -- one taste, one source
    // -- and holds no per-character state of its own; the two things that *are* per-character, the
    // visited list and the live ranges, are handed to it through the `DecisionContext`.
    InterestConsiderer goals_{nullptr};

    params::Parameter<float>* speed_ = nullptr;
    params::Parameter<float>* runSpeed_ = nullptr;
    params::Parameter<float>* turn_ = nullptr;
    params::Parameter<float>* arrive_ = nullptr;
    params::Parameter<float>* idleMin_ = nullptr;
    params::Parameter<float>* idleMax_ = nullptr;
    params::Parameter<float>* observe_ = nullptr;
    params::Parameter<float>* observeMin_ = nullptr;
    params::Parameter<float>* observeMax_ = nullptr;
    params::Parameter<float>* minRange_ = nullptr;
    params::Parameter<float>* maxRange_ = nullptr;
    params::Parameter<float>* home_ = nullptr;
    params::Parameter<float>* runChance_ = nullptr;
    params::Parameter<float>* slopeAlign_ = nullptr;
    params::Parameter<float>* footDrop_ = nullptr;
    params::Parameter<float>* bodyRadius_ = nullptr;
    params::Parameter<float>* headroom_ = nullptr;
    params::Parameter<float>* footprint_ = nullptr;
    params::Parameter<float>* wadeDrag_ = nullptr;
    std::vector<std::string> paths_;
    // This character's own view of the world: the host's navigator with its own size written onto
    // it. A copy is cheap -- the map, the obstacle field and the graph are all shared -- and it is
    // what makes "how big am I" a property of the character rather than of the world, which is the
    // difference between one walker and a cast of them.
    Navigator walker_;
    const Navigator* walkerSource_ = nullptr;
    float walkerRadius_ = -1.0f;
    float walkerHeadroom_ = -1.0f;

    Phase phase_ = Phase::Idle;
    float timer_ = 0.0f;
    std::vector<glm::vec2> path_;
    std::size_t leg_ = 0;
    glm::vec3 goal_{0.0f};
    std::string goalName_;
    InterestKind goalKind_ = InterestKind::Vista;
    bool hasGoal_ = false;
    bool running_ = false;
    float sinceRepath_ = 0.0f;
    float stuckFor_ = 0.0f;
    EscapeMemory escape_;
    float bestProgress_ = 0.0f;
    int failures_ = 0;
    // Whether the last attempt to choose a destination found nowhere to go, and for how long that
    // has been the answer. See the note on `NavDebug::confinedFor`.
    bool confined_ = false;
    float confinedFor_ = 0.0f;
    PathStatus lastStatus_ = PathStatus::Ok;
    std::vector<glm::vec3> recent_;
    GroundFollower ground_;
    // ADR-194: the hop. `jumpRange_` is registered because "how far will it leap" is a creative
    // control an author may want on a timeline or under a signal; `jump_` holds the arc's shape,
    // which is a property of the body rather than of the moment.
    Airborne air_;
    JumpSettings jump_;
    float jumpCap_ = 1e9f; // ADR-822: the character's own farthest leap, which `jumpRange` may not exceed
    // ADR-194: the signal that makes this body hop, or empty for one that only jumps at gaps. This
    // is what makes a character a modulation target rather than only an obstacle-avoider -- a beat
    // is a reason to jump, and the engine already delivers beats to behaviours.
    std::string jumpSignal_;
    float jumpArmed_ = 0.0f;
    params::Parameter<float>* jumpRange_ = nullptr;
    float jumpRangeDefault_ = 0.0f;
    // Scratch for the weighted pick, kept so a selection every few seconds does not allocate.
    std::vector<GoalCandidate> candidates_;
};

// ---- ground ----------------------------------------------------------------------------------
//
// Grounding on its own, for a character whose horizontal motion comes from somewhere else: a
// keyframed walk, a spline, a future scripted sequence. `explore` already grounds itself, so this
// is not needed alongside it -- it is the same component (ADR-093, §4, §7) exposed as a behaviour
// so that "follow the terrain" is available without also taking a mind.
class Ground final : public CheckpointedBehavior<Ground> {
public:
    explicit Ground(const nlohmann::json* s)
        : alignDefault_(readFloat(s, "slopeAlign", 0.55f)),
          smoothDefault_(readFloat(s, "smoothingMs", 85.0f)),
          floatDefault_(readFloat(s, "maxFloat", 0.22f)),
          tiltDefault_(readFloat(s, "maxTilt", 34.0f)),
          bodyRadiusDefault_(readFloat(s, "bodyRadius", 0.0f)),
          // `GroundSettings`'s own default and not 0. Exposing a knob whose default is not the
          // value the code already used is how a new setting silently changes every scene that
          // never heard of it: at 0 the footprint filter is switched off, the body reads the ground
          // under one point, and every grounded character in the repository starts tracing terrain
          // noise it used to bridge. ADR-359 shipped that for one commit and the suite lost 16
          // assertions to it.
          footprintDefault_(readFloat(s, "footprint", GroundSettings{}.footprint)),
          footDropDefault_(readFloat(s, "footDrop", 0.0f)) {}

    [[nodiscard]] std::string_view kind() const override { return "ground"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        align_ = &params.add(floatDesc(prefix + "slopeAlign", alignDefault_, 0.0f, 1.0f));
        smooth_ = &params.add(floatDesc(prefix + "smoothingMs", smoothDefault_, 0.0f, 4000.0f));
        float_ = &params.add(floatDesc(prefix + "maxFloat", floatDefault_, 0.0f, 20.0f));
        tilt_ = &params.add(floatDesc(prefix + "maxTilt", tiltDefault_, 0.0f, 90.0f));
        bodyRadius_ = &params.add(floatDesc(prefix + "bodyRadius", bodyRadiusDefault_, 0.0f, 20.0f));
        footprint_ = &params.add(floatDesc(prefix + "footprint", footprintDefault_, 0.0f, 20.0f));
        footDrop_ = &params.add(floatDesc(prefix + "footDrop", footDropDefault_, 0.0f, 1.0f));
        paths_ = {prefix + "slopeAlign", prefix + "smoothingMs", prefix + "maxFloat",
                  prefix + "maxTilt",    prefix + "bodyRadius",  prefix + "footprint",
                  prefix + "footDrop"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }
    void reset(Rng&) override {
        follower_.reset();
        ownsBody_.reset();
    }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        // **How wide this body is (ADR-351).**
        //
        // `EntityState::radius` is what `EntityWorld` collects into the crowd field, and 0 means
        // "not a body: takes part in nothing that separates crowds". Before this, the only
        // behaviour that ever wrote it was `Explore` -- so ADR-333 moved the decider out of
        // `Explore` and left the body behind, and a `decide` character was invisible to every
        // other character. Measured on `glowmere-valley-3`: two aliens closed to **0.238 m** with
        // a combined width of about 1.4 m, which is one standing inside the other.
        //
        // It belongs on `ground` because grounding is what a thing that stands on the floor has:
        // a craft that flies declares no `ground` behaviour and is correctly not a body. The
        // default is 0, so no scene in this repository changes.
        const float declared = bodyRadius_ != nullptr ? bodyRadius_->value() : bodyRadiusDefault_;
        // Only when nothing above has already declared one. An entity carrying both `explore` and
        // `ground` would otherwise be pushed out of a crowd twice in a frame, at twice the speed
        // ADR-240 measured and argued for -- and "nobody authors both today" is not a guarantee,
        // it is a fact about today.
        //
        // **Decided once, on the first update, and kept.** `EntityState::radius` persists across
        // frames, so testing it every frame answers "did anything ever declare a body" rather
        // than "did anything declare it *this* frame" -- and the first cut of this did exactly
        // that, declared the radius on frame one and then never separated again. The measurement
        // was bit-identical to the run before the change, which is the tell.
        if (!ownsBody_.has_value()) {
            ownsBody_ = declared > 0.0f && state.radius <= 0.0f;
        }
        const bool mine = *ownsBody_;
        if (mine) {
            state.radius = declared;
        }
        // ADR-359, and it goes above both yields rather than below them: a foot IK layer reads this
        // every frame, and a body in a tractor beam that kept its last ground plane would plant its
        // hooves on the hillside it was lifted off. That is the defect the comment below already
        // names -- "a cow standing in a beam looking startled" -- arriving by a second route. Set
        // true again only when a surface has actually been read.
        state.hasGroundPlane = false;
        state.groundTilt = glm::vec2(0.0f);
        if (ctx.nav == nullptr) {
            return;
        }
        // The body is off the ground because a shot put it there (ADR-210). Pinning it back to the
        // surface -- and tilting it to a slope it is nowhere near -- is the one thing grounding must
        // not do to it. Yielding by *keeping* the follower's state, so a body set down again picks
        // up its smoothed height rather than snapping to the terrain.
        if (state.airborne) {
            return;
        }
        GroundSettings settings;
        settings.slopeAlign = align_ != nullptr ? align_->value() : alignDefault_;
        settings.heightSmoothingMs = smooth_ != nullptr ? smooth_->value() : smoothDefault_;
        settings.maxFloat = float_ != nullptr ? float_->value() : floatDefault_;
        settings.maxTilt = tilt_ != nullptr ? tilt_->value() : tiltDefault_;
        // ADR-359: how far the body sits down from the footprint mean towards its lowest point, so
        // a foot IK layer has somewhere to lift from. Zero unless a scene asks.
        settings.footDrop = footDrop_ != nullptr ? footDrop_->value() : footDropDefault_;
        // A body reads the ground over its own width. A bull is 2.65 m long and a chick is 0.14 m,
        // and grounding both on the same disc makes one of them follow detail it would not feel.
        settings.footprint =
            std::max(footprint_ != nullptr ? footprint_->value() : footprintDefault_, 0.0f);
        if (state.setDownAt) {
            follower_.setDown(*state.setDownAt);
            state.setDownAt.reset();
        }
        const glm::vec3 here = state.position();
        const GroundResult ground = follower_.update(*ctx.nav, glm::vec2(here.x, here.z), state.yaw,
                                                     state.speed, ctx.dt, settings);
        state.travel.y = ground.height - state.anchor.y;
        motion.rotation.x += ground.pitch;
        motion.rotation.z += ground.roll;
        state.groundTilt = glm::vec2(ground.pitch, ground.roll);
        // ADR-359: the surface itself, for a foot IK layer. Not `ground.height` -- that is the
        // *body's* height, clamped into a band and short of the surface on purpose, and a hoof
        // planted on it would be planted on the compromise.
        state.groundPoint = glm::vec3(here.x, ground.surfaceHeight, here.z);
        state.groundNormal = ground.surfaceNormal;
        state.hasGroundPlane = ground.grounded;
        // And out of anybody this body is standing in. After the height, so a push can never
        // leave a body off its ground -- `travel.y` is assigned above and the push is horizontal.
        if (mine) {
            separateFromCrowd(ctx, state, state.speed, static_cast<float>(ctx.dt));
        }
    }

private:
    float alignDefault_, smoothDefault_, floatDefault_, tiltDefault_, bodyRadiusDefault_;
    float footprintDefault_, footDropDefault_;
    // Unset until the first update has seen whether anything above declared a body.
    std::optional<bool> ownsBody_;
    params::Parameter<float>* bodyRadius_ = nullptr;
    params::Parameter<float>* footprint_ = nullptr;
    params::Parameter<float>* footDrop_ = nullptr;
    params::Parameter<float>* align_ = nullptr;
    params::Parameter<float>* smooth_ = nullptr;
    params::Parameter<float>* float_ = nullptr;
    params::Parameter<float>* tilt_ = nullptr;
    std::vector<std::string> paths_;
    GroundFollower follower_;
};

// ---- decide ----------------------------------------------------------------------------------
//
// The decider (ADR-269, ADR-333). **A character kind, expressed as scene data.**
//
// This is the one behaviour in the vocabulary that has no behaviour of its own. It scores options,
// commits to one, and pushes that option's `ActionDesc` list onto `Authority::Routine`; the
// existing queue does everything after that. There is no second interpreter here -- no
// running/succeeded/failed enum beside `ActionResult`, no tree walker, no per-frame re-evaluation
// of anything the queue is in the middle of.
//
// **The product claim this exists to make good on.** Before it, the only autonomous mind in this
// engine was `Explore`: 700 lines, one class, one personality, which is why every autonomous
// character in Glowmere is an explorer and why a guard would have been a second 700-line class. A
// guard is now this:
//
//     { "kind": "decide", "hertz": 2, "considerers": [
//         { "kind": "holdPost", "post": "gate", "pull": 0.30 },
//         { "kind": "investigate", "kinds": ["character"], "weight": 2.2 },
//         { "kind": "idle" } ] }
//
// and an explorer that reads its senses instead of the omniscient list is the same behaviour with
// `interest` in the list instead. Neither is a C++ class.
//
// **Two memories, and both live here rather than in a considerer.** ADR-269's rule is that a
// considerer holds no per-character state, which is what makes ADR-267's D4 free -- there is
// nothing in a considerer to checkpoint. So the two things a decider genuinely has to remember are
// held by the behaviour: `PerceptMemory`, the bounded fade over percepts that ADR-290 §7 named as
// the thing to revisit first, and `visited_`, the places this body has already been, which is the
// goal model's novelty term. Both are bounded, both are cleared by `reset`, and both are
// reconstructed by a replay rather than persisted.
//
// **R1/R3.** It reads `state().position()` and writes nothing: not `travel`, not `MotionOffset`,
// not a parameter. Scoring is a read and acting is the queue's job (R3, ADR-210). The only thing it
// writes anywhere is a list of intentions onto its own entity's queue.
// A considerer bent by the character's personality (Phase D §29): the inner one's options, each
// multiplied by `traitFactor`. A wrapper so the stock considerers carry no personality code and a
// considerer with no `"traits"` is not wrapped at all. Holds no per-character state -- the
// personality arrives through `ctx.mind` -- so character_ai.hpp §3's rule still holds.
class TraitScaled final : public IConsiderer {
public:
    TraitScaled(const IConsiderer* inner, TraitWeights weights) : inner_(inner), weights_(weights) {}
    [[nodiscard]] const IConsiderer* inner() const { return inner_; }
    void consider(const DecisionContext& ctx, std::vector<Option>& out) const override {
        const std::size_t first = out.size();
        inner_->consider(ctx, out);
        if (ctx.mind == nullptr || ctx.mind->personality == nullptr) {
            return; // no personality in play: neutral, which is a factor of exactly 1
        }
        const float f = traitFactor(*ctx.mind->personality, weights_);
        for (std::size_t i = first; i < out.size(); ++i) {
            out[i].score *= f;
            out[i].addFactor("personality", f);
        }
    }

private:
    const IConsiderer* inner_;
    TraitWeights weights_;
};

class Decide final : public CheckpointedBehavior<Decide> {
public:
    explicit Decide(const nlohmann::json* s)
        : hertzDefault_(readFloat(s, "hertz", 2.0f)),
          dwellDefault_(readFloat(s, "dwellTicks", 2.0f)),
          marginDefault_(readFloat(s, "margin", 0.08f)),
          memorySecondsDefault_(readFloat(s, "memorySeconds", 0.0f)),
          memoryCapacity_(static_cast<std::uint16_t>(
              std::clamp(readFloat(s, "memoryCapacity", 8.0f), 0.0f, 64.0f))),
          visitedCapacity_(static_cast<std::size_t>(
              std::clamp(readFloat(s, "visitedCapacity", 5.0f), 0.0f, 64.0f))),
          stallSecondsDefault_(readFloat(s, "stallSeconds", 0.0f)),
          stallDistance_(std::max(0.01f, readFloat(s, "stallDistance", 1.5f))),
          // ADR-909. `maxStillSeconds` is off unless a scene asks: standing is a legitimate thing
          // for a character to have been authored to do -- a sentry, a beat in a shot -- and only
          // the scene knows which of its characters may. The loop memory is on, and a loop is not
          // on offer (`loopPenalty` 0): walking straight back to where it just left is nobody's
          // authored intention.
          maxStillDefault_(readFloat(s, "maxStillSeconds", 0.0f)),
          loopDefault_(readFloat(s, "loopSeconds", 20.0f)),
          loopRadiusDefault_(std::max(0.0f, readFloat(s, "loopRadius", 4.0f))),
          loopPenaltyDefault_(std::clamp(readFloat(s, "loopPenalty", 0.0f), 0.0f, 1.0f)) {
        if (s != nullptr && s->is_object() && s->contains("considerers") &&
            (*s)["considerers"].is_array()) {
            for (const auto& entry : (*s)["considerers"]) {
                if (!entry.is_object() || !entry.contains("kind") || !entry["kind"].is_string()) {
                    continue;
                }
                const std::string kind = entry["kind"].get<std::string>();
                auto made = makeConsiderer(kind, &entry);
                if (made != nullptr) {
                    considerers_.push_back(std::move(made));
                    continue;
                }
                // Loud, by name, with the vocabulary. A misspelled considerer is a character that
                // silently loses one of the things it was meant to want, and a guard whose
                // `investigate` never loads is a guard that stands still for the right-looking
                // reason -- which is the shape of defect this repository has shipped five of
                // (entity.cpp does exactly this for a misspelled behaviour kind).
                std::string known;
                for (const std::string_view k : considererKinds()) {
                    if (!known.empty()) {
                        known += ", ";
                    }
                    known += k;
                }
                log::warn("decide: unknown considerer kind '{}' (known: {})", kind, known);
            }
        }
        // Phase D §29: a considerer may declare how the character's personality bends its whole
        // score -- `"traits": {"curiosity": 1.0}` -- and is then wrapped rather than rewritten,
        // so the six stock considerers need no personality code of their own. A considerer that
        // declares none is handed to the selector bare, exactly as before.
        std::size_t index = 0;
        if (s != nullptr && s->is_object() && s->contains("considerers") &&
            (*s)["considerers"].is_array()) {
            for (const auto& entry : (*s)["considerers"]) {
                if (!entry.is_object() || !entry.contains("kind") || !entry["kind"].is_string()) {
                    continue;
                }
                if (index >= considerers_.size() ||
                    considerers_[index]->kind() != entry["kind"].get<std::string>()) {
                    continue; // an unknown kind was skipped above; stay aligned with what loaded
                }
                const TraitWeights w = traitWeightsFromJson(&entry, "traits");
                if (w.any) {
                    scaled_.push_back(std::make_unique<TraitScaled>(considerers_[index].get(), w));
                }
                ++index;
            }
        }
        views_.reserve(considerers_.size());
        for (const auto& considerer : considerers_) {
            const IConsiderer* view = considerer.get();
            for (const auto& wrapped : scaled_) {
                if (wrapped->inner() == considerer.get()) {
                    view = wrapped.get();
                }
            }
            views_.push_back(view);
        }

        // Phase D: the awareness layer (entity/mind.hpp), opted into by the presence of `"mind"`.
        // Absent -- every decider written before Phase D, including the shipping Glowmere cast --
        // and none of attention, object memory, event hearing or the plan lifecycle runs, so those
        // characters decide exactly as they did. The key's presence is the opt-in, the rule
        // `perception` and `personality` follow.
        if (s != nullptr && s->is_object() && s->contains("mind")) {
            aware_ = true;
            const nlohmann::json& m = (*s)["mind"];
            if (m.is_object()) {
                if (m.contains("attention")) {
                    auto a = attentionModelFromJson(m["attention"]);
                    if (a) {
                        attention_.setSettings(*a);
                    } else {
                        log::warn("decide: {}", a.error().message);
                    }
                }
                if (m.contains("memory")) {
                    auto mm = memorySettingsFromJson(m["memory"]);
                    if (mm) {
                        memorySettings_ = *mm;
                    } else {
                        log::warn("decide: {}", mm.error().message);
                    }
                }
                hearing_ = std::max(0.0f, readFloat(&m, "hearing", 1.0f));
            } else {
                log::warn("decide: 'mind' must be an object");
            }
            objects_.setSettings(memorySettings_);
        }
    }

    [[nodiscard]] std::string_view kind() const override { return "decide"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        hertz_ = &params.add(floatDesc(prefix + "hertz", hertzDefault_, 0.0f, 60.0f));
        dwell_ = &params.add(floatDesc(prefix + "dwellTicks", dwellDefault_, 0.0f, 600.0f));
        margin_ = &params.add(floatDesc(prefix + "margin", marginDefault_, 0.0f, 100.0f));
        memorySeconds_ =
            &params.add(floatDesc(prefix + "memorySeconds", memorySecondsDefault_, 0.0f, 600.0f));
        // ADR-225: an authored number the engine reads once from the JSON is a decoration. This
        // one in particular wants to be drivable, because "how long before a character gives up"
        // is the first thing anybody watching will want to turn.
        stallSeconds_ =
            &params.add(floatDesc(prefix + "stallSeconds", stallSecondsDefault_, 0.0f, 600.0f));
        // ADR-909, drivable for the same reason: "how long may it stand" and "how long before it
        // may walk back where it came from" are knobs a shot turns.
        maxStill_ = &params.add(floatDesc(prefix + "maxStillSeconds", maxStillDefault_, 0.0f, 600.0f,
                                          "longest it stands still (s, 0 = no limit)"));
        loop_ = &params.add(floatDesc(prefix + "loopSeconds", loopDefault_, 0.0f, 600.0f,
                                      "won't walk back to where it just was for (s)"));
        // And what "back where it just was" means, and how firmly it is refused: parameters rather
        // than numbers read once from the file (ADR-225), so the loop rule is as reachable as its
        // window.
        loopRadius_ = &params.add(floatDesc(prefix + "loopRadius", loopRadiusDefault_, 0.0f, 100.0f,
                                            "counts as back where it was within (m)"));
        loopPenalty_ = &params.add(floatDesc(prefix + "loopPenalty", loopPenaltyDefault_, 0.0f, 1.0f,
                                             "a walk straight back is worth (x its score, 0 = never)"));
        paths_ = {prefix + "hertz",         prefix + "dwellTicks",      prefix + "margin",
                  prefix + "memorySeconds", prefix + "stallSeconds",    prefix + "maxStillSeconds",
                  prefix + "loopSeconds",   prefix + "loopRadius",      prefix + "loopPenalty"};
        // ADR-933, amended 2026-09-27: how long a place the body could not get to is left alone --
        // the mind's `failSeconds`, read once from the file until now, so the knob that decides
        // whether an alien paces a river bank was the one it could not be reached by. Only a decider
        // with a mind registers it: nothing else makes urgent errands or remembers a failed plan, and
        // a mindless decider would carry a slider that moves nothing.
        if (aware_) {
            failSeconds_ = &params.add(floatDesc(prefix + "failSeconds", memorySettings_.failSeconds, 0.0f, 600.0f,
                                                 "won't try again where it couldn't get to for (s, 0 = tries at once)"));
            paths_.push_back(prefix + "failSeconds");
        }
        // Every considerer's knobs, under its own name. ADR-225: a weight an author wrote in a
        // scene file and the engine then read once from the JSON would be a decoration, not a
        // setting -- it could not be keyframed, modulated, saved or driven by a signal, which is
        // every one of the things this project means by a parameter.
        for (const auto& considerer : considerers_) {
            const std::string base = prefix + std::string(considerer->name()) + "/";
            considerer->registerParameters(params, base);
            considerer->collectParameterPaths(paths_);
        }
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }

    void reset(Rng&) override {
        selector_.reset();
        memory_.reset();
        visited_.clear();
        stallFrom_ = glm::vec3(0.0f);
        stallSince_ = 0.0;
        stallStarted_ = false;
        scored_.clear();
        queue_ = nullptr;
        lastMargin_ = 0.0f;
        stalls_ = 0;
        // ADR-909. Simulation state like the stall clock above it: cleared on a seek, rebuilt by
        // the replay, copied whole into a checkpoint.
        stillFrom_ = glm::vec3(0.0f);
        stillSince_ = 0.0;
        stillStarted_ = false;
        restless_ = false;
        stillBreaks_ = 0;
        strolls_ = 0;
        departures_.clear();
        attempts_.clear(); // ADR-933: simulation state, rebuilt by the replay like the departures
        // Phase D. Everything the awareness layer and the trace hold is simulation state, so a seek
        // clears it and the replay rebuilds it (D4).
        attention_.reset();
        objects_.reset();
        eventCursor_ = 0;
        planSerial_ = 0;
        planActive_ = false;
        committed_ = Committed{};
        lastOutcome_.clear();
        history_.clear();
        historyTotal_ = 0;
        factorsText_.clear();
        attentionName_.clear();
        attentionNameFor_ = kNoSubject;
        recentKinds_.clear();
    }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        (void)motion;
        queue_ = ctx.actions;
        if (ctx.actions == nullptr || considerers_.empty() || ctx.world == nullptr) {
            return;
        }
        const Entity* self = ctx.self < ctx.world->entities().size()
                                 ? ctx.world->entities()[ctx.self].get()
                                 : nullptr;

        SelectorSettings settings;
        settings.hertz = hertz_ != nullptr ? hertz_->value() : hertzDefault_;
        settings.dwellTicks = dwell_ != nullptr ? dwell_->value() : dwellDefault_;
        settings.margin = margin_ != nullptr ? margin_->value() : marginDefault_;
        selector_.setSettings(settings);
        memory_.setSettings(PerceptMemory::Settings{
            memorySeconds_ != nullptr ? memorySeconds_->value() : memorySecondsDefault_,
            memoryCapacity_});
        // ADR-933 amended: the retry memory's length from its parameter, every tick, so a slider, a key
        // or a route moves it as surely as the file did. A pure function of the playhead, like every
        // parameter, so a replay after a seek reads what the play read.
        if (failSeconds_ != nullptr) {
            const float failSeconds = std::max(0.0f, failSeconds_->value());
            if (failSeconds != memorySettings_.failSeconds) {
                memorySettings_.failSeconds = failSeconds;
                objects_.setSettings(memorySettings_);
            }
        }

        DecisionContext dctx;
        dctx.time = ctx.time;
        dctx.dt = ctx.dt;
        dctx.self = ctx.self;
        dctx.state = &state;
        dctx.percepts = memory_.merge(self != nullptr ? self->percepts() : std::span<const Percept>(), ctx.time,
                                      ctx.world); // ADR-934: a body since taken is forgotten, not faded
        dctx.visited = visited_;
        dctx.nav = ctx.nav;
        dctx.world = ctx.world;
        dctx.bus = ctx.bus;
        dctx.seed = self != nullptr ? self->seed() : 0;
        // ADR-909: which decision this is, and the loop memory. The departures older than the
        // window are dropped here rather than kept, so the list stays a handful long.
        dctx.tick = decideTick(ctx.time, settings.hertz, dctx.seed);
        const float loopSeconds = loop_ != nullptr ? loop_->value() : loopDefault_;
        std::erase_if(departures_, [&](const Departure& d) {
            return ctx.time - d.time > static_cast<double>(loopSeconds);
        });
        dctx.departures = departures_;
        dctx.loopSeconds = static_cast<double>(loopSeconds);
        dctx.loopRadius =
            std::max(0.0f, loopRadius_ != nullptr ? loopRadius_->value() : loopRadiusDefault_);
        dctx.loopPenalty =
            std::clamp(loopPenalty_ != nullptr ? loopPenalty_->value() : loopPenaltyDefault_, 0.0f, 1.0f);

        // ---- Phase D: the awareness layer, between the senses and the choice ------------------
        if (aware_) {
            sense(ctx, state, self, dctx);
            dctx.mind = &view_;
        }
        // ---- ADR-933: an urgent errand that did not get there --------------------------------
        //
        // Noted the step its walk fails, not when its list drains: the look and the stand that follow
        // a reaction's walk still run after the walk fails, and a list another choice replaces first
        // never drains at all -- which is how GV3's ember came to be sent to the same river bank
        // again and again with nothing remembered of the last time. Kept for the mind's
        // `failSeconds`, the time "a target that could not be reached is left alone for" -- and an
        // event's for as long as the body still remembers hearing it, since until then the event
        // can still send it: a beam heard for ninety seconds must not send the body back to the
        // same bank every thirty.
        std::erase_if(attempts_, [&](const Attempt& a) {
            if (ctx.time - a.time <= static_cast<double>(memorySettings_.failSeconds)) {
                return false;
            }
            return !(subjectKind(a.subject) == SubjectKind::Event && stillHeard(a.subject));
        });
        if (aware_ && planActive_) {
            const ActionQueue::Standing standing = ctx.actions->standing(Authority::Routine);
            if (standing.serial == planSerial_ && standing.failed) {
                noteAttempt(ctx.time);
            }
        }
        // ---- Phase D §19: how the running plan ended ----------------------------------------
        //
        // A plan that drained is over, and the character chooses again *now* rather than standing
        // on the spot until a margin happens to be cleared: completion forgets the commitment, so
        // the next `select` is free. What it was about is remembered -- completed means "I have
        // dealt with that" (§21), failed means "leave it alone for a while" (§59) -- and that is
        // what stops the same mushroom winning again the instant it was left.
        if (aware_ && planSerial_ != 0 &&
            ctx.actions->drained(Authority::Routine).serial == planSerial_) {
            const ActionQueue::Drained& drained = ctx.actions->drained(Authority::Routine);
            if (drained.failed) {
                noteAttempt(ctx.time); // ADR-933, for a list that failed and drained on one step
            }
            lastOutcome_ = drained.failed ? "failed: " + drained.reason : "completed";
            if (!drained.failed && committed_.kind != 255) {
                recentKinds_.push_back(committed_.kind);
                while (recentKinds_.size() > kRecentKinds) {
                    recentKinds_.erase(recentKinds_.begin());
                }
            }
            if (committed_.subject != kNoSubject) {
                if (drained.failed) {
                    objects_.failed(committed_.subject, ctx.time);
                } else {
                    objects_.investigated(committed_.subject, ctx.time);
                }
            }
            if (drained.failed) {
                selector_.exclude(committed_.name, committed_.subject,
                                  ctx.time + static_cast<double>(memorySettings_.failSeconds));
            }
            planSerial_ = 0;
            planActive_ = false;
            selector_.forget();
            // Where the errand ended, which is where the body now is. Recorded on arrival rather
            // than on departure for an aware decider: recording the departure point (below, the
            // pre-Phase-D rule) discounted every destination within `noveltyRadius` of where the
            // body set out *one tick after it chose one*, so on a river bank -- shore points four
            // metres apart -- the committed point was penalised the instant it was chosen and the
            // body re-chose every tick. `Explore` remembers on arrival for the same reason.
            remember(state.position());
            dctx.visited = visited_;
            // **And the variety window, for the same reason `visited` is re-pointed on the line
            // above.** `view_.recentKinds` is a span over `recentKinds_`, taken in `sense()` before
            // this branch pushed onto it. When the push reallocated -- the second completion of a
            // run, from a capacity of one -- the span pointed at the freed buffer, and the choice
            // made on this tick read whatever the allocator had left there. Found by ADR-700's
            // completeness test: a scrub replayed from zero after an earlier run (whose `clear()`
            // had kept the capacity, so no reallocation) scored `rook`'s glow errand at 0.44 where
            // a fresh load scored it 0.74, and the aliens were 28 m apart by 90 s.
            view_.recentKinds = recentKinds_;
        }

        // Republish the overlay's list whenever a tick actually fired -- including the very first
        // one, whose tick index may legitimately be the same 0 the selector starts at. Testing the
        // index alone left the first decision's options invisible, which is the one decision a
        // person watching a character start up is most likely to be looking at.
        // **The stall breaker (ADR-351), off unless a scene asks for it.**
        //
        // `Selector::select` hands the queue new actions only when the committed option
        // *changes*, and `remember` is likewise called only on a change -- both for good reasons
        // recorded where they are written. Together they close a loop that a body cannot get out
        // of on its own:
        //
        //     the committed goal becomes unreachable, so the body stops moving
        //     -> its position stops changing, so every option's score stops changing
        //     -> the same option keeps winning, so `select` returns false
        //     -> nothing is pushed and nothing is remembered, and the body never moves again.
        //
        // Measured on `glowmere-valley-3`: the `scout` committed to a glow patch 31 m away at
        // t = 78 s with a score of 1.338 and reported **1.338 at every ten-second sample from
        // t = 80 to t = 180**, standing still the whole time. Four of five bodies had stopped by
        // t = 90 in a 180-second run.
        //
        // The break is: a body that has not moved `stallDistance` in `stallSeconds` **remembers
        // where its plan was taking it** and forgets its commitment. Remembering the *goal* is
        // the opposite of what `remember` does on a change, and deliberately: recording a
        // destination on departure devalues the errand you have just set out on (the comment on
        // `remember` says what that cost), while recording one you have failed to reach is
        // exactly the fact the goal model wants -- `goalWeight` then discounts it to
        // `noveltyPenalty` of its weight and something else wins.
        //
        // Off by default (`stallSeconds` 0) because no scene in this repository asked for it
        // before valley 3 and a behaviour that changes under everyone is not a fix.
        const float stallSeconds = stallSeconds_ != nullptr ? stallSeconds_->value()
                                                            : stallSecondsDefault_;
        // Phase D §19: an aware decider knows how its plan is going, so standing still is a stall
        // only while the plan is trying to *move*. Measured on the autonomy demo before this: the
        // scout watching the saucer for its ten-second dwell tripped the ten-second stall breaker,
        // which forgot the commitment and re-issued the same observation from the start.
        const ActionDesc* running =
            aware_ ? ctx.actions->current(Authority::Routine) : nullptr;
        const bool movingPlan = !aware_ || (running != nullptr && running->kind == ActionKind::Move);
        if (stallSeconds > 0.0f && !movingPlan) {
            stallStarted_ = false; // a still body that meant to be still restarts the clock
        }
        if (stallSeconds > 0.0f && movingPlan) {
            const glm::vec3 here = state.position();
            if (!stallStarted_) {
                stallFrom_ = here;
                stallSince_ = ctx.time;
                stallStarted_ = true;
            } else if (glm::length(glm::vec2(here.x - stallFrom_.x, here.z - stallFrom_.z)) >=
                       stallDistance_) {
                stallFrom_ = here;
                stallSince_ = ctx.time;
            } else if (ctx.time - stallSince_ >= static_cast<double>(stallSeconds)) {
                // Where the plan was going: the first Move in the committed option's action list.
                // A committed option with no Move in it is a body that chose to stand still --
                // `idle`, or a `holdPost` already on its post -- and standing still is then not a
                // stall, so only the body's own position is recorded.
                const std::size_t chosen = selector_.chosen();
                bool rememberedGoal = false;
                if (chosen < selector_.options().size()) {
                    for (const ActionDesc& a : selector_.options()[chosen].actions) {
                        if (a.kind == ActionKind::Move && a.target.kind == TargetKind::Point) {
                            remember(a.target.point);
                            rememberedGoal = true;
                            break;
                        }
                    }
                }
                if (!rememberedGoal) {
                    remember(here);
                }
                noteAttempt(ctx.time); // ADR-933: giving up on a stalled walk is not getting there
                ++stalls_;
                selector_.forget();
                stallFrom_ = here;
                stallSince_ = ctx.time;
                dctx.visited = visited_; // the discount applies on this tick, not the next
            }
        }

        // **ADR-909: the still clock.** The stall breaker above watches only plans that are trying
        // to move, and it has to: a body that chose to stand is not stuck. Which left nothing at
        // all watching how long a body stands -- the GV3 audit measured `sage` on its ring for
        // 67.3 s to the end of the film, because `idle` and a post with no duration never end and
        // nothing else ever beat them. `maxStillSeconds` is that limit: a body that has not moved
        // `stallDistance` in that long has its committed option set aside for as long again, and
        // until it chooses something that walks it is `restless` -- what does not go anywhere is
        // not on offer (the selector, decision.cpp). An order is not standing about: a body a shot
        // or a one-off action is holding still is doing what it was told, and restarts the clock.
        const float maxStill = maxStill_ != nullptr ? maxStill_->value() : maxStillDefault_;
        if (maxStill > 0.0f) {
            const glm::vec3 here = state.position();
            const bool ordered = ctx.actions->running() && ctx.actions->authority() != Authority::Routine;
            if (!stillStarted_ || ordered ||
                glm::length(glm::vec2(here.x - stillFrom_.x, here.z - stillFrom_.z)) >= stallDistance_) {
                stillFrom_ = here;
                stillSince_ = ctx.time;
                stillStarted_ = true;
            } else if (ctx.time - stillSince_ >= static_cast<double>(maxStill)) {
                if (!selector_.current().empty()) {
                    selector_.exclude(selector_.current(), selector_.currentSubject(),
                                      ctx.time + static_cast<double>(maxStill));
                }
                // Forgetting clears the commitment, which is also what releases Phase D's hold on a
                // running plan (the hold keeps only a plan whose name is still committed) -- so a
                // long look at the end of an errand is cut here too, and the test says so.
                selector_.forget();
                restless_ = true;
                ++stillBreaks_;
                stillFrom_ = here;
                stillSince_ = ctx.time;
            }
        } else {
            restless_ = false;
            stillStarted_ = false;
        }
        dctx.restless = restless_;

        // Phase D §20: hold a running plan while its subject is still known (see `Selector::hold`).
        if (aware_ && planActive_ && subjectKnown(dctx, committed_.subject)) {
            selector_.hold(committed_.score);
            // Commitment is to an errand in progress, not to standing somewhere indefinitely: a
            // pose with no duration (a post, an idle) is a body waiting for something better, and
            // committing to it would pin it there -- measured on Glowmere's `sage`, which sat at its
            // grove for 170 s once this applied to its holdPost.
            const ActionDesc* running = ctx.actions->current(Authority::Routine);
            const bool openEnded =
                running == nullptr || (running->kind == ActionKind::Pose && running->duration <= 0.0);
            selector_.commit(openEnded ? 0.0f : kCommitment);
        } else {
            selector_.release();
        }
        const std::uint64_t before = selector_.tick();
        const bool startedBefore = selector_.started();
        dctx.attempts = attempts_; // ADR-933: after every note above, so this tick's count
        const bool changed = selector_.select(dctx, views_);
        const bool ticked = !startedBefore || selector_.tick() != before;
        if (ticked) {
            publish();
        }
        const std::size_t chosen = selector_.chosen();
        if (!changed || chosen >= selector_.options().size()) {
            // ADR-909: restless, and this decision found nothing on offer that walks -- so the body
            // takes a short walk of its own (`stroll`). Without it `maxStillSeconds` held only when
            // a considerer happened to offer somewhere to go: measured on GV3 with the recommended
            // settings, `sage` reached its post, its limit made it restless, the post (reached) and
            // `idle` were the only options and both stand, and it stood 26 s against a limit of 10.
            if (restless_ && ticked) {
                stroll(ctx, state, dctx.seed, selector_.tick());
            }
            publishIntent(ctx, state);
            return;
        }
        const Option& winner = selector_.options()[chosen];
        // ADR-909: a walk of its own in progress (`stroll`) is not cut short for a choice that stands
        // -- that choice is what made the body restless -- only for one that walks, or an order, or
        // something urgent. The choice is forgotten, so it is asked again when the walk is over.
        if (strolling(ctx) && winner.urgency <= 0.0f && !winner.directed && !walksAway(winner, state.position())) {
            selector_.forget();
            publishIntent(ctx, state);
            return;
        }
        // ADR-933: the errand this replaces, when it was an urgent walk that had stopped getting any
        // nearer, did not get there -- it was given up, whatever set it aside. A reaction stalled at
        // a river's edge and overruled by a post pulling its body home had failed nowhere the
        // queue could say, and the next time it won it walked the body straight back.
        if (aware_ && planActive_) {
            const ActionQueue::Standing standing = ctx.actions->standing(Authority::Routine);
            if (standing.serial == planSerial_ && standing.moving && standing.stalledSeconds >= kGivenUpSeconds) {
                noteAttempt(ctx.time);
            }
        }
        // `override` rather than `push`: a new decision *replaces* the routine, and whatever the
        // routine was in the middle of is reported Cancelled rather than dropped in silence. A
        // push would queue the new errand behind the abandoned one, which is the opposite of
        // changing your mind.
        //
        // The tiers above are untouched, so a director shot or a one-off action still preempts a
        // decider exactly as it preempts a schedule (ADR-091), and the decision resumes underneath
        // it afterwards.
        ctx.actions->override(std::vector<ActionDesc>(winner.actions.begin(), winner.actions.end()),
                              Authority::Routine, ctx.time);
        if (!aware_) {
            remember(state.position()); // an aware decider remembers on arrival (above)
        }
        // ADR-909: an errand that walks somewhere sets out from here -- the place a walk straight
        // back would be a loop to -- and ends the restlessness, because the body is going.
        if (walksAway(winner, state.position())) {
            const glm::vec3 here = state.position();
            departures_.push_back(Departure{glm::vec2(here.x, here.z), ctx.time});
            while (departures_.size() > kDepartures) {
                departures_.erase(departures_.begin());
            }
            restless_ = false;
            stillFrom_ = here;
            stillSince_ = ctx.time;
        }
        commit(ctx, winner, state.position());
        publishIntent(ctx, state);
    }

    [[nodiscard]] bool decisionDebug(DecisionDebug& out) const override {
        out.options = scored_;
        out.chosen = selector_.current();
        out.tick = selector_.tick();
        out.committedTick = selector_.committedTick();
        out.margin = lastMargin_;
        const Selector::Counts counts = selector_.counts();
        out.decisions = counts.decisions;
        out.dwellRejections = counts.dwellRejections;
        out.marginRejections = counts.marginRejections;
        out.remembered = memory_.remembered();
        out.stalls = stalls_;
        out.stillBreaks = stillBreaks_;
        out.strolls = strolls_;
        out.restless = restless_;
        out.intent = committed_.intent;
        out.subject = committed_.subjectName;
        out.factors = factorsText_;
        out.aware = aware_;
        const AttentionFocus& focus = attention_.focus();
        if (aware_ && focus.valid()) {
            out.attentionSubject = attentionName_;
            out.attentionReason = focus.reason;
            out.attentionScore = focus.score;
            out.attentionPosition = focus.position;
        }
        out.planActive = planActive_;
        out.lastOutcome = lastOutcome_;
        out.history = history_;
        out.historyTotal = historyTotal_;
        return true;
    }

    // The route the winning option is walking, borrowed from the queue that is walking it. A
    // decider owns no route of its own -- that is the whole point of pushing actions rather than
    // moving the body -- so the honest answer is the queue's, and the phase is the option's name.
    [[nodiscard]] bool navDebug(NavDebug& out) const override {
        if (queue_ == nullptr) {
            return false;
        }
        out.route = queue_->route();
        out.leg = queue_->routeLeg();
        out.hasDestination = !out.route.empty();
        if (out.hasDestination) {
            out.destination = glm::vec3(out.route.back().x, 0.0f, out.route.back().y);
        }
        out.phase = selector_.current();
        return true;
    }

private:
    // The scored list, flattened for the overlay, once per decision tick rather than per frame.
    void publish() {
        scored_.clear();
        const std::span<const Option> options = selector_.options();
        const std::size_t chosen = selector_.chosen();
        float best = 0.0f;
        float runnerUp = 0.0f;
        for (std::size_t i = 0; i < options.size(); ++i) {
            scored_.push_back(ScoredOption{options[i].name, options[i].score, i == chosen});
            if (options[i].score > best) {
                runnerUp = best;
                best = options[i].score;
            } else if (options[i].score > runnerUp) {
                runnerUp = options[i].score;
            }
        }
        lastMargin_ = best - runnerUp;
        // The committed option's terms, formatted once per decision tick for the overlay (§41).
        factorsText_.clear();
        if (chosen < options.size()) {
            factorsText_ = formatFactors(std::span<const ScoreFactor>(
                options[chosen].factors.data(), options[chosen].factorCount));
        }
    }

    // ---- Phase D: the awareness layer ---------------------------------------------------------

    // Memory, hearing and attention, in that order, once per step. Writes the look target when the
    // attention model is allowed to glance and nothing else named one this step (§10, §11).
    void sense(const BehaviorContext& ctx, EntityState& state, const Entity* self,
               const DecisionContext& dctx) {
        personality_ = self != nullptr ? self->personality() : Personality{};
        const EntityWorld& world = *ctx.world;
        const glm::vec3 here = state.position();

        // What it knows, into what it remembers. `seenAt` rather than now, so a memory of a
        // percept the sense stage has not refreshed says how old it is.
        for (const Percept& p : dctx.percepts) {
            objects_.noticed(subjectOf(p), p.position, p.seenAt);
        }

        // What it heard (§9 "hearing / world events"). Strictly before this step: an event raised
        // by a body updated earlier in this same step is heard next step, by every listener alike,
        // so what is heard does not depend on the order entities are stored in.
        for (const WorldEvent& e : world.worldEvents()) {
            if (e.sequence <= eventCursor_) {
                continue;
            }
            if (e.time >= ctx.time) {
                break;
            }
            eventCursor_ = e.sequence;
            if (e.source == ctx.self) {
                continue; // a body does not startle at its own doing
            }
            const float reach = e.radius * hearing_;
            const float d = glm::length(e.position - here);
            if (!(reach > 0.0f) || d > reach) {
                continue;
            }
            PerceivedEvent heard;
            heard.sequence = e.sequence;
            heard.type = e.type;
            heard.position = e.position;
            heard.intensity = std::clamp(e.magnitude * (1.0f - d / reach), 0.0f, 1.0f);
            heard.time = e.time;
            heard.source = e.source;
            objects_.hear(heard);
            objects_.noticed(eventSubject(e.sequence), e.position, e.time);
        }
        objects_.forgetEventsBefore(ctx.time - static_cast<double>(memorySettings_.eventSeconds));

        view_.personality = &personality_;
        view_.memory = &objects_;
        view_.events = objects_.events();
        view_.attention = &attention_.focus();
        view_.tags = &world.semanticTags();
        view_.committed = committed_.subject;
        view_.spanScale = 0.5f + personality_.attentionSpan;
        view_.recentKinds = recentKinds_;

        AttentionModel::Inputs in;
        in.percepts = dctx.percepts;
        in.events = objects_.events();
        in.memory = &objects_;
        in.personality = &personality_;
        in.tags = &world.semanticTags();
        in.world = &world;
        in.relevant = committed_.subject;
        in.time = ctx.time;
        in.eventSeconds = memorySettings_.eventSeconds;
        const AttentionFocus& focus = attention_.update(in);
        if (!focus.valid()) {
            return;
        }
        // Attending is what habituates (§22): the seconds spent on a thing are what make it stale,
        // which is how "observes it, loses interest" happens without a timer that says so.
        //
        // **Only while the body is still.** A glance on the way past is not study: an alien that
        // habituated to a mushroom while walking toward it would arrive already bored of it, and
        // the arrival -- the thing a viewer waits for -- would be the moment it turned away.
        if (state.groundSpeed() < 0.5f) {
            objects_.attend(focus.id, static_cast<float>(ctx.dt), ctx.time);
        }
        if (attentionNameFor_ != focus.id) {
            attentionName_ = describeSubject(world, focus.id);
            attentionNameFor_ = focus.id;
        }
        if (attention_.settings().glance && !state.hasLookTarget) {
            state.lookTarget = lookPoint(world, focus.id, focus.position);
            state.hasLookTarget = true;
        }
    }

    // Whether this body still knows about `subject` -- perceives it, remembers perceiving it, or
    // remembers hearing it. Subject 0 (a place with no identity) is always known.
    bool subjectKnown(const DecisionContext& dctx, SubjectId subject) const {
        if (subject == kNoSubject) {
            return true;
        }
        if (subjectKind(subject) == SubjectKind::Event) {
            const std::uint64_t sequence = subjectIndex(subject);
            for (const PerceivedEvent& e : objects_.events()) {
                if (e.sequence == sequence) {
                    return true;
                }
            }
            return false;
        }
        for (const Percept& p : dctx.percepts) {
            if (subjectOf(p) == subject) {
                return true;
            }
        }
        return false;
    }

    // Where to look at a subject: a body where it is *now* and at about head height, anything
    // else where it was perceived. R1: the simulation position, never the drawn one.
    static glm::vec3 lookPoint(const EntityWorld& world, SubjectId id, const glm::vec3& fallback) {
        if (subjectKind(id) == SubjectKind::Body) {
            const std::uint64_t index = subjectIndex(id);
            if (index < world.entities().size()) {
                const EntityState& them = world.entities()[index]->state();
                return them.position() + glm::vec3(0.0f, std::max(them.radius * 1.6f, 1.0f), 0.0f);
            }
        }
        return fallback;
    }

    // The committed option, copied out of the selector's list (whose spans die at the next tick),
    // and one line of trace.
    void commit(const BehaviorContext& ctx, const Option& winner, const glm::vec3& here) {
        const std::string previous = committed_.name;
        std::string outcome;
        if (planActive_) {
            outcome = "interrupted";
        } else if (!lastOutcome_.empty()) {
            outcome = lastOutcome_;
        }
        committed_.name.assign(winner.name);
        committed_.subject = winner.subject;
        committed_.intent = winner.intent;
        committed_.target = winner.target;
        committed_.hasTarget = winner.hasTarget;
        committed_.urgency = winner.urgency;
        committed_.stoppingDistance = winner.stoppingDistance;
        committed_.score = winner.score;
        committed_.kind = winner.kind;
        committed_.subjectName =
            winner.subject != kNoSubject ? describeSubject(*ctx.world, winner.subject) : std::string();
        // ADR-933: where it is going, for an urgent errand that turns out not to get there.
        glm::vec2 end(0.0f);
        float tolerance = 0.0f;
        bool goes = false;
        committed_.hasDestination = optionDestination(winner, here, end, tolerance, goes) && goes;
        committed_.destination = end;
        committed_.tolerance = tolerance;
        committed_.attempted = false;
        planSerial_ = winner.actions.empty() ? 0 : ctx.actions->serial(Authority::Routine);
        planActive_ = planSerial_ != 0;
        lastOutcome_.clear();

        DecisionTraceEntry entry;
        entry.time = ctx.time;
        entry.option = committed_.name;
        entry.subject = committed_.subjectName;
        entry.intent = winner.intent;
        entry.score = winner.score;
        entry.previous = previous;
        entry.previousOutcome = std::move(outcome);
        entry.factors = formatFactors(
            std::span<const ScoreFactor>(winner.factors.data(), winner.factorCount));
        const std::span<const Option> options = selector_.options();
        for (const Option& o : options) {
            if (&o == &winner || (o.name == winner.name && o.subject == winner.subject)) {
                continue;
            }
            if (o.score > entry.runnerUpScore) {
                entry.runnerUpScore = o.score;
                entry.runnerUp.assign(o.name);
            }
        }
        if (aware_ && attention_.focus().valid()) {
            entry.attention = fmt::format("{} ({})", attentionName_, attention_.focus().reason);
        }
        history_.push_back(std::move(entry));
        ++historyTotal_;
        while (history_.size() > kHistoryCapacity) {
            history_.erase(history_.begin());
        }
    }

    // The WHAT half of `CharacterIntent` (§3), every step, from the committed option. The HOW half
    // -- velocity and facing -- is the mover's and was written before this ran.
    void publishIntent(const BehaviorContext& ctx, EntityState& state) const {
        if (committed_.name.empty()) {
            return;
        }
        state.intent.type = committed_.intent;
        state.intent.urgency = committed_.urgency;
        if (committed_.stoppingDistance > 0.0f) {
            state.intent.stoppingDistance = committed_.stoppingDistance;
        }
        if (committed_.hasTarget) {
            state.intent.targetPosition =
                subjectKind(committed_.subject) == SubjectKind::Body && ctx.world != nullptr
                    ? lookPoint(*ctx.world, committed_.subject, committed_.target)
                    : committed_.target;
            state.intent.hasTarget = true;
        }
    }

    // ADR-933: whether an event is still one this body remembers hearing.
    bool stillHeard(SubjectId subject) const {
        const std::uint64_t sequence = subjectIndex(subject);
        for (const PerceivedEvent& e : objects_.events()) {
            if (e.sequence == sequence) {
                return true;
            }
        }
        return false;
    }

    // ADR-933: the committed errand, if it is an urgent one that walks somewhere, did not get there.
    // Once per errand; nothing for an errand that is not urgent (ADR-909's habits already hold those)
    // or has no subject to key it by.
    void noteAttempt(double time) {
        // A mind that leaves nothing it could not reach alone (`failSeconds` 0) keeps no attempts either.
        if (!aware_ || committed_.attempted || !(committed_.urgency > 0.0f) || committed_.subject == kNoSubject ||
            !committed_.hasDestination || !(memorySettings_.failSeconds > 0.0f)) {
            return;
        }
        committed_.attempted = true;
        attempts_.push_back(Attempt{committed_.subject, committed_.destination, committed_.tolerance, time});
        while (attempts_.size() > kAttempts) {
            attempts_.erase(attempts_.begin());
        }
    }

    // **Where the body was when it changed its mind** -- not where it was going.
    //
    // The distinction cost a measurement to find. Recording the destination is the obvious thing
    // and it is wrong: the goal model suppresses a place in `visited_` to 0.12 of its weight, so a
    // body that recorded its errand on departure devalued the errand it had just set out on, and
    // the option it was walking to fell behind the three it was not. Measured on the guard fixture:
    // the explorer scored six options, changed its mind at every decision tick, and travelled
    // **0.00 m in 75 seconds**, with the winner in the overlay never being the highest score.
    //
    // `Explore` never had this, because `remember(goal_)` is called in `stepArrive` -- on arrival,
    // not on departure. The position is the same fact seen from the other end and it needs no
    // arrival event: a body that walked to a cairn is standing at the cairn when it decides what to
    // do next, and a body that gave up halfway records the halfway point, which is honest.
    void remember(const glm::vec3& place) {
        if (visitedCapacity_ == 0) {
            return;
        }
        visited_.push_back(place);
        while (visited_.size() > visitedCapacity_) {
            visited_.erase(visited_.begin());
        }
    }

    // ADR-909: a restless body with nothing on offer that walks takes a short walk -- 6 to 14 m, in
    // the 60-degree cone about the way it faces, on its turning circle (ADR-907's destination query),
    // the whole circle if the cone is closed -- and is on its way, so the limit holds whatever its
    // considerers offer. Drawn from (seed, decision tick), a pure function of time, so a scrub takes
    // the walk the play took. Not while an order holds the body, and not while it is already walking
    // somewhere. Where it set out from is a departure like any other, so it does not stroll straight
    // back; the next thing it chooses, or the next time it has stood too long, moves it on.
    void stroll(const BehaviorContext& ctx, const EntityState& state, std::uint32_t seed, std::uint64_t tick) {
        if (ctx.nav == nullptr || ctx.actions == nullptr) {
            return;
        }
        if (ctx.actions->running() && ctx.actions->authority() != Authority::Routine) {
            return;
        }
        if (const ActionDesc* running = ctx.actions->current(Authority::Routine);
            running != nullptr && running->kind == ActionKind::Move) {
            return;
        }
        const glm::vec3 here = state.position();
        const glm::vec2 flat(here.x, here.z);
        Rng rng = Rng::forFrame(seed, tick, kStrollStream);
        DestinationRequest request;
        request.minRadius = 6.0f;
        request.maxRadius = 14.0f;
        request.heading = state.yaw;
        request.spread = 60.0f / kDegrees;
        request.turnRadius = ctx.gait != nullptr ? ctx.gait->turnRadius : 0.0f;
        glm::vec2 to(0.0f);
        bool found = ctx.nav->pickDestination(rng, flat, request, to);
        if (!found) {
            request.spread = kPi;
            request.turnRadius = 0.0f;
            found = ctx.nav->pickDestination(rng, flat, request, to);
        }
        if (!found) {
            return; // boxed in: nothing a short walk can do
        }
        ActionDesc walk;
        walk.kind = ActionKind::Move;
        walk.name = "stroll";
        walk.target.kind = TargetKind::Point;
        walk.target.point = glm::vec3(to.x, ctx.nav->groundHeight(to), to.y);
        walk.tolerance = 1.0f;
        walk.arrival = 2.0f;
        ctx.actions->override(std::vector<ActionDesc>{walk}, Authority::Routine, ctx.time);
        departures_.push_back(Departure{flat, ctx.time});
        while (departures_.size() > kDepartures) {
            departures_.erase(departures_.begin());
        }
        restless_ = false;
        stillFrom_ = here;
        stillSince_ = ctx.time;
        ++strolls_;
    }

    // Whether the routine the body is running is a walk of its own (`stroll`).
    [[nodiscard]] static bool strolling(const BehaviorContext& ctx) {
        const ActionDesc* running = ctx.actions != nullptr ? ctx.actions->current(Authority::Routine) : nullptr;
        return running != nullptr && running->kind == ActionKind::Move && running->name == "stroll";
    }

    // ADR-909: whether an option's actions walk the body anywhere -- a `move` to a point further off
    // than it counts as arrived, or one that follows another body. A stand-off of something already
    // within reach walks nowhere and is a stand, not a departure.
    static bool walksAway(const Option& o, const glm::vec3& here) {
        for (const ActionDesc& a : o.actions) {
            if (a.kind != ActionKind::Move) {
                continue;
            }
            if (a.target.kind != TargetKind::Point) {
                return true;
            }
            const float tolerance = a.tolerance > 0.0f ? a.tolerance : 0.75f;
            if (glm::length(glm::vec2(a.target.point.x - here.x, a.target.point.z - here.z)) > tolerance + 0.5f) {
                return true;
            }
        }
        return false;
    }

    float hertzDefault_, dwellDefault_, marginDefault_, memorySecondsDefault_;
    float stallSecondsDefault_ = 0.0f;
    float stallDistance_ = 1.5f;
    params::Parameter<float>* stallSeconds_ = nullptr;
    glm::vec3 stallFrom_{0.0f};
    double stallSince_ = 0.0;
    bool stallStarted_ = false;
    std::size_t stalls_ = 0;
    // ---- ADR-909 ----
    float maxStillDefault_ = 0.0f;
    float loopDefault_ = 20.0f;
    float loopRadiusDefault_ = 4.0f;
    float loopPenaltyDefault_ = 0.0f;
    params::Parameter<float>* maxStill_ = nullptr;
    params::Parameter<float>* loop_ = nullptr;
    params::Parameter<float>* loopRadius_ = nullptr;
    params::Parameter<float>* loopPenalty_ = nullptr;
    glm::vec3 stillFrom_{0.0f};
    double stillSince_ = 0.0;
    bool stillStarted_ = false;
    bool restless_ = false;
    std::size_t stillBreaks_ = 0;
    std::size_t strolls_ = 0;
    static constexpr std::uint64_t kStrollStream = 0x5357u; // the stroll's own draw (Rng::forFrame)
    std::vector<Departure> departures_;
    static constexpr std::size_t kDepartures = 4;
    // ADR-933: the urgent errands that did not get there, newest last, while the mind's `failSeconds`
    // remembers them. Members, so an ADR-700 checkpoint carries them.
    std::vector<Attempt> attempts_;
    static constexpr std::size_t kAttempts = 8;
    // ADR-933 amended: `failSeconds` as a parameter, "won't try again where it couldn't get to for";
    // null on a decider with no mind.
    params::Parameter<float>* failSeconds_ = nullptr;
    // An urgent walk that has gone this long without getting nearer its goal when something else is
    // chosen was given up, not merely interrupted: a second is several strides, and a walk still
    // getting somewhere resets its count every step it does.
    static constexpr double kGivenUpSeconds = 1.0;
    std::uint16_t memoryCapacity_ = 8;
    std::size_t visitedCapacity_ = 5;
    params::Parameter<float>* hertz_ = nullptr;
    params::Parameter<float>* dwell_ = nullptr;
    params::Parameter<float>* margin_ = nullptr;
    params::Parameter<float>* memorySeconds_ = nullptr;
    std::vector<std::string> paths_;

    // Shared, not owned: a considerer holds no per-character state (decision.hpp), so a checkpoint's
    // copy of this decider may point at the same ones (ADR-700). Their `mutable` members are
    // scratch rebuilt on every call.
    std::vector<std::shared_ptr<StockConsiderer>> considerers_;
    std::vector<std::shared_ptr<TraitScaled>> scaled_;
    std::vector<const IConsiderer*> views_;
    Selector selector_;

    // ---- Phase D ----
    bool aware_ = false;
    float hearing_ = 1.0f;
    MemorySettings memorySettings_{};
    ObjectMemory objects_;
    AttentionModel attention_;
    Personality personality_{};
    MindView view_{};
    std::uint64_t eventCursor_ = 0;
    std::uint64_t planSerial_ = 0;
    bool planActive_ = false;
    struct Committed {
        std::string name;
        SubjectId subject = kNoSubject;
        IntentType intent = IntentType::Custom;
        glm::vec3 target{0.0f};
        bool hasTarget = false;
        float urgency = 0.0f;
        float stoppingDistance = 0.0f;
        float score = 0.0f;
        std::uint8_t kind = 255;
        std::string subjectName;
        // ADR-933: where its walk goes and how near counts as there, and whether its not getting
        // there has been noted.
        glm::vec2 destination{0.0f};
        float tolerance = 0.0f;
        bool hasDestination = false;
        bool attempted = false;
    };
    Committed committed_{};
    std::string lastOutcome_;
    std::string factorsText_;
    std::string attentionName_;
    SubjectId attentionNameFor_ = kNoSubject;
    static constexpr std::size_t kHistoryCapacity = 256;
    static constexpr std::size_t kRecentKinds = 4;
    // A running plan's incumbent is compared at 1.25x its live score (see `Selector::commit`).
    static constexpr float kCommitment = 0.25f;
    std::vector<std::uint8_t> recentKinds_;
    std::vector<DecisionTraceEntry> history_;
    std::size_t historyTotal_ = 0;
    PerceptMemory memory_;
    std::vector<glm::vec3> visited_;
    std::vector<ScoredOption> scored_;
    float lastMargin_ = 0.0f;
    const ActionQueue* queue_ = nullptr;
};

// ---- orbit -----------------------------------------------------------------------------------
//
// Travel slowly around a named point. Separate from `drift` because a craft holding station over
// something is a composed shot and a craft wandering is not, and an author wants to choose.
class Orbit final : public CheckpointedBehavior<Orbit> {
public:
    explicit Orbit(const nlohmann::json* s)
        : around_(readString(s, "around", "")),
          radiusDefault_(readFloat(s, "radius", 12.0f)),
          rateDefault_(readFloat(s, "rate", 2.0f)),
          phaseDefault_(readFloat(s, "phase", 0.0f)),
          simulate_(readString(s, "authority", "visual") == "simulation") {}

    [[nodiscard]] std::string_view kind() const override { return "orbit"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        radius_ = &params.add(floatDesc(prefix + "radius", radiusDefault_, 0.0f, 2000.0f));
        rate_ = &params.add(floatDesc(prefix + "rate", rateDefault_, -360.0f, 360.0f));
        phase_ = &params.add(floatDesc(prefix + "phase", phaseDefault_, -360.0f, 360.0f));
        paths_ = {prefix + "radius", prefix + "rate", prefix + "phase"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }
    void reset(Rng&) override { angle_ = 0.0f; }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset& motion) override {
        const float radius = radius_ != nullptr ? radius_->value() : radiusDefault_;
        const float rate = rate_ != nullptr ? rate_->value() : rateDefault_;
        const float phase = phase_ != nullptr ? phase_->value() : phaseDefault_;
        angle_ += rate * static_cast<float>(ctx.dt);
        const float a = (angle_ + phase) / kDegrees;
        glm::vec3 centre = state.anchor;
        if (!around_.empty() && ctx.world != nullptr) {
            glm::vec3 found{0.0f};
            if (ctx.world->pointOfInterest(around_, found)) {
                centre = found;
            }
        }
        const glm::vec3 offset(std::cos(a) * radius, 0.0f, std::sin(a) * radius);
        // Phase D: `"authority": "simulation"` moves the *body*, not the drawing (R1,
        // `MotionAuthority::Simulation`). An orbit that only offsets the drawing is a craft every
        // character perceives parked at its anchor while it is drawn sweeping across the sky --
        // which is right for a hover and wrong for a saucer that is supposed to arrive and leave.
        if (simulate_) {
            state.travel = (centre - state.anchor) + offset;
            state.airborne = true;
            return;
        }
        motion.position += (centre - state.anchor) + offset;
    }

private:
    std::string around_;
    float radiusDefault_, rateDefault_, phaseDefault_;
    bool simulate_ = false;
    params::Parameter<float>* radius_ = nullptr;
    params::Parameter<float>* rate_ = nullptr;
    params::Parameter<float>* phase_ = nullptr;
    std::vector<std::string> paths_;
    float angle_ = 0.0f;
};


// ---- hop (ADR-1958) ---------------------------------------------------------------------------
//
// A body on a tiles ground (ADR-1955). It picks a tile to go to -- a crown to gather on, the path, a run of sea slabs --
// plans there over the lattice (TileNav, ADR-1957), walks the small steps and hops the rest. A hop is a buoyant arc
// from tile centre to tile centre: horizontally at constant speed, vertically a parabola over `apex` metres, aimed at
// the landing tile's height AT THE LANDING TIME (the ground moves). It lands on the tile's top as it is then, tells the
// ground (which springs, ADR-1954) and recovers. Standing, it rides its tile -- waves, breathing, a neighbour's landing
// -- because it reads the moving surface every step. With no ground in the context it stands still.
// ADR-1997: the hop behaviour runs on a fixed 60 Hz step anchored on the timeline (tick k at k / 60 s), whatever the
// caller's frame rate, so a 30 fps render, a 60 fps live frame and a seek's replay make the same decisions at the same
// instants; positions in the air are closed forms of the render time.
constexpr double kHopRate = 60.0;

class Hop final : public CheckpointedBehavior<Hop> {
public:
    explicit Hop(const nlohmann::json* s)
        : walkDefault_(readFloat(s, "walkSpeed", 1.7f)),
          runDefault_(readFloat(s, "runSpeed", 3.6f)),
          airDefault_(readFloat(s, "airTime", 1.35f)),
          apexDefault_(readFloat(s, "apex", 2.2f)),
          landDefault_(readFloat(s, "landTime", 0.4f)),
          hopChanceDefault_(readFloat(s, "hopChance", 0.35f)),
          strengthDefault_(readFloat(s, "strength", 1.0f)),
          runChance_(readFloat(s, "runChance", 0.4f)),
          pauseMin_(readFloat(s, "pauseMin", 1.0f)),
          pauseMax_(readFloat(s, "pauseMax", 3.5f)),
          goalMin_(static_cast<int>(readFloat(s, "goalMin", 4.0f))),
          goalMax_(static_cast<int>(readFloat(s, "goalMax", 12.0f))),
          wantFlat_(readFloat(s, "preferCrowns", 1.0f)),
          wantPath_(readFloat(s, "preferPath", 0.6f)),
          home_(readFloat(s, "homeRadius", 60.0f)),
          tossThresholdDefault_(readFloat(s, "tossThreshold", 0.0f)),
          tossGainDefault_(readFloat(s, "tossGain", 8.0f)),
          tossCooldownDefault_(readFloat(s, "tossCooldown", 3.0f)),
          tossMax_(readFloat(s, "tossMax", 9.0f)),
          avoidBanks_(readFloat(s, "avoidBanks", 0.0f)),
          clipPop_(readFloat(s, "throwClipPop", 0.60f)),
          clipDown_(readFloat(s, "throwClipDown", 1.12f)),
          clipCrouchRate_(readFloat(s, "throwCrouchRate", 1.0f)),
          clipLift_(readFloat(s, "throwClipLift", 0.0f)),
          crestWindow_(readFloat(s, "throwCrestWindow", 0.7f)),
          crestMargin_(readFloat(s, "throwCrestMargin", 0.1f)),
          minCrest_(readFloat(s, "throwMinCrest", 0.25f)),
          gravity_(readFloat(s, "gravity", 9.81f)) {
        rules_.stepHeight = readFloat(s, "stepHeight", 0.6f);
        rules_.jumpTiles = static_cast<int>(readFloat(s, "jumpTiles", 3.0f));
        rules_.jumpRise = readFloat(s, "jumpRise", 3.0f);
        rules_.jumpDrop = readFloat(s, "jumpDrop", 8.0f);
        rules_.landOnWater = false; // ADR-1997: never on water (a sea slab, a river, a pond)
        // ADR-2003: a keep-out line (world x, z points) and how far to keep off it
        avoidDistance_ = readFloat(s, "avoidDistance", 0.0f);
        if (s != nullptr && s->is_object() && s->contains("avoidLine") && (*s)["avoidLine"].is_array()) {
            for (const auto& q : (*s)["avoidLine"]) {
                if (q.is_array() && q.size() == 2 && q[0].is_number() && q[1].is_number()) {
                    avoidLine_.emplace_back(q[0].get<float>(), q[1].get<float>());
                }
            }
        }
    }

    [[nodiscard]] std::string_view kind() const override { return "hop"; }

    void registerParameters(params::ParameterSet& params, const std::string& prefix) override {
        walk_ = &params.add(floatDesc(prefix + "walkSpeed", walkDefault_, 0.0f, 20.0f));
        run_ = &params.add(floatDesc(prefix + "runSpeed", runDefault_, 0.0f, 40.0f));
        air_ = &params.add(floatDesc(prefix + "airTime", airDefault_, 0.2f, 6.0f));
        apex_ = &params.add(floatDesc(prefix + "apex", apexDefault_, 0.0f, 30.0f));
        hopChance_ = &params.add(floatDesc(prefix + "hopChance", hopChanceDefault_, 0.0f, 1.0f));
        strength_ = &params.add(floatDesc(prefix + "strength", strengthDefault_, 0.0f, 10.0f));
        // ADR-1997: the crest toss. A crest whose upward speed under the body passes `tossThreshold` (m/s; 0 = off)
        // throws it at `tossGain` x the crest's peak speed, at most once per `tossCooldown` seconds.
        tossThreshold_ = &params.add(floatDesc(prefix + "tossThreshold", tossThresholdDefault_, 0.0f, 20.0f));
        tossGain_ = &params.add(floatDesc(prefix + "tossGain", tossGainDefault_, 0.0f, 100.0f));
        tossCooldown_ = &params.add(floatDesc(prefix + "tossCooldown", tossCooldownDefault_, 0.0f, 60.0f));
        paths_ = {prefix + "walkSpeed", prefix + "runSpeed",      prefix + "airTime",  prefix + "apex",
                  prefix + "hopChance", prefix + "strength",      prefix + "tossThreshold", prefix + "tossGain",
                  prefix + "tossCooldown"};
    }
    void collectParameterPaths(std::vector<std::string>& out) const override {
        out.insert(out.end(), paths_.begin(), paths_.end());
    }
    void reset(Rng&) override {
        primed_ = false;
        phase_ = Phase::Pause;
        steps_.clear();
        wantsHop_.clear();
        leg_ = 0;
        timer_ = 0.0f;
        lastToss_ = -1e9;
        withheldUntil_ = -1e9;
        carry_ = 0.0f;
        armed_ = false;
        peak_ = 0.0f;
        tosses_ = 0;
    }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset&) override {
        world::GroundSource* ground = ctx.ground;
        if (ground == nullptr || ground->pitch() <= 0.0f) {
            return; // no tiles to stand on: stand where the scene put it
        }
        const double t = ctx.time;
        if (!primed_) {
            prime(*ground, ctx, state, t);
        }
        // the fixed steps up to now (a seek backwards re-primes: reset)
        const auto target = static_cast<long long>(std::floor(t * kHopRate + 1e-6));
        while (tick_ < target) {
            ++tick_;
            step(*ground, ctx, static_cast<double>(tick_) / kHopRate, static_cast<float>(1.0 / kHopRate));
        }
        // where it is at the render time: on the tile's drawn top, or on its arc
        glm::vec2 xz = pos_;
        float y = ground->at(pos_.x, pos_.y, t).height;
        if (phase_ == Phase::Move) {
            y = y_; // the walk's step ease, from the last step
        } else if ((phase_ == Phase::Pause || phase_ == Phase::Crouch) && carry_ > 0.0f && t >= carry0_) {
            y += carry_ * std::exp(-static_cast<float>(t - carry0_) / kCarryTime); // ADR-2006
        } else if (phase_ == Phase::Air) {
            arcAt(*ground, t, xz, y);
        } else if (phase_ == Phase::Toss) {
            tossAt(*ground, t, xz, y);
        }
        state.travel = glm::vec3(xz.x, y, xz.y) - state.anchor;
        state.yaw = yaw_;
        state.speed = speed_;
        state.activity = activity_;
        state.airborne = phase_ == Phase::Air || phase_ == Phase::Toss;
        // ADR-2000: the jump clip on the throw's own clock -- the crouch from its origin, the flight stretched over the
        // air time -- so the pop is the crest's top and the feet come down as the body lands. 0: the gait's clock.
        if (phase_ == Phase::Crouch || phase_ == Phase::Toss) {
            state.clipOrigin = clipOrigin_;
            state.clipRate = clipRate_;
        } else {
            state.clipRate = 0.0f;
        }
    }

private:
    enum class Phase : std::uint8_t { Pause, Move, Air, Land, Toss, Crouch };

    [[nodiscard]] static float value(const params::Parameter<float>* p, float d) { return p != nullptr ? p->value() : d; }

    // The lattice in the ground's own cells (its origin need not be a multiple of the pitch): tile (0, 0) is the cell
    // under the world origin.
    [[nodiscard]] glm::vec2 tileCentreOf(glm::ivec2 tile, float pitch) const { return c00_ + glm::vec2(tile) * pitch; }
    [[nodiscard]] glm::ivec2 tileOf(glm::vec2 p, float pitch) const {
        return glm::ivec2(glm::round((p - c00_) / pitch));
    }
    [[nodiscard]] bool wet(const world::GroundSource& g, glm::vec2 p, double t) const {
        return wetSample(g.planned(p.x, p.y, t)) || kept(p);
    }
    // ADR-2003 (CPD-R10): with `avoidLine` and `avoidDistance` a body keeps that far off the line (the flight's route,
    // so nothing walks under the lens): a tile whose centre is nearer counts as water to it -- no goal, step, landing
    // or rest there. A walk goes centre to centre, and the distance to a straight line is linear along a step, so the
    // body itself never comes nearer than a centre it stands on. A pure function of where: seek-safe.
    [[nodiscard]] bool kept(glm::vec2 p) const {
        for (const auto& [a, b] : keepOut_) {
            const glm::vec2 ab = b - a;
            const float u = glm::dot(ab, ab) > 1e-8f ? std::clamp(glm::dot(p - a, ab) / glm::dot(ab, ab), 0.0f, 1.0f) : 0.0f;
            if (glm::length(p - (a + ab * u)) < avoidDistance_) return true;
        }
        return false;
    }
    // ADR-1999 (CPD-R4): with `avoidBanks` (0..1, 0 = off) an inland water's bank counts as water to a walker -- no
    // goal, step, landing or rest on it -- so a body keeps a bank's width away from a pond or a river.
    [[nodiscard]] bool wetSample(const world::GroundSample& s) const {
        return tileWet(s, rules_) || (avoidBanks_ > 0.0f && s.bank >= avoidBanks_);
    }
    // The nearest dry tile centre to `p`, within `reach` tiles (rings outward, in a fixed order); `p`'s own tile if none.
    [[nodiscard]] glm::vec2 nearestDry(const world::GroundSource& g, glm::vec2 p, double t, int reach) const {
        const float pitch = g.pitch();
        const glm::ivec2 c = tileOf(p, pitch);
        for (int r = 0; r <= reach; ++r) {
            float best = 1e30f;
            glm::vec2 found{0.0f};
            bool any = false;
            for (int dz = -r; dz <= r; ++dz) {
                for (int dx = -r; dx <= r; ++dx) {
                    if (std::max(std::abs(dx), std::abs(dz)) != r) continue;
                    const glm::vec2 q = tileCentreOf(c + glm::ivec2(dx, dz), pitch);
                    if (wet(g, q, t)) continue;
                    const float d = glm::length(q - p);
                    if (d < best) {
                        best = d;
                        found = q;
                        any = true;
                    }
                }
            }
            if (any) return found;
        }
        return tileCentreOf(c, pitch);
    }

    void prime(world::GroundSource& ground, const BehaviorContext& ctx, const EntityState& state, double t) {
        const glm::vec3 here = state.position();
        c00_ = ground.cellCentre(0.0f, 0.0f);
        // ADR-2003: the keep-out line's segments this body can ever reach (its home, a plan's search window, the
        // distance), so a check reads a handful of segments, not the whole route
        keepOut_.clear();
        if (avoidDistance_ > 0.0f) {
            const glm::vec2 at(here.x, here.z);
            const float reach = home_ + static_cast<float>(rules_.window + 12) * ground.pitch() + avoidDistance_;
            for (std::size_t i = 1; i < avoidLine_.size(); ++i) {
                const glm::vec2 a = avoidLine_[i - 1];
                const glm::vec2 ab = avoidLine_[i] - a;
                const float u = glm::dot(ab, ab) > 1e-8f ? std::clamp(glm::dot(at - a, ab) / glm::dot(ab, ab), 0.0f, 1.0f) : 0.0f;
                if (glm::length(at - (a + ab * u)) <= reach) keepOut_.emplace_back(a, avoidLine_[i]);
            }
        }
        // ADR-1997: a body placed on water starts on the nearest dry tile (12 tiles at most)
        origin_ = nearestDry(ground, ground.cellCentre(here.x, here.z), t, 12);
        pos_ = origin_;
        y_ = ground.at(pos_.x, pos_.y, t).height;
        yaw_ = state.yaw;
        phase_ = Phase::Pause;
        timer_ = ctx.rng != nullptr ? ctx.rng->range(pauseMin_, pauseMax_) : pauseMin_;
        tick_ = static_cast<long long>(std::floor(t * kHopRate + 1e-6));
        activity_ = Activity::Idle;
        speed_ = 0.0f;
        primed_ = true;
    }

    // ADR-1997: the landscape's upward speed under the body (m/s), a central difference over one step on the surface
    // without the bodies' own landings -- a pure function of where and when.
    [[nodiscard]] float groundRise(const world::GroundSource& g, glm::vec2 p, double t) const {
        const double h = 0.5 / kHopRate;
        return static_cast<float>((g.landscape(p.x, p.y, t + h).height - g.landscape(p.x, p.y, t - h).height) /
                                  (2.0 * h));
    }

    // ADR-2001: the crest a throw pops on. From the swing's first top (`topK` steps after `t`, ADR-2000) on: a later top
    // of the same landscape within `throwCrestWindow` seconds that is higher by more than `throwCrestMargin` is the crest
    // the viewer sees (a ring's next ripple, a second train's crest arriving), so the pop moves there, again from it --
    // and so does a climb still going over the chosen top at the window's end, to where it tops -- and the throw's
    // speed is the fastest rise on the way. Then the crest must read as one: no top within the window
    // before it is higher by the margin (the crest has passed: this is its aftershock), and it rose at least
    // `throwMinCrest` metres in the two seconds before it. A pure function of where and when, like the landscape.
    struct Crest {
        int k = 0;
        float peak = 0.0f;
        bool readable = true;
    };
    [[nodiscard]] Crest visibleCrest(const world::GroundSource& g, double t, int topK, float best) const {
        const double step = 1.0 / kHopRate;
        const auto h = [&](int j) { return g.landscape(armPos_.x, armPos_.y, t + j * step).height; };
        Crest c{topK, best, true};
        if (!(crestWindow_ > 0.0f)) {
            return c;
        }
        const int window = static_cast<int>(std::lround(static_cast<double>(crestWindow_) * kHopRate));
        const int cap = static_cast<int>(8.0 * kHopRate);
        float top = h(topK);
        float run = 0.0f; // the fastest rise since the chosen top
        bool rising = false;
        for (int j = topK + 1; j <= cap; ++j) {
            const float r = groundRise(g, armPos_, t + j * step);
            // past the window, unless still climbing over the chosen top: then on to where that climb tops
            if (j > c.k + window && !(rising && h(j) > top + crestMargin_)) break;
            if (r > 0.0f) {
                rising = true;
                run = std::max(run, r);
                continue;
            }
            if (!rising) continue;
            rising = false; // a top at j
            const float hj = h(j);
            if (hj > top + crestMargin_) {
                c.k = j;
                c.peak = std::max(c.peak, run);
                top = hj;
            }
            run = 0.0f;
        }
        float low = top;
        for (int j = c.k - 1; j >= c.k - static_cast<int>(2.0 * kHopRate); --j) {
            const float hj = h(j);
            if (j >= c.k - window && hj > top + crestMargin_) {
                c.readable = false; // higher a moment ago: the crest has passed
                return c;
            }
            low = std::min(low, hj);
        }
        c.readable = top - low >= minCrest_;
        return c;
    }

    // ADR-2002: the tile the viewer sees is the landscape plus the landing springs (ADR-1954), and a neighbour's landing
    // can put the drawn top somewhere the landscape's is not. When the crouch would start, the throw reads the drawn
    // tile under it over the crest's window with the landings made by `t - kDrawnLag` (every body's step is past that
    // instant in a play and in a seek alike, so the answer does not depend on the order the bodies are stepped in). A
    // drawn top higher by `throwCrestMargin` later in the window moves the pop there (the crouch then starts from it);
    // one earlier means the drawn crest has passed: the throw is withheld.
    static constexpr double kDrawnLag = 0.1;
    void drawnCrest(const world::GroundSource& g, double t, glm::ivec2 tile) {
        static const bool landscapeOnly = std::getenv("AVGEN_THROW_LANDSCAPE") != nullptr; // the A/B arm: ADR-2001 alone
        if (!(crestWindow_ > 0.0f) || landscapeOnly) {
            return;
        }
        const double step = 1.0 / kHopRate;
        const double by = t - kDrawnLag;
        const int window = static_cast<int>(std::lround(static_cast<double>(crestWindow_) * kHopRate));
        const auto f = [&](int j) { return g.drawnBy(armPos_.x, armPos_.y, launchAt_ + j * step, by).height; };
        const float at = f(0);
        int best = 0;
        float high = at;
        for (int j = -window; j <= window; ++j) {
            const float h = j == 0 ? at : f(j);
            if (h > high) {
                high = h;
                best = j;
            }
        }
        if (!(high > at + crestMargin_)) {
            return;
        }
        if (best < 0 || best == window) { // passed already, or still climbing at the window's end
            armed_ = false;
            withheldUntil_ = launchAt_ + crestWindow_;
            withheldTile_ = tile;
            return;
        }
        launchAt_ += best * step;
    }

    // ADR-2006 (CPD-R13): how far ahead a walker looks for a step up (seconds of its walk), and how fast it rises to it.
    static constexpr float kStepLead = 0.25f;
    static constexpr float kStepRise = 0.06f;
    // ...and the height a walker was still easing down when it stopped (pause, crouch): it eases out over kCarryTime
    // seconds in the drawn position rather than snapping to the tile in one frame.
    static constexpr float kCarryTime = 0.05f;
    // ADR-2005: how far from a tile's centre a walker may start a crouch, and how long it takes to settle onto it.
    static constexpr float kCrouchReach = 1.0f;
    static constexpr float kCrouchSettle = 0.4f;
    static constexpr float kMinCrouch = 0.1f;
    static constexpr float kSettleSpeed = 2.5f; // m/s at most: a crouch with less time than that to settle waits
    void leaveMove(const world::GroundSource& g, double t) {
        if (phase_ != Phase::Move) return;
        carry_ = std::max(0.0f, y_ - g.at(pos_.x, pos_.y, t).height);
        carry0_ = t;
    }

    // One fixed step at time `t`.
    void step(world::GroundSource& ground, const BehaviorContext& ctx, double t, float dt) {
        const float pitch = ground.pitch();
        speed_ = 0.0f;
        activity_ = Activity::Idle;
        // ADR-1997, timed by ADR-1998: a crest passing under a body on its feet throws it at the PEAK of the ground's
        // upward speed under it -- the instant the visible tile is pushing up hardest, so it reads as the wave throwing
        // it. The landscape is a pure function of where and when (the song's ground), so when a rising swing first
        // passes the threshold the body looks ahead along it (until the rise falls under the threshold or a fifth under
        // its best; 4 s at most, then again from there) and takes the throw at its fastest instant, at that speed. A walk
        // onto another tile looks again from there. The cooldown runs from the last throw.
        if (phase_ == Phase::Pause || phase_ == Phase::Move) {
            const float threshold = value(tossThreshold_, tossThresholdDefault_);
            // ADR-2005 (CPD-R13): a walker mid-step reads the crest of the tile it is stepping onto -- the centre it will
            // stand on -- and, armed there, stops on it instead of walking on.
            armPos_ = phase_ == Phase::Move && leg_ < steps_.size() ? tileCentreOf(steps_[leg_].tile, pitch) : pos_;
            const glm::ivec2 tile = tileOf(armPos_, pitch);
            if (threshold > 0.0f && t - lastToss_ >= static_cast<double>(value(tossCooldown_, tossCooldownDefault_))) {
                const double step = 1.0 / kHopRate;
                if (t < withheldUntil_ - 1e-9 && tile == withheldTile_) {
                    armed_ = false; // ADR-2001: a withheld swing, until its crest has passed
                } else if (!armed_ || tile != armedTile_ || (t >= launchAt_ - 1e-9 && rescan_)) {
                    // arm only on a rising swing (a cooldown that ends past a swing's fastest instant waits for the next)
                    armed_ = false;
                    const float now = groundRise(ground, armPos_, t);
                    if (now >= threshold && now >= groundRise(ground, armPos_, t - step)) {
                        float best = now;
                        int bestK = 0;
                        int k = 1;
                        const int cap = static_cast<int>(4.0 * kHopRate);
                        for (; k <= cap; ++k) {
                            const float r = groundRise(ground, armPos_, t + k * step);
                            if (r < threshold || r < 0.8f * best) break; // the swing is over, or well past its peak
                            if (r > best) {
                                best = r;
                                bestK = k;
                            }
                        }
                        // ADR-2000: on to the crest's top -- where the rise falls to nothing -- which is where it pops
                        int topK = bestK;
                        bool top = false;
                        if (k <= cap) {
                            for (topK = bestK + 1; topK <= cap; ++topK) {
                                if (groundRise(ground, armPos_, t + topK * step) <= 0.0f) {
                                    top = true;
                                    break;
                                }
                            }
                        }
                        // ADR-2001: the crest the viewer sees -- the highest top of the swing, not the first one after
                        // its fastest rise -- and none at all when the crest has already passed or is too small to read
                        const Crest crest = top ? visibleCrest(ground, t, topK, best) : Crest{topK, best, true};
                        if (!crest.readable) {
                            withheldUntil_ = t + crest.k * step; // this swing throws nobody: wait for the next one
                            withheldTile_ = tile;
                        } else {
                            armed_ = true;
                            drawnChecked_ = false;
                            if (phase_ == Phase::Move && leg_ < steps_.size()) { // ADR-2005: stop on that centre
                                steps_.resize(leg_ + 1);
                                wantsHop_.resize(std::min(wantsHop_.size(), leg_ + 1));
                            }
                            armedTile_ = tile;
                            peak_ = crest.peak;
                            launchAt_ = t + (top ? crest.k : bestK) * step;
                            peakAt_ = t + bestK * step;
                            rescan_ = k > cap || !top; // still climbing at the horizon: look again from there
                        }
                    }
                }
                // A/B arm (the Throw Lab's "before"): ADR-1998's timing -- thrown at the fastest rise, no crouch, the clip
                // on the gait's clock and switched to the fall at the apex
                static const bool adr1998 = std::getenv("AVGEN_THROW_ADR1998") != nullptr;
                if (adr1998 && armed_ && !rescan_ && t >= peakAt_ - 1e-9) {
                    toss(ground, t, peak_);
                    armed_ = false;
                    return;
                }
                // the crouch starts so that the clip's pop lands on the crest's top (mid-crouch when it armed late)
                const double lead = static_cast<double>(clipPop_ / std::max(clipCrouchRate_, 0.05f));
                double crouchAt = launchAt_ - lead;
                // ADR-2005 (CPD-R13): the crouch begins only near a tile's centre (within kCrouchReach, with time to
                // settle at kSettleSpeed before the pop), and settles onto it as it crouches. A walker further out finishes its step first (arriving on another tile, it
                // looks again from there), so the throw takes off -- and, straight up, lands -- on the centre, never at
                // an edge with its feet over the gap.
                const glm::vec2 centre = tileCentreOf(tile, pitch);
                const float off = glm::length(pos_ - centre);
                // and with at least kMinCrouch seconds before the pop (an arm too late for a crouch lets the crest go)
                const bool onCentre = launchAt_ - t >= static_cast<double>(kMinCrouch) - 1e-9 &&
                                      (off <= 0.05f || (off <= kCrouchReach && launchAt_ - t >= off / kSettleSpeed));
                if (armed_ && !rescan_ && t > launchAt_ + 1e-9) {
                    armed_ = false; // its crest has gone by without a crouch: look again
                }
                // ADR-2002: committing to the crouch, the throw looks once at the drawn tile it will pop from
                if (!adr1998 && armed_ && !rescan_ && onCentre && t >= crouchAt - 1e-9 && !drawnChecked_) {
                    drawnChecked_ = true;
                    drawnCrest(ground, t, tile);
                    crouchAt = launchAt_ - lead;
                }
                if (!adr1998 && armed_ && !rescan_ && onCentre && t >= crouchAt - 1e-9) {
                    leaveMove(ground, t);
                    phase_ = Phase::Crouch;
                    crouchFrom_ = pos_;
                    crouchTo_ = centre;
                    crouchStart_ = t;
                    clipOrigin_ = crouchAt;
                    clipRate_ = std::max(clipCrouchRate_, 0.05f);
                    steps_.clear();
                    wantsHop_.clear();
                    leg_ = 0;
                }
            } else {
                armed_ = false;
            }
        }
        switch (phase_) {
        case Phase::Pause: {
            y_ = ground.at(pos_.x, pos_.y, t).height; // riding the tile
            timer_ -= dt;
            if (timer_ <= 0.0f) {
                plan(ground, ctx, t);
            }
            break;
        }
        case Phase::Move: {
            if (leg_ >= steps_.size()) {
                leaveMove(ground, t);
                pause(ctx);
                break;
            }
            const TileStep st = steps_[leg_];
            const glm::vec2 target = tileCentreOf(st.tile, pitch);
            const bool hopByChoice = st.edge == TileEdge::Walk && leg_ < wantsHop_.size() && wantsHop_[leg_];
            if (st.edge == TileEdge::Jump || hopByChoice) {
                launch(ground, target, t, value(air_, airDefault_));
                activity_ = Activity::Jump;
                break;
            }
            const float walk = running_ ? value(run_, runDefault_) : value(walk_, walkDefault_);
            const glm::vec2 to = target - pos_;
            const float dist = glm::length(to);
            const float stepLen = walk * dt;
            if (dist <= stepLen || dist < 1e-4f) {
                pos_ = target;
                ++leg_;
            } else {
                pos_ += to / dist * stepLen;
                face(to, dt);
            }
            // never inside the tile; down a step over a few steps. ADR-2006 (CPD-R13): up a step from just before its
            // edge -- the ground a short stride ahead (kStepLead seconds of the walk) draws the body up over kStepRise
            // seconds -- instead of in one frame (art's stepHeight 3 popped walkers up to 3.4 m between two frames).
            const float under = ground.at(pos_.x, pos_.y, t).height;
            float ahead = under;
            if (dist > 1e-4f) {
                const glm::vec2 a = pos_ + to / dist * std::min(dist, walk * kStepLead);
                ahead = ground.at(a.x, a.y, t).height;
            }
            if (ahead > y_ + 1e-4f) {
                y_ = std::max(under, y_ + (ahead - y_) * std::min(1.0f, dt / kStepRise));
            } else {
                y_ = under >= y_ ? under : y_ + (under - y_) * std::min(1.0f, dt / 0.08f);
            }
            speed_ = walk;
            activity_ = running_ ? Activity::Run : Activity::Walk;
            break;
        }
        case Phase::Air: {
            const auto s = static_cast<float>((t - air0_) / std::max(airT_, 1e-3f));
            if (s >= 1.0f - 1e-5f) {
                land(ground, airTo_, t);
                ++leg_;
                break;
            }
            face(airTo_ - airFrom_, dt);
            speed_ = glm::length(airTo_ - airFrom_) / std::max(airT_, 1e-3f);
            activity_ = s < 0.5f ? Activity::Jump : Activity::Fall;
            break;
        }
        case Phase::Toss: {
            const auto tau = static_cast<float>(t - toss0_);
            if (tau >= tossT_ - 1e-5f) {
                land(ground, tossTo_, t);
                steps_.clear(); // a throw ends the walk it interrupted: rest, then plan afresh
                wantsHop_.clear();
                leg_ = 0;
                break;
            }
            if (glm::dot(tossTo_ - tossFrom_, tossTo_ - tossFrom_) > 1e-6f) face(tossTo_ - tossFrom_, dt);
            speed_ = glm::length(tossTo_ - tossFrom_) / std::max(tossT_, 1e-3f);
            static const bool adr1998 = std::getenv("AVGEN_THROW_ADR1998") != nullptr; // the A/B arm
            activity_ = adr1998 && tossV0_ - gravity_ * tau <= 0.0f ? Activity::Fall : Activity::Jump; // ADR-2000: one clip
            break;
        }
        case Phase::Crouch: {
            // ADR-2000: on the tile's drawn top, riding the crest up, crouching on the jump clip's clock; at the crest's
            // top the pop: thrown at the swing's fastest rise, the flight on the same clip, stretched to the air time
            {   // ADR-2005: settling onto the tile's centre over the crouch's first kCrouchSettle seconds
                const double settle = std::max(std::min(static_cast<double>(kCrouchSettle), launchAt_ - crouchStart_),
                                               1.0 / kHopRate); // done by the pop when the crouch is short
                const float u = std::clamp(static_cast<float>((t - crouchStart_) / settle), 0.0f, 1.0f);
                pos_ = glm::mix(crouchFrom_, crouchTo_, u * u * (3.0f - 2.0f * u));
            }
            y_ = ground.at(pos_.x, pos_.y, t).height;
            activity_ = Activity::Jump;
            if (t >= launchAt_ - 1e-9) {
                armed_ = false;
                toss(ground, t, peak_, clipLift_);
                clipRate_ = std::max(clipDown_ - clipPop_, 0.05f) / std::max(tossT_, 0.05f);
                clipOrigin_ = t - static_cast<double>(clipPop_ / clipRate_);
            }
            break;
        }
        case Phase::Land: {
            y_ = ground.at(pos_.x, pos_.y, t).height;
            timer_ -= dt;
            activity_ = Activity::Land;
            if (timer_ <= 0.0f) {
                if (leg_ < steps_.size()) {
                    phase_ = Phase::Move;
                } else {
                    pause(ctx);
                }
            }
            break;
        }
        }
    }

    void land(world::GroundSource& ground, glm::vec2 at, double t) {
        pos_ = at;
        y_ = ground.at(pos_.x, pos_.y, t).height;
        ground.landed(pos_, t, value(strength_, strengthDefault_));
        phase_ = Phase::Land;
        timer_ = landDefault_;
        activity_ = Activity::Land;
    }

    // ADR-1997: the throw. Straight up at gain x the crest's speed (at most tossMax), on along the walk it was making
    // (a resting body goes up and down where it stands), and down on a dry tile -- steered to the nearest one when the
    // course would end on water. The flight is solved now, on the planning surface, step by step, so where and when it
    // lands is what a seek replays; the drawn arc meets the drawn top at the landing (tossAt).
    void toss(world::GroundSource& ground, double t, float crest, float lift = 0.0f) {
        float v0 = std::min(value(tossGain_, tossGainDefault_) * crest, tossMax_);
        if (lift > 0.0f) { // ADR-2000: the clip's own jump is part of the height
            v0 = std::sqrt(std::max(v0 * v0 - 2.0f * gravity_ * lift, 0.25f * v0 * v0));
        }
        tossFrom_ = pos_;
        const float flat = 2.0f * v0 / std::max(gravity_, 1e-3f); // the time aloft over level ground
        glm::vec2 to = pos_;
        if (phase_ == Phase::Move && leg_ < steps_.size()) {
            const glm::vec2 dir = tileCentreOf(steps_[leg_].tile, ground.pitch()) - pos_;
            if (glm::dot(dir, dir) > 1e-8f) {
                to = pos_ + glm::normalize(dir) * (running_ ? value(run_, runDefault_) : value(walk_, walkDefault_)) * flat;
            }
        }
        if (wet(ground, to, t + flat)) {
            to = nearestDry(ground, to, t + flat, 3);
        }
        tossTo_ = to;
        tossH_ = flat;
        toss0_ = t;
        tossV0_ = v0;
        tossY0_ = ground.planned(pos_.x, pos_.y, t).height;
        // land at the first step where the ballistic height meets the planning surface under the course
        const double dt = 1.0 / kHopRate;
        double T = dt;
        for (int k = 1; k < static_cast<int>(8.0 * kHopRate); ++k) {
            const double tau = k * dt;
            const glm::vec2 p = glm::mix(tossFrom_, tossTo_, std::min(1.0f, static_cast<float>(tau / tossH_)));
            const float yb = tossY0_ + v0 * static_cast<float>(tau) - 0.5f * gravity_ * static_cast<float>(tau * tau);
            T = tau;
            if (tau > 0.5 * tossH_ && yb <= ground.planned(p.x, p.y, t + tau).height) break;
        }
        tossT_ = static_cast<float>(T);
        const glm::vec2 end = glm::mix(tossFrom_, tossTo_, std::min(1.0f, static_cast<float>(T / tossH_)));
        tossTo_ = end;
        tossH_ = static_cast<float>(T);
        tossMiss_ = ground.planned(end.x, end.y, t + T).height -
                    (tossY0_ + v0 * tossT_ - 0.5f * gravity_ * tossT_ * tossT_);
        lastToss_ = t;
        peak_ = 0.0f;
        ++tosses_;
        phase_ = Phase::Toss;
        activity_ = Activity::Jump;
    }

    // The thrown body at render time t: the ballistic height over the planning surface, carried onto the drawn one
    // (both ends' drawn-minus-planned, blended along the flight), and the step's rounding at the landing spread over
    // it -- so it leaves the drawn top and comes down on it exactly.
    void tossAt(const world::GroundSource& g, double t, glm::vec2& xz, float& y) const {
        const float tau = std::clamp(static_cast<float>(t - toss0_), 0.0f, tossT_);
        const float u = tau / std::max(tossT_, 1e-4f);
        xz = glm::mix(tossFrom_, tossTo_, u);
        const float yb = tossY0_ + tossV0_ * tau - 0.5f * gravity_ * tau * tau + tossMiss_ * u;
        const float from = g.at(tossFrom_.x, tossFrom_.y, t).height - g.planned(tossFrom_.x, tossFrom_.y, t).height;
        const float to = g.at(tossTo_.x, tossTo_.y, t).height - g.planned(tossTo_.x, tossTo_.y, t).height;
        y = yb + from * (1.0f - u) + to * u;
    }

    // ADR-1964: the hop's arc is a function of NOW -- both ends on the drawn ground at this instant, the rise from the
    // planning surface at launch -- so a seek that lands mid-hop puts the body where a play does.
    void arcAt(const world::GroundSource& g, double t, glm::vec2& xz, float& y) const {
        const float s = std::clamp(static_cast<float>((t - air0_) / std::max(airT_, 1e-3f)), 0.0f, 1.0f);
        const float fromH = g.at(airFrom_.x, airFrom_.y, t).height;
        const float landH = g.at(airTo_.x, airTo_.y, t).height;
        xz = glm::mix(airFrom_, airTo_, s);
        y = fromH + (landH - fromH) * s + 4.0f * airApex_ * s * (1.0f - s);
    }

    void face(glm::vec2 dir, float dt) {
        if (glm::dot(dir, dir) < 1e-10f) return;
        const float want = std::atan2(dir.x, dir.y);
        float d = want - yaw_;
        while (d > kPi) d -= kTwoPi;
        while (d < -kPi) d += kTwoPi;
        yaw_ += d * std::min(1.0f, dt * 8.0f);
    }

    void pause(const BehaviorContext& ctx) {
        phase_ = Phase::Pause;
        steps_.clear();
        wantsHop_.clear();
        leg_ = 0;
        timer_ = ctx.rng != nullptr ? ctx.rng->range(pauseMin_, pauseMax_) : pauseMin_;
    }

    void launch(world::GroundSource& ground, glm::vec2 to, double t, float airTime) {
        airFrom_ = pos_;
        airTo_ = to;
        air0_ = t;
        airT_ = airTime;
        // the extra rise over a step up, from the planning surface (what a seek replays identically)
        const float rise = ground.planned(to.x, to.y, t + airTime).height - ground.planned(pos_.x, pos_.y, t).height;
        airApex_ = value(apex_, apexDefault_) + 0.5f * std::max(0.0f, rise);
        phase_ = Phase::Air;
    }

    // Picks a tile to go to and plans there: candidates in a ring of goalMin..goalMax tiles, scored by what the
    // character likes (crowns, the path), kept within `homeRadius` of where it started, never on water (ADR-1997).
    void plan(world::GroundSource& ground, const BehaviorContext& ctx, double t) {
        const float pitch = ground.pitch();
        const glm::ivec2 here = tileOf(pos_, pitch);
        glm::ivec2 best = here;
        float bestScore = -1e9f;
        for (int k = 0; k < 16; ++k) {
            const float ang = ctx.rng != nullptr ? ctx.rng->range(0.0f, kTwoPi) : static_cast<float>(k);
            const float r = ctx.rng != nullptr
                                ? ctx.rng->range(static_cast<float>(goalMin_), static_cast<float>(goalMax_))
                                : static_cast<float>(goalMin_);
            const float noise = ctx.rng != nullptr ? 0.4f * ctx.rng->nextFloat() : 0.0f;
            const glm::ivec2 c = here + glm::ivec2(glm::round(glm::vec2(std::cos(ang), std::sin(ang)) * r));
            const glm::vec2 centre = tileCentreOf(c, pitch);
            if (glm::length(centre - origin_) > home_ || c == here) continue;
            const world::GroundSample g = ground.planned(centre.x, centre.y, t);
            if (wetSample(g) || kept(centre)) continue;
            const float score = wantFlat_ * g.flat + wantPath_ * g.path + noise;
            if (score > bestScore) {
                bestScore = score;
                best = c;
            }
        }
        const auto query = [&](glm::ivec2 tile) {
            const glm::vec2 c = tileCentreOf(tile, pitch);
            world::GroundSample g = ground.planned(c.x, c.y, t); // ADR-1964: what no route moves
            if (wetSample(g) || kept(c)) g.water = 1.0f;          // ADR-1999/2003: a bank or the line, water to TileNav
            return g;
        };
        TilePath path = planTiles(query, here, best, rules_);
        if (!path.found || path.steps.empty()) {
            timer_ = 1.0f; // nowhere to go: rest a little and try again
            return;
        }
        steps_ = std::move(path.steps);
        const float chance = value(hopChance_, hopChanceDefault_);
        wantsHop_.assign(steps_.size(), false);
        for (std::size_t i = 0; i < steps_.size(); ++i) {
            wantsHop_[i] = ctx.rng != nullptr && ctx.rng->nextFloat() < chance;
        }
        running_ = ctx.rng != nullptr && ctx.rng->nextFloat() < runChance_;
        leg_ = 0;
        phase_ = Phase::Move;
    }

    float walkDefault_, runDefault_, airDefault_, apexDefault_, landDefault_, hopChanceDefault_, strengthDefault_;
    float runChance_;
    float pauseMin_, pauseMax_;
    int goalMin_, goalMax_;
    float wantFlat_, wantPath_, home_;
    float tossThresholdDefault_, tossGainDefault_, tossCooldownDefault_, tossMax_, avoidBanks_;
    // CPD-R7 (ADR-2000): the jump clip's own clock. `throwClipPop` is the clip second the feet leave the floor,
    // `throwClipDown` the second they meet it again (the Glowmere aliens' `Jumping`, measured in the Throw Lab: 0.60
    // and 1.12); the crouch before the pop plays at `throwCrouchRate`.
    float clipPop_, clipDown_, clipCrouchRate_;
    // ...and `throwClipLift`, how high the clip itself lifts the feet in its jump (m, at the body's scale; the aliens'
    // 1.52 at 1.94x): the throw's arc gives up that much apex, so the drawn jump peaks where the throw says.
    float clipLift_;
    // ADR-2001: which crest a throw pops on (visibleCrest): a later top within `throwCrestWindow` s higher by more than
    // `throwCrestMargin` m moves the pop there; none when a higher one passed within the window, or the crest rose less
    // than `throwMinCrest` m.
    float crestWindow_, crestMargin_, minCrest_;
    // ADR-2003: the keep-out line, and the segments of it this body can reach (found when it is primed)
    std::vector<glm::vec2> avoidLine_;
    float avoidDistance_ = 0.0f;
    std::vector<std::pair<glm::vec2, glm::vec2>> keepOut_;
    float gravity_;
    TileNavRules rules_;
    params::Parameter<float>* walk_ = nullptr;
    params::Parameter<float>* run_ = nullptr;
    params::Parameter<float>* air_ = nullptr;
    params::Parameter<float>* apex_ = nullptr;
    params::Parameter<float>* hopChance_ = nullptr;
    params::Parameter<float>* strength_ = nullptr;
    params::Parameter<float>* tossThreshold_ = nullptr;
    params::Parameter<float>* tossGain_ = nullptr;
    params::Parameter<float>* tossCooldown_ = nullptr;
    std::vector<std::string> paths_;

    bool primed_ = false;
    long long tick_ = 0;
    Phase phase_ = Phase::Pause;
    Activity activity_ = Activity::Idle;
    float speed_ = 0.0f;
    glm::vec2 c00_{0.0f};
    glm::vec2 origin_{0.0f};
    glm::vec2 pos_{0.0f};
    float y_ = 0.0f;
    float yaw_ = 0.0f;
    float timer_ = 0.0f;
    bool running_ = false;
    std::vector<TileStep> steps_;
    std::vector<bool> wantsHop_;
    std::size_t leg_ = 0;
    glm::vec2 airFrom_{0.0f};
    glm::vec2 airTo_{0.0f};
    double air0_ = 0.0;
    float airT_ = 1.0f;
    float airApex_ = 0.0f;
    // ADR-1997: the toss
    double lastToss_ = -1e9;
    bool armed_ = false;
    float peak_ = 0.0f;
    double launchAt_ = 0.0;     // ADR-1998: the swing's fastest instant, where the throw comes
    glm::ivec2 armedTile_{0};   // the tile it was found under
    bool rescan_ = false;       // the swing outran the look-ahead: look again at launchAt_
    double peakAt_ = 0.0;       // the swing's fastest instant (the A/B arm throws there)
    double withheldUntil_ = -1e9; // ADR-2001: a swing that throws nobody, until its crest has passed (on this tile)
    glm::ivec2 withheldTile_{0};
    bool drawnChecked_ = false;   // ADR-2002: the drawn tile has been read for this throw
    glm::vec2 armPos_{0.0f};      // ADR-2005: where the crest is read (the centre a walker is stepping onto)
    glm::vec2 crouchFrom_{0.0f};  // ADR-2005: the crouch settles from here onto the tile's centre
    glm::vec2 crouchTo_{0.0f};
    double crouchStart_ = 0.0;
    float carry_ = 0.0f;          // ADR-2006: the descent a walker was still easing when it stopped, and when
    double carry0_ = 0.0;
    double clipOrigin_ = 0.0;   // ADR-2000: the jump clip's clock (origin, rate)
    float clipRate_ = 0.0f;
    int tosses_ = 0;
    glm::vec2 tossFrom_{0.0f};
    glm::vec2 tossTo_{0.0f};
    double toss0_ = 0.0;
    float tossT_ = 1.0f;
    float tossH_ = 1.0f;
    float tossV0_ = 0.0f;
    float tossY0_ = 0.0f;
    float tossMiss_ = 0.0f;
};

// ADR-2007 (CPD-R12): a beach ball. A light, lively body that bounces on the tiles' drawn tops -- the ground the viewer
// sees, the landing springs included (read with the landings every body has passed, ADR-2002) -- and takes their
// motion: a tile rising under it adds its upward speed, and the land's slope across the neighbouring tiles tilts the
// bounce, so a wave ramps it. It strikes a tile's side when it runs into a taller one. A bounce never dies (each
// leaves at least fast enough to reach `minBounce` metres), and a ball strays at most `homeRadius` from where it was
// placed before its bounces steer it back. Its impacts spring the tile like an alien's landing, as a landing with a
// negative strength: no alien landing glow, its own (TileBallSpec). On the hop's fixed 60 Hz step, so a seek, a 30
// fps render and a 60 fps play bounce it alike; between steps it is drawn on its ballistic arc.
class Ball final : public CheckpointedBehavior<Ball> {
public:
    explicit Ball(const nlohmann::json* s)
        : radius_(readFloat(s, "radius", 0.6f)),
          gravityScale_(readFloat(s, "gravityScale", 0.35f)),
          drag_(readFloat(s, "drag", 0.05f)),
          restitution_(readFloat(s, "restitution", 0.92f)),
          minBounce_(readFloat(s, "minBounce", 3.0f)),
          maxSpeed_(readFloat(s, "maxSpeed", 25.0f)),
          tileKick_(readFloat(s, "tileKick", 1.0f)),
          slope_(readFloat(s, "slope", 1.0f)),
          home_(readFloat(s, "homeRadius", 30.0f)),
          strength_(readFloat(s, "strength", 0.5f)),
          gravity_(readFloat(s, "gravity", 9.81f)) {
        if (s != nullptr && s->is_object() && s->contains("velocity") && (*s)["velocity"].is_array() &&
            (*s)["velocity"].size() == 3) {
            const auto& v = (*s)["velocity"];
            for (int i = 0; i < 3; ++i) {
                if (v[i].is_number()) v0_[i] = v[i].get<float>();
            }
        }
    }

    [[nodiscard]] std::string_view kind() const override { return "ball"; }

    void registerParameters(params::ParameterSet&, const std::string&) override {}
    void collectParameterPaths(std::vector<std::string>&) const override {}
    void reset(Rng&) override {
        primed_ = false;
        impacts_ = 0;
    }

    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset&) override {
        world::GroundSource* ground = ctx.ground;
        if (ground == nullptr || ground->pitch() <= 0.0f) {
            return;
        }
        const double t = ctx.time;
        if (!primed_) {
            const glm::vec3 here = state.position();
            home_xz_ = glm::vec2(here.x, here.z);
            p_ = here;
            p_.y = std::max(p_.y, surface(*ground, home_xz_, t) + radius_ + 1.0f);
            v_ = v0_;
            tick_ = static_cast<long long>(std::floor(t * kRate + 1e-6));
            primed_ = true;
        }
        const auto target = static_cast<long long>(std::floor(t * kRate + 1e-6));
        while (tick_ < target) {
            ++tick_;
            step(*ground, static_cast<double>(tick_) / kRate, static_cast<float>(1.0 / kRate));
        }
        // on its arc since the last step, never below the drawn top
        const auto tau = static_cast<float>(t - static_cast<double>(tick_) / kRate);
        const float g = gravity_ * gravityScale_;
        glm::vec3 p = p_ + v_ * tau - glm::vec3(0.0f, 0.5f * g * tau * tau, 0.0f);
        p.y = std::max(p.y, surface(*ground, glm::vec2(p.x, p.z), t) + radius_);
        state.travel = p - state.anchor;
        state.speed = glm::length(v_);
        state.activity = Activity::Idle;
        state.airborne = false;
    }

    // For tests: how many times it has struck the ground.
    [[nodiscard]] int impacts() const { return impacts_; }

private:
    static constexpr double kRate = 60.0;
    static constexpr double kLag = 0.1; // ADR-2002's: the landings every body has passed

    [[nodiscard]] static float surface(const world::GroundSource& g, glm::vec2 p, double t) {
        return g.drawnBy(p.x, p.y, t, t - kLag).height;
    }

    void step(world::GroundSource& g, double t, float dt) {
        const float grav = gravity_ * gravityScale_;
        v_.y -= grav * dt;
        v_ *= std::exp(-drag_ * dt);
        glm::vec3 next = p_ + v_ * dt;
        const glm::vec2 cellFrom = g.cellCentre(p_.x, p_.z);
        const glm::vec2 cellTo = g.cellCentre(next.x, next.z);
        float under = surface(g, glm::vec2(next.x, next.z), t);
        // a taller tile's side: bounce off it, back the way it came
        if (cellTo != cellFrom && under > next.y - radius_ + 0.25f * radius_ &&
            surface(g, cellFrom, t) <= p_.y - radius_ + 0.05f) {
            if (std::abs(cellTo.x - cellFrom.x) > 1e-3f) v_.x = -v_.x * restitution_;
            if (std::abs(cellTo.y - cellFrom.y) > 1e-3f) v_.z = -v_.z * restitution_;
            next = glm::vec3(p_.x, next.y, p_.z);
            under = surface(g, glm::vec2(next.x, next.z), t);
        }
        if (next.y - radius_ < under) {
            const glm::vec2 xz(next.x, next.z);
            const double h = 0.5 / kRate;
            const auto rise = static_cast<float>((g.drawnBy(xz.x, xz.y, t + h, t - kLag).height -
                                                  g.drawnBy(xz.x, xz.y, t - h, t - kLag).height) / (2.0 * h));
            const float pitch = g.pitch();
            const float sx = (g.landscape(xz.x + pitch, xz.y, t).height - g.landscape(xz.x - pitch, xz.y, t).height) /
                             (2.0f * pitch);
            const float sz = (g.landscape(xz.x, xz.y + pitch, t).height - g.landscape(xz.x, xz.y - pitch, t).height) /
                             (2.0f * pitch);
            const glm::vec3 n = glm::normalize(glm::vec3(-slope_ * sx, 1.0f, -slope_ * sz));
            const glm::vec3 surfaceV(0.0f, std::max(rise, 0.0f) * tileKick_, 0.0f);
            glm::vec3 rel = v_ - surfaceV;
            const float vn = glm::dot(rel, n);
            if (vn < 0.0f) {
                rel -= (1.0f + restitution_) * vn * n;
                v_ = rel + surfaceV;
                const float floor = std::sqrt(2.0f * grav * std::max(minBounce_, 0.0f));
                v_.y = std::max(v_.y, floor); // never dies
                const glm::vec2 toHome = home_xz_ - xz;
                const float out = glm::length(toHome);
                if (home_ > 0.0f && out > home_) { // back toward home
                    const glm::vec2 vh(v_.x, v_.z);
                    const glm::vec2 want = toHome / out * std::max(glm::length(vh), 2.0f);
                    const glm::vec2 m = glm::mix(vh, want, 0.6f);
                    v_.x = m.x;
                    v_.z = m.y;
                }
                const float sp = glm::length(v_);
                if (sp > maxSpeed_) v_ *= maxSpeed_ / sp;
                g.landed(xz, t, -strength_ * std::clamp(-vn / 8.0f, 0.2f, 1.0f));
                ++impacts_;
            }
            next.y = under + radius_;
        }
        p_ = next;
    }

    float radius_, gravityScale_, drag_, restitution_, minBounce_, maxSpeed_, tileKick_, slope_, home_, strength_,
        gravity_;
    glm::vec3 v0_{2.0f, 6.0f, 1.0f};
    bool primed_ = false;
    long long tick_ = 0;
    glm::vec3 p_{0.0f};
    glm::vec3 v_{0.0f};
    glm::vec2 home_xz_{0.0f};
    int impacts_ = 0;
};

} // namespace

float BehaviorContext::signal(std::string_view name) const {
    if (bus == nullptr) {
        return 0.0f;
    }
    const auto id = bus->find(name);
    return id ? bus->value(*id) : 0.0f;
}

bool BehaviorContext::event(std::string_view name) const {
    if (bus == nullptr) {
        return false;
    }
    const auto id = bus->find(name);
    return id && bus->event(*id);
}

std::vector<std::string_view> behaviorKinds() {
    return {"hover",  "drift",  "bank",     "spin",  "wander",
            "explore", "ground", "liveliness", "lookAt", "interest", "orbit", "decide", "hop", "ball"};
}


// Phase C §65: a body driven through a script of motion requests. **Not a script of clips**: each
// segment says how the body should move (a speed, a turn rate, and the angle its travel makes with
// its facing), and whatever provider the body runs on decides what motion to play for it. A
// sequence of clips would demonstrate nothing about a matcher.
//
// The body turns its facing at `turn` rad/s and travels at `speed` in the direction `strafe`
// degrees off its facing. That is the vector intent ADR-545 introduced and nothing produced
// (ADR-615), because a strafe cannot be expressed as a speed along a yaw. It publishes that intent,
// so the motion request carries the strafe, and keeps `speed`/`yaw` in step for the gait and
// everything else that reads the polar pair. The script's clock is the timeline (time since the
// body was reset), so a scrub replays it exactly.
// ADR-700: a behaviour is checkpointed by being copyable, and `CheckpointedBehavior` is how every
// behaviour in this file says so. §65 added this one on a branch cut before that hook existed, so
// the merge would not compile until it opted in -- which is the guard working: a behaviour whose
// state a checkpoint would silently drop fails the build instead.
class MotionScript final : public CheckpointedBehavior<MotionScript> {
public:
    explicit MotionScript(const nlohmann::json* s) {
        if (s != nullptr) {
            segments_ = scriptSegments(*s, loop_);
        }
        runSpeed_ = readFloat(s, "runSpeed", 4.0f);
    }
    [[nodiscard]] std::string_view kind() const override { return "motionScript"; }
    // The script is authored data, not a set of live knobs, so it registers none.
    void registerParameters(params::ParameterSet&, const std::string&) override {}
    void collectParameterPaths(std::vector<std::string>&) const override {}
    void reset(Rng&) override {
        facing_ = 0.0f;
        started_ = false;
    }
    void update(const BehaviorContext& ctx, EntityState& state, MotionOffset&) override {
        if (segments_.empty()) {
            return;
        }
        if (!started_) {
            facing_ = state.yaw;
            started_ = true;
        }
        if (ctx.gait != nullptr && ctx.gait->firstStep) {
            walk(ctx, state);
            return;
        }
        double total = 0.0;
        for (const ScriptSegment& g : segments_) {
            total += g.seconds;
        }
        // **On the timeline, from zero**, not from the first update this body happened to get: a
        // play's first update is at 0 and a seek's replay begins a step later, and a script timed
        // from its own first update ran a frame behind on every scrub (5 cm at a walk).
        double t = ctx.time;
        if (loop_ && total > 0.0) {
            t = std::fmod(t, total);
        }
        const ScriptSegment* seg = &segments_.back();
        double at = 0.0;
        for (const ScriptSegment& g : segments_) {
            if (t < at + g.seconds) {
                seg = &g;
                break;
            }
            at += g.seconds;
        }
        const bool finished = !loop_ && t >= total;
        const float speed = finished ? 0.0f : seg->speed;
        const float turn = finished ? 0.0f : seg->turn;
        const float strafe = finished ? 0.0f : seg->strafe;
        const auto dt = static_cast<float>(ctx.dt);
        facing_ += turn * dt;
        go(ctx, state, speed, turn, strafe, dt);
    }

private:
    // ADR-3253: the same script with a walk that gains its speed. The path is the one written: a turn is made with the
    // distance, so the body is where the script puts it at the end of every segment.
    void walk(const BehaviorContext& ctx, EntityState& state) {
        if (legs_.empty()) {
            legs_ = scriptLegs(segments_, loop_, *ctx.gait);
        }
        const double total = legs_.back().start + legs_.back().seconds;
        const auto legAt = [&](double t) {
            std::size_t i = 0;
            while (i + 1 < legs_.size() && t >= legs_[i + 1].start) {
                ++i;
            }
            return i;
        };
        const auto wrap = [&](double t) { return loop_ && total > 0.0 ? std::fmod(t, total) : t; };
        const double now = wrap(ctx.time);
        const double before = wrap(std::max(ctx.time - ctx.dt, 0.0));
        const std::size_t to = legAt(now);
        // What was gone, and turned, since the step before: over a segment's end when it lies between the two.
        std::size_t i = legAt(before);
        double from = before - legs_[i].start;
        for (std::size_t n = 0; n <= legs_.size(); ++n) {
            const ScriptLeg& leg = legs_[i];
            const ScriptSegment& seg = segments_[i];
            const bool last = i == to && (n > 0 || now >= before); // round the end of a loop, it is the second time here
            const double until = last ? now - leg.start : leg.seconds;
            const auto metres = static_cast<float>(leg.distance(until) - leg.distance(from));
            const double seconds = std::max(std::min(until, leg.seconds) - from, 0.0);
            // A segment that walks turns as far in all as it was written to.
            const float turned = std::abs(seg.speed) > 0.05f ? seg.turn * metres / seg.speed
                                                             : seg.turn * static_cast<float>(seconds);
            facing_ += turned;
            const float yaw = facing_ + seg.strafe;
            state.travel.x += std::sin(yaw) * metres;
            state.travel.z += std::cos(yaw) * metres;
            if (last) {
                break;
            }
            i = (i + 1) % legs_.size();
            from = 0.0;
        }
        const bool finished = !loop_ && now >= total;
        const ScriptSegment& seg = segments_[to];
        const float speed = finished ? 0.0f : legs_[to].speed(now - legs_[to].start);
        const float turn = finished ? 0.0f : std::abs(seg.speed) > 0.05f ? seg.turn * speed / seg.speed : seg.turn;
        go(ctx, state, speed, turn, finished ? 0.0f : seg.strafe, 0.0f); // it has gone already
    }

    void go(const BehaviorContext& ctx, EntityState& state, float speed, float turn, float strafe, float dt) {
        const float travelYaw = facing_ + strafe;
        const glm::vec2 direction(std::sin(travelYaw), std::cos(travelYaw));
        state.travel.x += direction.x * speed * dt;
        state.travel.z += direction.y * speed * dt;
        state.yaw = facing_;
        state.speed = speed;
        state.turnRate = turn;
        state.activity = speed > runSpeed_ * 0.75f ? Activity::Run
                         : speed > 0.05f          ? Activity::Walk
                         : std::abs(turn) > 0.3f  ? Activity::Turn
                                                  : Activity::Idle;
        state.intent.valid = true;
        state.intent.desiredVelocity = glm::vec3(direction.x, 0.0f, direction.y) * speed;
        state.intent.facing = glm::vec3(std::sin(facing_), 0.0f, std::cos(facing_));
        state.intent.hasFacing = true;
        if (ctx.nav != nullptr && ctx.nav->valid()) {
            const glm::vec3 p = state.position();
            state.travel.y = ctx.nav->groundHeight(glm::vec2(p.x, p.z)) - state.anchor.y;
        }
    }

    std::vector<ScriptSegment> segments_;
    std::vector<ScriptLeg> legs_; // of the segments, on a character that gains its speed; from the authored data alone
    bool loop_ = false;
    float runSpeed_ = 4.0f;
    float facing_ = 0.0f;
    bool started_ = false;
};

std::unique_ptr<IBehavior> makeBehavior(std::string_view kind, const nlohmann::json* settings) {
    if (kind == "hover") {
        return std::make_unique<Hover>(settings);
    }
    if (kind == "drift") {
        return std::make_unique<Drift>(settings);
    }
    if (kind == "bank") {
        return std::make_unique<Bank>(settings);
    }
    if (kind == "spin") {
        return std::make_unique<Spin>(settings);
    }
    if (kind == "wander") {
        return std::make_unique<Wander>(settings);
    }
    if (kind == "explore") {
        return std::make_unique<Explore>(settings);
    }
    if (kind == "hop") {
        return std::make_unique<Hop>(settings); // ADR-1958
    }
    if (kind == "ball") {
        return std::make_unique<Ball>(settings); // ADR-2007
    }
    if (kind == "ground") {
        return std::make_unique<Ground>(settings);
    }
    if (kind == "lookAt") {
        return std::make_unique<LookAt>(settings);
    }
    if (kind == "interest") {
        return std::make_unique<Interest>(settings);
    }
    if (kind == "orbit") {
        return std::make_unique<Orbit>(settings);
    }
    if (kind == "liveliness") {
        return std::make_unique<Liveliness>(settings);
    }
    if (kind == "decide") {
        return std::make_unique<Decide>(settings);
    }
    if (kind == "motionScript") {
        return std::make_unique<MotionScript>(settings);
    }
    return nullptr;
}

const char* activityName(Activity activity) {
    switch (activity) {
    case Activity::Idle: return "idle";
    case Activity::Walk: return "walk";
    case Activity::Run: return "run";
    case Activity::Turn: return "turn";
    case Activity::Observe: return "observe";
    case Activity::React: return "react";
    case Activity::Jump: return "jump";
    case Activity::Fall: return "fall";
    case Activity::Land: return "land";
    }
    return "idle";
}

bool activityFromName(std::string_view name, Activity& out) {
    constexpr Activity kAll[] = {Activity::Idle,  Activity::Walk,    Activity::Run,
                                 Activity::Turn,  Activity::Observe, Activity::React,
                                 Activity::Jump,  Activity::Fall,    Activity::Land};
    for (const Activity a : kAll) {
        if (name == activityName(a)) {
            out = a;
            return true;
        }
    }
    return false;
}

} // namespace avgen::entity
