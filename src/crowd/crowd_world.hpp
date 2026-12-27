#pragma once

// ADR-2223: a navigated crowd -- a lean, fixed-step population, not an `Entity` per agent.
//
// Why not entities. An `explore` character costs about 89 us a step and "exceeds the whole frame
// somewhere around 180" (docs/character-ai-research.md E.1); a crowd agent has to cost a few. So an
// agent here is a row in a set of arrays (SoA) with exactly what walking somewhere needs: a place,
// a velocity, a goal, a corridor, a gait and a clip phase. Perception, decision and behaviours stay
// with the characters that need them. The animation is the existing one: the gait (`entity::Gait`)
// picks the state and the rate from the speed, and the composition pushes it to the rig.
//
// **Determinism (ADR-2225).** The state at timeline second t is the state after `floor(t * 60)`
// steps of a fixed 1/60 step, a pure function of (t, the crowd block, the navigation surface):
//   * every step is Jacobi -- each agent reads only the previous step -- with neighbours in a fixed
//     (distance, index) order, so any thread count gives the same bits;
//   * all amortisation is counted, never timed: `pathsPerStep` queries a step, in agent order from a
//     cursor that is itself state;
//   * all randomness is a hash of (group seed, schedule entry, member), never a stream.
// So a play, a seek and a range render are the same simulation; `advanceTo` only decides how much of
// it to run. Seeks restore the nearest checkpoint at or before the target (taken every second of
// film, as ADR-700 does for entities) and replay forward. The drawn pose between two grid instants
// is extrapolated from the earlier one and never fed back.
//
// The simulation never reads the view mode (115 rule: Draft never changes simulation).
#include "core/chunked_list.hpp"
#include "crowd/crowd_desc.hpp"
#include "crowd/orca.hpp"
#include "entity/gait.hpp"
#include "entity/locomotion.hpp"
#include "nav/nav_surface.hpp"

#include "core/replay_control.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace avgen::crowd {

inline constexpr int kStepsPerSecond = 60;

enum class AgentMode : std::uint8_t {
    Idle,        // standing where it is: no command yet, or held
    Departing,   // commanded, waiting out its seeded stagger
    Moving,      // walking its corridor
    Arrived,     // at its slot (Goto), standing
    Dwelling,    // at a wander point, waiting to pick the next
    Unreachable, // its goal could not be routed to; standing, reported
};
[[nodiscard]] const char* agentModeName(AgentMode mode);

struct AgentInit {
    std::string node;
    int group = 0;
    glm::vec2 position{0.0f}; // XZ
    float y = 1e6f;           // the authored height: which layer a multi-level surface starts the agent on
    float yaw = 0.0f;         // radians about +Y, forward = (sin, cos)
};

// One of the crowd put a foot down (ADR-3239).
struct Footfall {
    double at = 0.0;
    glm::vec3 point{0.0f};
    float yaw = 0.0f; // the way its owner faced
    float intensity = 0.0f; // 0..1, as a contact's
    float size = 0.0f; // metres its owner is tall
    std::uint32_t agent = 0;
    std::uint16_t surface = 0; // into whatever names surfaces for the one who notes these
    bool water = false;
    bool prints = false; // all of the foot was down, and left:
    glm::vec3 print{0.0f}; // where its middle was
    float toes = 0.0f;     // the way it points, as `yaw`
    glm::vec2 sole{0.0f};  // metres: its length and width; zero when unknown
    [[nodiscard]] bool operator==(const Footfall&) const = default;
};
using Footfalls = core::ChunkedList<Footfall>;

// Everything that changes. A checkpoint is a copy of this and nothing else.
struct CrowdState {
    std::int64_t step = 0;
    std::vector<glm::vec2> pos, vel, goal, face, anchor; // anchor: where a mover was at anchorStep
    std::vector<float> y, yaw, cruise, slowFor;
    std::vector<AgentMode> mode;
    std::vector<std::uint8_t> hasFace, needPath;
    std::vector<std::int64_t> departAt, dwellUntil, anchorStep;
    std::vector<std::int32_t> command; // the schedule entry driving each agent, -1 none
    std::vector<std::uint32_t> wanderCount;
    std::vector<std::vector<glm::vec2>> path;
    std::vector<std::uint16_t> cursor;
    std::vector<nav::NavStatus> pathStatus;
    std::vector<entity::Gait> gait;
    std::vector<entity::Activity> activity;
    std::vector<std::int64_t> activityStep;
    std::vector<double> clipPhase; // clip seconds of the current activity's clip at this step
    std::vector<float> clipRate;
    // ADR-2224: the portals' controllers, and which portal holds each agent (-1: none).
    std::vector<std::int8_t> portalActive;       // +1 / -1: the travel direction across the portal's normal admitted; 0 none yet
    std::vector<std::int64_t> portalSliceStart;  // step the current direction was admitted at
    std::vector<std::uint32_t> portalSwitches;
    std::vector<std::int16_t> heldAt;
    // ADR-2225 formations, one per group (index = group): the schedule entry shaping it (-1: none), its anchor --
    // a virtual leader that walks the anchor path -- and whether the anchor has reached the destination.
    std::vector<std::int32_t> formEntry;
    std::vector<glm::vec2> formAnchor, formHeading, formVel;
    std::vector<std::vector<glm::vec2>> formPath;
    std::vector<std::uint16_t> formCursor;
    std::vector<std::uint8_t> formDone;
    std::vector<std::int16_t> formSlot; // per agent: its slot in its group's formation (-1: none)
    std::size_t scheduleCursor = 0;
    std::size_t pathCursor = 0;
    std::uint64_t replans = 0;
    Footfalls feet; // the last minute's and a little more, when somebody asked for them
};

// What the composition draws for one agent at a timeline second.
struct AgentPose {
    glm::vec3 position{0.0f};
    float yaw = 0.0f;
    entity::Activity activity = entity::Activity::Idle;
    const std::string* clip = nullptr; // the group's clip for the activity; null when none
    double clipOrigin = 0.0;           // timeline second at which the clip's second 0 falls
    float clipRate = 1.0f;
    double activityStart = 0.0;        // when the activity began (the cross-fade's start)
};

// ADR-2225 amendment (B3b part 2): what a group's parameters say at a step. The crowd is a function of these like it is of
// the block, so each is a pure function of the step: the engine samples them on the 1/60 grid (base, timeline tracks and,
// from the recorder, routes), never from the frame being drawn.
struct GroupInput {
    float speedScale = 1.0f; // multiplies the group's cruise speeds; 0.5..1.5, snapped to kSpeedScaleQuantum
    float gather = 0.0f;     // 0..1: how far a goal the schedule gives moves toward the command's destination (0: not at all)
    float density = 1.0f;    // 0.5..2: scales the spacing of slots in a destination area and of a formation's slots
};
inline constexpr float kDensityMin = 0.5f;
inline constexpr float kDensityMax = 2.0f;
[[nodiscard]] float clampGather(float gather);
[[nodiscard]] float clampDensity(float density);
inline constexpr float kSpeedScaleMin = 0.5f;
inline constexpr float kSpeedScaleMax = 1.5f;
inline constexpr float kSpeedScaleQuantum = 0.05f; // 21 levels, 1.0 among them: the walking rate takes few values (ADR-2116 sharing)
[[nodiscard]] float quantiseSpeedScale(float scale);

struct StepStats {
    double microseconds = 0.0; // thread CPU of the last step
    std::uint32_t pathQueries = 0;
    std::uint32_t pathExpansions = 0;
};

class CrowdWorld {
public:
    CrowdWorld() = default;

    // Replaces everything. `surface` is borrowed and must outlive the world (null: agents stand).
    void configure(CrowdDesc desc, std::vector<AgentInit> agents, const nav::INavSurface* surface);
    void clear();

    [[nodiscard]] bool empty() const { return agents_.empty(); }
    [[nodiscard]] std::size_t size() const { return agents_.size(); }
    [[nodiscard]] const CrowdDesc& desc() const { return desc_; }
    [[nodiscard]] const std::vector<AgentInit>& agents() const { return agents_; }
    [[nodiscard]] const CrowdState& state() const { return state_; }
    [[nodiscard]] std::int64_t step() const { return state_.step; }

    // Runs the simulation to the last 1/60 instant at or before `seconds`: forward from where it is,
    // or from the nearest checkpoint at or before the target. Returns the steps it ran.
    std::int64_t advanceTo(double seconds);
    // The same, to an exact step.
    std::int64_t advanceToStep(std::int64_t step);

    // The drawn pose of agent `i` at `seconds` (>= the current step's instant; extrapolated from it).
    [[nodiscard]] AgentPose pose(std::size_t i, double seconds) const;

    // A hash of every agent's state, bit for bit: the determinism tests compare these.
    [[nodiscard]] std::uint64_t stateHash() const;
    // What the checkpoints were taken under: the block, the agents, the surface.
    [[nodiscard]] std::uint64_t inputKey() const { return inputKey_; }

    // The group inputs (`fn(group, step)`). `key` says what they are a function of: a different key drops the
    // checkpoints and starts again from step 0, because states taken under other inputs are not the states these
    // inputs would give. Null (the default): every input at its neutral value.
    using InputFn = std::function<GroupInput(int group, std::int64_t step)>;
    void setInputs(InputFn fn, std::uint64_t key);
    [[nodiscard]] std::uint64_t inputsKey() const { return inputsKey_; }

    // Notes the footfalls of the step just taken (ADR-3239). Like the inputs, `key` says what it is a function of: another
    // key starts the crowd again from step 0. Null (the default): nobody asks, and nothing is kept.
    using FeetFn = std::function<void(const CrowdWorld&, Footfalls& out)>;
    void setFeet(FeetFn fn, std::uint64_t key);
    [[nodiscard]] std::uint64_t feetKey() const { return feetKey_; }
    [[nodiscard]] const FeetFn& feet() const { return feetFn_; }

    [[nodiscard]] const StepStats& lastStep() const { return lastStep_; }
    [[nodiscard]] std::size_t checkpointCount() const { return checkpoints_.size(); }
    [[nodiscard]] std::size_t checkpointBytes() const;
    // Test control: whether checkpoints are taken and used (off: every backward seek replays from 0).
    void setCheckpoints(bool on) { checkpointsOn_ = on; }
    // ADR-3352: the most a move of the clock may run, for a preview: a target further on than that starts the crowd from
    // its first state `seconds` before the target. 0 (the default): every step from 0, which is what a render draws.
    void setReplayWindow(double seconds) { replayWindow_ = seconds > 0.0 ? seconds : 0.0; }
    // Asked at every step: it can stop or hold the crowd where it is. Null: it runs to its target.
    void setReplayControl(core::ReplayControl* control) { replayControl_ = control; }
    void setThreads(int threads) { threads_ = threads < 1 ? 1 : threads; }

    // Static walls as the avoidance sees them (segments), for the debug view.
    [[nodiscard]] const std::vector<OrcaSegment>& walls() const { return walls_; }

private:
    void reset();
    void stepOnce();
    void applySchedule(std::int64_t k);
    void assignCommand(std::size_t scheduleIndex, std::int64_t k);
    void servePaths();
    void updatePortals(std::int64_t k);
    void updateFormations();
    void assignFormation(std::size_t entryIndex, std::size_t gi, std::int64_t k);

public:
    // ADR-2225: where slot `j` of `count` stands for a formation entry, anchored at `anchor` facing `heading`.
    [[nodiscard]] static glm::vec2 formationSlot(const ScheduleEntry& e, std::size_t j, std::size_t count,
                                                 glm::vec2 anchor, glm::vec2 heading, float spacingScale = 1.0f);

private:
    [[nodiscard]] glm::vec2 clearOfStatics(glm::vec2 p, float body, float layerY = nav::kNoLayer) const;
    // ADR-2540: the layer hint agent i's surface questions carry: its own height while its command names a layer,
    // else none (the surface's default, which is what every scene without a `layer` has always asked).
    [[nodiscard]] float layerOf(std::size_t i) const;
    [[nodiscard]] glm::vec2 preferredVelocity(std::size_t i);
    void recordCheckpoint();
    [[nodiscard]] float cruiseOf(std::size_t i) const;
    [[nodiscard]] glm::vec2 shapedGoal(const ScheduleEntry& e, std::size_t gi, glm::vec2 goal) const;

    CrowdDesc desc_;
    std::vector<AgentInit> agents_;
    std::vector<std::vector<std::size_t>> members_; // per group, agent indices in scene order
    std::vector<std::int64_t> scheduleStep_;         // per entry, the step it applies on
    const nav::INavSurface* surface_ = nullptr;
    std::vector<OrcaSegment> walls_;
    CrowdState state_;
    std::map<std::int64_t, CrowdState> checkpoints_;
    std::uint64_t inputKey_ = 0;
    InputFn inputFn_;
    std::uint64_t inputsKey_ = 0;
    FeetFn feetFn_;
    std::uint64_t feetKey_ = 0;
    std::vector<float> gather_, density_; // per group, this step's (clamped); transient like speedScale_
    std::vector<float> speedScale_; // per group, this step's (quantised) scale; transient, derived from the step
    bool checkpointsOn_ = true;
    double replayWindow_ = 0.0;
    core::ReplayControl* replayControl_ = nullptr;
    int threads_ = 1;
    StepStats lastStep_;
};

} // namespace avgen::crowd
