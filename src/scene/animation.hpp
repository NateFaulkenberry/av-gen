#pragma once

// Skeletal animation (ADR-086): clips, clip sampling, a cross-fading state machine, and the
// SkinnedRig that carries all of it into a Scene.
//
// Determinism. Every time in this header is an absolute second on the engine's timeline
// (core/time.hpp), never an accumulated delta and never a frame count. The player stores *when* a
// state was entered, not how long it has been running, so the pose is a pure function of
//
//     (states, the times they were entered, the blend in flight, now)
//
// and a frame rendered live at a wobbling frame rate is byte-identical to the same frame rendered
// offline at a fixed one. The only thing that mutates the player is an outside decision -- play(),
// restart(), setSpeed() -- and each of those takes the timeline second it happened at.
//
// The seam: whatever drives a character (a behaviour, a timeline cue, a person clicking) calls
// `play(state, now)`; everything below that is arithmetic.

#include "core/time.hpp"
#include "scene/clip_semantics.hpp"
#include "scene/first_step_memory.hpp"
#include "scene/motion_analysis.hpp"
#include "scene/pose_layers.hpp"
#include "scene/root_motion.hpp"
#include "scene/skeleton.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::scene {

struct Scene;

enum class AnimationPath : std::uint8_t { Translation, Rotation, Scale };
// glTF 2.0's three sampler interpolations. CubicSpline keyframes carry three values each --
// in-tangent, value, out-tangent -- which is why `values` is three times `times` for that mode.
enum class Interpolation : std::uint8_t { Linear, Step, CubicSpline };

[[nodiscard]] const char* animationPathName(AnimationPath path);
[[nodiscard]] const char* interpolationName(Interpolation interpolation);

struct AnimationChannel {
    std::uint32_t joint = 0; // index into Skeleton::joints
    AnimationPath path = AnimationPath::Translation;
    Interpolation interpolation = Interpolation::Linear;
    std::vector<float> times;      // ascending, seconds
    std::vector<glm::vec4> values; // translation/scale in xyz; rotation as a quaternion in xyzw
    [[nodiscard]] bool valid() const;
    [[nodiscard]] std::size_t keyCount() const { return times.size(); }
    [[nodiscard]] bool operator==(const AnimationChannel&) const = default;
};

// A glTF `weights` channel: `count` morph weights, from `first` in Pose::weights, keyed together (one mesh's targets).
// `values` holds `count` floats per key; for CubicSpline, three runs of `count` per key: in-tangents, values,
// out-tangents, as glTF lays them out.
struct MorphChannel {
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    Interpolation interpolation = Interpolation::Linear;
    std::vector<float> times;  // ascending, seconds
    std::vector<float> values;
    [[nodiscard]] bool valid() const;
    [[nodiscard]] bool operator==(const MorphChannel&) const = default;
};

struct AnimationClip {
    std::string name;
    // The range the keys actually cover. `start` is the *first* key time across every channel and
    // is not always zero: Blender's glTF exporter writes the frame range it was given, and a take
    // authored on frames 1..32 arrives as keys at 1/30 s .. 32/30 s. Assuming the range began at
    // zero cost every clip in the alien pack 1/30 s of held first pose at the top of every loop --
    // motion no animator authored, and a cycle 3.2% longer than the one in the file. The Mixamo
    // character this engine was built against starts at 0, which is why it was never noticed.
    //
    // `length()` is the playable span and the loop period; `duration` remains the last key time so
    // a clip whose keys start at zero is byte-for-byte what it always was.
    float start = 0.0f;
    float duration = 0.0f; // the last key time across every channel
    std::vector<AnimationChannel> channels;
    std::vector<MorphChannel> morph; // the clip's morph weights (glTF `weights` channels); empty on most clips
    [[nodiscard]] float length() const { return duration > start ? duration - start : 0.0f; }
    [[nodiscard]] bool valid() const;
    [[nodiscard]] bool operator==(const AnimationClip&) const = default;
};

// `time` folded into [0, duration). Zero-length clips return 0.
[[nodiscard]] float wrapTime(float time, float duration);

// Samples every channel of `clip` at `time` into `pose` (its morph channels into `pose.weights`). Channels the clip
// does not carry leave
// `pose` untouched, so a caller seeds it with the rest pose once and re-samples in place -- which
// is what makes a clip that animates fifty of a rig's sixty joints leave the other ten alone
// instead of collapsing them to the origin.
//
// `time` is clamped to [start, duration]; wrap it yourself for a looping clip. Channels shorter
// than two keys hold their single value.
void sampleClip(const AnimationClip& clip, float time, Pose& pose);

// Index of the clip called `name` in `clips`, or -1. Exporters routinely prefix a clip with the rig
// it came off ("Alien_Low_Green|Walk"), so the part after the last '|' matches too -- an exact match
// first, across every clip, before any short name is considered. One copy of that rule, because
// `SkinnedRig::findClip` and the layer stack both have to obey it and two copies drift.
[[nodiscard]] int findClip(const std::vector<AnimationClip>& clips, std::string_view name);
// Drop every channel whose value never leaves the joint's rest transform: sampling the clip gives
// the same pose without it. **Needed by anything that writes a clip for every joint** (§21's
// augmentation, the positional retarget), because the travel joint is found as the lowest-indexed
// joint with a translation channel (ADR-337). A clip that keys an unmoving armature root first makes
// that root the travel joint, and then the database reads a walk as standing still.
void pruneRestChannels(AnimationClip& clip, const Skeleton& skeleton, float tolerance = 1e-6f);


// ---- the state machine -------------------------------------------------------------------------
//
// Deliberately small. Named states over clips, and how long it takes to get from one to another.
// It holds no conditions, no parameters and no graph: what a character *should* be doing is a
// behaviour's decision, and a system that tried to own both would be in the way of the first
// character that wanted to decide differently.

struct AnimationState {
    std::string name;
    std::uint32_t clip = 0; // index into SkinnedRig::clips
    float speed = 1.0f;     // clip seconds per timeline second
    bool loop = true;
    float blendIn = 0.2f;   // default cross-fade, in seconds, when something enters this state
    // ---- phase matching (ADR-547) ---------------------------------------------------------------
    // Enter this state at the phase the outgoing state was at, rather than at its clip's frame
    // zero. `play()` has always set the new clip's clock to `now`, so a walk at 73% of its cycle
    // cross-faded into a run at 0% and whether the feet agreed was luck.
    //
    // Off by default: it changes which frame a state starts on, and every scene that authored a
    // transition around the old behaviour must keep getting it.
    bool matchPhase = false;
};

struct AnimationTransition {
    std::string from;   // "" = from any state
    std::string to;
    float blend = 0.2f; // seconds
};

class AnimationPlayer {
public:
    // ---- authoring ----
    void addState(AnimationState state);
    void addTransition(AnimationTransition transition);
    // Turn phase matching on or off for every state at once. Per-state is the authored granularity
    // (`AnimationState::matchPhase`); this is what a node-level scene key reaches.
    void setMatchPhase(bool on) {
        for (AnimationState& state : states_) {
            state.matchPhase = on;
        }
    }
    void clear();

    // ---- the clock: everything this player remembers (ADR-3230) ------------------------------
    // Which state is playing, since when and at what rate, and the same for the one it is fading out
    // of. It is history -- a play arrives at it by being asked, one frame after another -- so a seek
    // replays the asking and a simulation checkpoint carries this.
    struct Playing {
        int state = -1;
        double start = 0.0; // timeline second this state was entered
        float speed = 1.0f;
        // ADR-987: the clip seconds a play at speed 0 holds -- where `setSpeed(0)` found it. A clock
        // stored as (start, speed) cannot stand still anywhere but its first frame, and that is where
        // every stop of a body whose idle freezes its walk used to put its legs. 0 on any other play.
        double held = 0.0;
        // ADR-821: this play's looping, when the request said (a sequencer cue with `playback`);
        // -1 means the state's own `loop`. Per play, not per state, so one clip can be a loop for a
        // behaviour and a one-shot for a cue on the same rig.
        std::int8_t loop = -1;
    };
    struct Clock {
        Playing current;
        Playing previous;
        double blendStart = 0.0;
        float blendDuration = 0.0f;
    };
    [[nodiscard]] Clock clock() const { return {current_, previous_, blendStart_, blendDuration_}; }
    void setClock(const Clock& clock);
    // The clock a player has before anything has asked it for a state: the first state, from second 0.
    void resetClock();

    [[nodiscard]] const std::vector<AnimationState>& states() const { return states_; }
    [[nodiscard]] const std::vector<AnimationTransition>& transitions() const { return transitions_; }
    [[nodiscard]] const AnimationState* findState(std::string_view name) const;
    [[nodiscard]] int stateIndex(std::string_view name) const;
    // How long a change from `from` to `to` takes: the first transition that matches (an exact
    // `from`, then a wildcard one), else the target state's own blendIn.
    [[nodiscard]] float blendTimeFor(std::string_view from, std::string_view to) const;

    // ---- phase matching and inertialization (ADR-547) --------------------------------------
    //
    // What `play` needs in order to align phases: the clips, and a phase track per clip. Passed in
    // rather than held, because the player is copied with its rig (ADR-086) and a pointer held
    // across that copy is a pointer into whichever rig was copied from.
    struct PhaseMatch {
        const std::vector<AnimationClip>* clips = nullptr;
        const std::vector<PhaseTrack>* phases = nullptr; // parallel to `clips`; empty entries are fine
        [[nodiscard]] bool usable() const { return clips != nullptr && phases != nullptr; }
    };

    // Seconds for the inertialized transition's offset to halve. **Zero means cross-fade**, which
    // is what every existing scene gets and what keeps them bit-identical.
    //
    // Inertialization evaluates only the INCOMING clip and decays the pose difference captured at
    // the transition, instead of evaluating both clips and blending. The cost is therefore fixed
    // rather than doubling for the length of a transition, and -- the part that matters here --
    // the offset is **recomputed from the clips** rather than stored, so it is a pure function of
    // (states, entry times, now) exactly as the rest of this class is.
    float inertializeHalflife = 0.0f;

    // ---- driving: the four calls a behaviour makes ----
    // Enters `name` at timeline second `now`, cross-fading from whatever is playing over the
    // transition's blend time. Asking for the state already current is a no-op -- the clip is *not*
    // restarted -- so a behaviour may call this unconditionally every frame. Returns false when
    // there is no state by that name, and changes nothing.
    bool play(std::string_view name, double now);
    // As above with an explicit cross-fade; 0 snaps.
    bool play(std::string_view name, double now, float blendSeconds);
    // As above, aligning the incoming clip's phase to the outgoing one's when the target state asks
    // for it and both clips have a phase track. Falls back to the plain `play` -- frame zero --
    // when either is missing, which is the honest answer for a clip nobody analysed.
    bool play(std::string_view name, double now, float blendSeconds, const PhaseMatch& match);
    // Restarts the current state's clock at `now` (a one-shot played again).
    void restart(double now);
    // ADR-821: whether the current play loops -- `std::nullopt` for the state's own default. Holds
    // until the next state change; `play()` of a different state starts from the default again.
    void setLooping(std::optional<bool> loop);
    [[nodiscard]] bool currentLooping() const { return looping(current_); }
    // Changes the current state's rate without a jump: the clock is rebased so the local clip time
    // is continuous across the change. A rate of 0 holds the clip where it is (ADR-987), and the next
    // non-zero rate carries on from there.
    void setSpeed(float speed, double now);

    // ---- reading: pure functions of (the above, now) ----
    [[nodiscard]] bool active() const { return current_.state >= 0; }
    [[nodiscard]] std::string_view currentState() const;
    // Index of the state being played, or -1. The name is what a person asks with; an index is
    // what a clip lookup needs, and resolving the name back through `stateIndex` every frame is a
    // string compare per state for an answer the player already has.
    [[nodiscard]] int currentStateIndex() const { return current_.state; }
    // The timeline second the current state was entered at. Not "how long it has been running":
    // this player stores *when*, which is what makes a scrubbed frame reproduce (ADR-086). Root
    // motion reads it to tell "the same clip, later" from "the clip was restarted", which are the
    // same clip index and must not be the same displacement.
    [[nodiscard]] double currentStart() const { return current_.start; }
    // Clip seconds per timeline second of the current play (ADR-828's clip readout).
    [[nodiscard]] float currentSpeed() const { return current_.speed; }
    // The state being faded out, or "" when the player has settled.
    [[nodiscard]] std::string_view fadingState() const;
    // 0 at the instant of the change, 1 once the cross-fade is over.
    [[nodiscard]] float blendWeight(double now) const;
    [[nodiscard]] bool blending(double now) const { return blendWeight(now) < 1.0f; }
    // Local clip seconds of the current state, wrapped when it loops and clamped when it does not.
    [[nodiscard]] float stateTime(double now) const;
    [[nodiscard]] float stateTime(const std::vector<AnimationClip>& clips, double now) const;
    // True once a non-looping state has run past the end of its clip.
    [[nodiscard]] bool finished(const std::vector<AnimationClip>& clips, double now) const;

    // Writes the pose at `now` into `pose`: the rest pose, then the current state's clip, then --
    // while a cross-fade is in flight -- the outgoing state's clip blended underneath it. `scratch`
    // holds the outgoing pose between calls so a settled player allocates nothing.
    void evaluate(const std::vector<AnimationClip>& clips, const Skeleton& skeleton, double now, Pose& pose,
                  Pose& scratch) const;

    // Unwrapped clip seconds of a play at `now`: its held second at speed 0, else the clock.
    [[nodiscard]] static double elapsed(const Playing& playing, double now);

private:
    [[nodiscard]] bool looping(const Playing& playing) const;
    [[nodiscard]] float localTime(const Playing& playing, const std::vector<AnimationClip>& clips,
                                  double now) const;
    // The pose offset an inertialized transition decays away: what the outgoing state was doing at
    // the transition instant, minus what the incoming state was doing at the same instant.
    // Recomputed rather than remembered -- see `inertializeHalflife`.
    void transitionOffset(const std::vector<AnimationClip>& clips, const Skeleton& skeleton, Pose& outgoing,
                          Pose& incoming) const;
    void sampleInto(const Playing& playing, const std::vector<AnimationClip>& clips, const Skeleton& skeleton,
                    double now, Pose& pose) const;

    std::vector<AnimationState> states_;
    std::vector<AnimationTransition> transitions_;
    Playing current_;
    Playing previous_;
    // Scratch for the inertialized path's second sample. `mutable` because `evaluate` is const and
    // this is a buffer rather than a decision -- the same reason `SkinnedRig::rootMotionScratch` is.
    mutable Pose inertScratch_;
    double blendStart_ = 0.0;
    float blendDuration_ = 0.0f;
};

// ---- a rig in a scene ---------------------------------------------------------------------------

// RigId / kInvalidRig live in scene_types.hpp, beside the Entity that names one.

// ADR-3066: a rig's clips, shared by every copy of the rig until one of them changes its own. A rig is copied per
// node instance (ADR-086) and its clips are not edited after load, so a scene with forty characters on one file held
// forty copies of the same keyframes and paid for every one of them on open. Reading is the vector's const interface
// (or the vector itself, by conversion); a change goes through `mutate()` or one of the named mutators, which copy the
// clips first when another rig still shares them. A copy is therefore never visible to the rig it was copied from.
class ClipList {
public:
    using value_type = AnimationClip;
    using const_iterator = std::vector<AnimationClip>::const_iterator;
    using size_type = std::size_t;

    ClipList() = default;
    ClipList(std::vector<AnimationClip> clips) // NOLINT(google-explicit-constructor): a vector is a clip list
        : clips_(std::make_shared<std::vector<AnimationClip>>(std::move(clips))) {}
    ClipList(std::initializer_list<AnimationClip> clips) : ClipList(std::vector<AnimationClip>(clips)) {}
    ClipList& operator=(std::vector<AnimationClip> clips) {
        clips_ = std::make_shared<std::vector<AnimationClip>>(std::move(clips));
        return *this;
    }

    [[nodiscard]] const std::vector<AnimationClip>& get() const { return clips_ ? *clips_ : empty_(); }
    operator const std::vector<AnimationClip>&() const { return get(); } // NOLINT(google-explicit-constructor)

    [[nodiscard]] size_type size() const { return get().size(); }
    [[nodiscard]] bool empty() const { return get().empty(); }
    [[nodiscard]] const_iterator begin() const { return get().begin(); }
    [[nodiscard]] const_iterator end() const { return get().end(); }
    [[nodiscard]] const_iterator cbegin() const { return get().cbegin(); }
    [[nodiscard]] const_iterator cend() const { return get().cend(); }
    [[nodiscard]] const AnimationClip& operator[](size_type i) const { return get()[i]; }
    [[nodiscard]] const AnimationClip& at(size_type i) const { return get().at(i); }
    [[nodiscard]] const AnimationClip& front() const { return get().front(); }
    [[nodiscard]] const AnimationClip& back() const { return get().back(); }
    [[nodiscard]] const AnimationClip* data() const { return get().data(); }

    // This rig's own clips, copied first if another rig shares them.
    [[nodiscard]] std::vector<AnimationClip>& mutate() {
        if (!clips_) {
            clips_ = std::make_shared<std::vector<AnimationClip>>();
        } else if (clips_.use_count() > 1) {
            clips_ = std::make_shared<std::vector<AnimationClip>>(*clips_);
        }
        return *clips_;
    }
    void push_back(AnimationClip clip) { mutate().push_back(std::move(clip)); }
    template <typename... Args>
    AnimationClip& emplace_back(Args&&... args) {
        return mutate().emplace_back(std::forward<Args>(args)...);
    }
    void clear() { clips_.reset(); }
    void reserve(size_type n) { mutate().reserve(n); }

    // Whether two lists hold the very same clips (not equal ones): what sharing promises, and what a test checks.
    [[nodiscard]] bool sharesWith(const ClipList& other) const { return clips_ && clips_ == other.clips_; }

private:
    static const std::vector<AnimationClip>& empty_() {
        static const std::vector<AnimationClip> none;
        return none;
    }
    std::shared_ptr<std::vector<AnimationClip>> clips_;
};

// What `SkinnedRig::analyse` found, with everything it was found from (ADR-3243): the same skeleton, clips, joints and
// settings have the same answer, so building the scene again asks this first. The clip list is shared with the rig and
// copied by whoever changes theirs, so this one stays as it was read.
struct RigAnalysis {
    Skeleton skeleton;
    ClipList clips;
    std::vector<ContactJoint> joints;
    ContactSettings settings;
    std::vector<PhaseTrack> phases;
    std::vector<std::vector<ContactTrack>> contacts;
    std::uint32_t cyclic = 0;
    [[nodiscard]] bool answers(const Skeleton& s, const ClipList& c, const std::vector<ContactJoint>& j,
                               const ContactSettings& with) const {
        return settings == with && joints == j && skeleton == s && (clips.sharesWith(c) || clips.get() == c.get());
    }
};

// A skinned character: the rig, the clips it can play, the machine driving it, and the joint
// matrices the renderer uploads. Scene::rigs holds these; Entity::rig names one.
struct SkinnedRig {
    std::string name;
    Skeleton skeleton;
    ClipList clips; // ADR-3066: shared by every copy of this rig until one changes its own
    AnimationPlayer player;
    // ADR-3159: this rig is the file's plain node animation (a door, a wheel, a rigid piece), not a skin: its joints are
    // the nodes that carry meshes, with the nodes above them, each mesh is bound wholly to its own joint, and its clips
    // are the file's animations on those nodes. It plays through the same states, cues and seek as a skin.
    bool nodeAnimation = false;
    // ADR-821: what each clip IS -- loop or one-shot, flight and peak, plants -- measured on first
    // request and shared by every copy of this rig (rigs are copied per node; the clips are not
    // edited after load). Set by the asset loader; null on a rig built by hand, which answers null.
    std::shared_ptr<ClipSemanticsCache> semanticsCache;
    [[nodiscard]] const ClipSemanticsTable* semantics() const {
        return semanticsCache ? &semanticsCache->get(skeleton, clips) : nullptr;
    }

    // ---- pose rate -------------------------------------------------------------------------
    // Re-posing costs joints x instances of CPU, every frame, for characters that may be forty
    // metres away. `updateHz` samples the player on a fixed grid -- floor(t * hz) / hz -- rather
    // than at the frame's own time, so the rate is a property of the *timeline*: the same rig at
    // 20 Hz produces identical matrices in a 60 fps window and in a 24 fps offline render, which a
    // frame-skip counter could never promise.
    float updateHz = 0.0f;  // 0 = every frame
    bool enabled = true;    // false = the palette is left exactly as it is

    // Distance policy, applied by updateRigs() from the scene camera to the rig's own entities.
    // Set `cullDistance` to 0 to opt a hero out of all of it.
    float nearDistance = 15.0f;   // nearer than this: posed every frame
    float farHz = 20.0f;          // between nearDistance and cullDistance: this rate
    float cullDistance = 120.0f;  // beyond this, or with no authored-visible entity: not posed

    // ---- layers (ADR-300) ------------------------------------------------------------------
    // What goes on top of the clip the player is playing: a head turn, a masked additive reaction.
    // Evaluated inside `evaluate()`, between the player and the palette, so `pose` is always the
    // *final* pose -- which is what makes `ISkeletonQuery::jointTransform` (ADR-274) answer with a
    // joint the layers have moved rather than one they have not. A socket on a head that is looking
    // somewhere follows the look.
    PoseLayerStack layers;
    // What the last `evaluate()` spent on them. Structural quantities, never a millisecond
    // (ADR-170): a layer that reported 0 joints is a layer whose mask missed.
    PoseLayerStats layerStats;

    // ---- contacts and phase (ADR-546, ADR-547) ---------------------------------------------
    // The joints whose ground contact this character's clips are analysed for, and the result.
    // `clipPhases` is parallel to `clips`; an entry is empty for a clip that was never analysed,
    // and a transition into one falls back to frame zero rather than pretending.
    //
    // Filled by `analyse()`, which is an OFFLINE call -- it samples every clip on a 30 Hz grid and
    // costs milliseconds per clip. Nothing calls it per frame and nothing should.
    std::vector<ContactJoint> contactJoints;
    std::vector<PhaseTrack> clipPhases;
    std::vector<std::vector<ContactTrack>> clipContacts; // parallel to `clips`
    // Runs `analyseClip` over every clip with `contactJoints`, filling the two above. Returns how
    // many clips came back cyclic, which is the one number worth logging: a rig where none did has
    // thresholds that do not suit it, and phase matching will silently do nothing.
    std::uint32_t analyse(const ContactSettings& settings = {});
    // The same, from one of `before` or `now` where it answers for this rig, and kept in `now` either way.
    std::uint32_t analyse(const ContactSettings& settings, const std::vector<std::shared_ptr<const RigAnalysis>>& before,
                          std::vector<std::shared_ptr<const RigAnalysis>>& now);
    // ADR-3248: the scene was built again and `before` is this rig as it was: go on from there, clip, blend, feet and pose.
    // False, and nothing taken, when it is not the same rig.
    bool carryOn(SkinnedRig& before);
    // What `AnimationPlayer::play` needs to align phases on this rig.
    [[nodiscard]] AnimationPlayer::PhaseMatch phaseMatch() const { return {&clips.get(), &clipPhases}; }

    // ---- root motion (ADR-337) -------------------------------------------------------------
    // Which of this rig's clips hand their root displacement to the simulation instead of drawing
    // it. Empty on every rig that does not author one, and an empty set is checked with one
    // `bindings_.empty()` before anything else happens -- which is how the other 163 clips stay
    // bit-identical rather than being told they are.
    //
    // The seam runs the *opposite* way to the layer stack (ADR-300 §8). A layer writes the pose
    // and can reach nothing else; root motion writes the pose **and** is read back out into the
    // entity, which adds it to `EntityState::travel`. That is `MotionAuthority::Simulation`, and
    // it is the only place in the animation system that has it.
    RootMotionSet rootMotion;
    // Whether the last `evaluate()` actually took a displacement out of the pose. False on a rig
    // with an opt-in that is playing something else, which is the case worth being able to tell
    // apart from "no opt-in at all" -- the same distinction `SocketResolution` exists for.
    bool rootMotionApplied = false;

    // ---- the first step of a walk (ADR-3253) ------------------------------------------------
    // Null on a character that does not ask for it, whose pose is then exactly the clip's. Whoever knows where the
    // character stands writes `firstStepWorld` before each `evaluate()`.
    std::shared_ptr<const FirstStep> firstStep;
    FirstStepMemory firstStepMemory;
    glm::mat4 firstStepWorld{1.0f};
    // Whether there is something to remember at `now` (`scene::firstStepRemembers`), and remembering it without posing the rig:
    // what a seek's replay does on those steps.
    [[nodiscard]] bool firstStepRemembers(double now, float hz) const;
    void rememberFirstStep(double now, float hz);

    // ---- evaluated -------------------------------------------------------------------------
    Pose pose;                              // the local pose the player produced, then layered
    std::vector<glm::mat4> palette;         // paletteSize() joint matrices; what the GPU reads
    std::vector<glm::mat4> previousPalette; // the palette this rig was drawn with last frame
    std::vector<float> previousWeights;     // the morph weights it was drawn with last frame (`pose.weights` now)
    // Morph weights a scene sets by name (a gltf node's `morph` key, perhaps routed): index into `pose.weights`, value.
    // Applied after the clip and the layers, so they win for the weights they name and leave the rest to the clip.
    std::vector<std::pair<std::uint32_t, float>> morphOverrides;
    double draftHeldAt = -1.0e30;           // ADR-2470: the timeline second a Draft-held rig was last held at
    double paletteTime = -1.0;              // the timeline second `palette` was evaluated at
    std::uint64_t paletteVersion = 0;       // bumped whenever `palette` changes
    // Set by a transport discontinuity, consumed by the next `evaluate`.
    //
    // `previousPalette` means "where these joints were a frame ago", and the velocity target and
    // motion blur believe it. Across a seek that sentence is false: the joints were not anywhere a
    // frame ago, because there was no previous frame at this position. Without this flag a scrub to
    // a new second left all 49 joints holding the pose from before the jump -- measured at 71.5
    // model units on a 100-unit character -- and `pbr_skinned.wgsl` dutifully drew a motion vector
    // for a movement nobody made, smearing the first frame after every scrub.
    //
    // A flag rather than a collapse at seek time, because at seek time the rig has not been re-posed
    // yet: setting `previousPalette = palette` there would pin the *old* pose, and the next evaluate
    // would copy it forward and reintroduce exactly the jump. The next evaluate has to take its
    // "previous" from the pose it lands on rather than the one it left.
    bool reseedPrevious = false;
    // ADR-3230: a seek's replay posed this rig at the second it landed on, so the landing frame has nothing
    // to evaluate and is where `reseedPrevious` is spent -- otherwise the frame after it would lose its motion.
    bool posedByReplay = false;

    // ---- an externally supplied base pose (Phase B) ---------------------------------------------
    //
    // When `hasExternalPose` is set, `evaluate` uses `externalPose` as the base instead of asking
    // `player`. **Everything after that is unchanged**: root motion compensation, the layer stack
    // and the palette all run exactly as they do over a clip, which is the point -- a procedurally
    // driven character is still a character, and foot IK does not care where its base pose came
    // from.
    //
    // **The scene tier deliberately does not know what put it there.** It is a pose, not a
    // provider: `entity::MotionChain` and its providers live one tier up, own their own memory,
    // and are replayed by `EntityWorld::seek` (ADR-541). If this field knew about them, the layer
    // module would have a way to reach the simulation, which ADR-300 exists to prevent.
    //
    // Set every frame by whoever is driving, and **consumed** by `evaluate`, which clears the flag.
    // One frame's silence therefore falls back to the clip player rather than freezing on a stale
    // pose -- a driver that stops driving should hand the body back, not abandon it.
    Pose externalPose;
    bool hasExternalPose = false;
    // **Evidence from the consumer, not a claim from the producer.** Incremented by `evaluate`
    // each time it actually uses an external pose.
    //
    // This exists because the first probe for this seam was vacuous and a deliberate break caught
    // it: the sink's own "I posed it" flag was true while the pose was computed and dropped, and
    // the drawn result was indistinguishable, because a clip provider and the clip player agree by
    // design (ADR-541 corollary 1). A flag set by whoever *claims* to have done the work cannot
    // tell that apart. A counter incremented by whoever *consumed* it can.
    std::uint64_t externalPoseFrames = 0;

    // Scratch, kept so a per-frame evaluation allocates nothing.
    Pose scratchPose;
    std::vector<glm::mat4> scratchModel;
    // And root motion's, which is `mutable` because `rootMotionAt` is a question about the clips
    // rather than about the rig's current pose and has to be answerable through a `const&` -- the
    // animation sink holds the scene const while an entity asks it where its own body went.
    mutable Pose rootMotionScratch;

    // Index of the clip called `name`, or -1. Exporters routinely prefix a clip with the rig it
    // came off ("Alien_Low_Green|Walk"), so the part after the last '|' matches too: the file keeps
    // its own name and a scene may ask for "Walk".
    [[nodiscard]] int findClip(std::string_view clipName) const;
    // The root displacement this rig's current clip has produced by timeline second `now`,
    // measured from that clip's own first key, in the rig's model space (ADR-274: that is the
    // entity's own frame, and the entity composes its placement and its scale on).
    //
    // A **pure function of (the player, the clips, now)** and deliberately not a read of `pose`.
    // That is what dissolves the ordering problem ADR-300 §8 left for this unit: `EntityWorld::
    // update` runs one whole stage before `Composition::updateCharacters` poses the rigs, so an
    // entity that had to read a posed rig would always be reading last frame's. It does not have
    // to. The pose is derived from the clip; so is this; both can be taken at the same second from
    // opposite sides of the frame and agree exactly.
    [[nodiscard]] RootMotionSample rootMotionAt(double now) const;
    [[nodiscard]] bool valid() const { return skeleton.valid(); }
    // Gives the rig one state per clip, named after the clip's short name, and makes the first the
    // current one. What an imported file gets before anybody says otherwise.
    void addDefaultStates(float blendSeconds = 0.2f);
    // Re-poses at `now` and refreshes the palette; `hz` <= 0 means every frame. `previousPalette`
    // always ends up holding what the rig was last drawn with, so a rig that did not move this
    // frame reports no motion rather than a stale frame of it. Returns true when it re-posed.
    bool evaluate(double now, float hz = 0.0f);
    // ADR-2116: a crowd's shared pose. What `evaluate` would compute, taken from `source` instead:
    // a rig of the same asset (the same clip pack) playing the same clip at the same clip second
    // with nothing on top of the clip has, by construction, the same pose and the same palette.
    // `poseKey` is that identity (0 = this rig's pose is its own: layers, root motion, an external
    // pose or a cross-fade make it so); `adoptPose` copies the evaluated half of `source` and
    // keeps this rig's own previous palette, so its motion vectors stay its own.
    [[nodiscard]] std::uint64_t poseKey(double now, float hz) const;
    bool adoptPose(const SkinnedRig& source, double now, float hz);
    // ADR-2116: set by `updateRigs` to the rig whose palette this one adopted this frame (-1: its own).
    // The skinning renderer draws both from one slice when their palettes are also equal last frame.
    std::int32_t sharedFrom = -1;
    // ADR-2117: seconds this rig's clips run behind the timeline (a crowd's `lag`); 0 = on the timeline.
    double clockLag = 0.0;
    // ADR-2117: whether any layer has a non-zero weight (a stack of idle layers leaves the clip's pose alone, so
    // the pose can still be shared).
    [[nodiscard]] bool layersActive() const;
    // Declares a transport discontinuity: the next `evaluate` reports no motion rather than motion
    // across the jump. Idempotent, and cheap enough to call on every rig at every seek.
    void reseedAfterDiscontinuity() { reseedPrevious = true; }
    // Keeps the palette exactly as it is and marks it unmoved. What a culled rig gets.
    void hold();
    // The timeline second the player is sampled at for frame time `now` at rate `hz`: a fixed grid,
    // so the rate belongs to the timeline rather than to the frame rate.
    [[nodiscard]] static double sampleTime(double now, float hz);
    // The pose rate this rig wants at `distance` metres from the camera: 0 = every frame, negative
    // = do not pose at all. The whole distance policy, in one testable function.
    [[nodiscard]] float rateFor(float distance) const;
};

struct RigStats {
    std::uint32_t rigs = 0;      // rigs in the scene
    std::uint32_t posed = 0;     // re-posed this frame
    std::uint32_t rateLimited = 0; // enabled, in range, but not due a new pose this frame
    std::uint32_t culled = 0;    // too far away, or with no authored-visible entity
    std::uint32_t joints = 0;    // joint matrices recomputed this frame
    std::uint32_t layers = 0;      // ADR-300: layers evaluated this frame, over every posed rig
    std::uint32_t layerJoints = 0; // joints those layers wrote
    // ADR-337: posed rigs whose current clip was opted in to root motion and had its displacement
    // taken out of the pose this frame. Zero on every scene in this repository but the Character
    // Intelligence Lab, which is the number that says the opt-in is an opt-in.
    std::uint32_t rootMotion = 0;
    std::uint32_t shared = 0;    // ADR-2116: posed by copying an identical rig's pose (in `posed`)
    double cpuMs = 0.0;          // wall time spent posing (this is the only clock in here, and it
                                 // reports, it never drives)
};

// Advances every rig in `scene` to `time.renderTime`, applying each rig's distance policy against
// the scene camera and its authored-visible entities. Camera-frustum culling is deliberately not
// included: it suppresses drawing, but must not freeze a timeline pose. The scene renderer never calls this: posing is the
// controller's business, so the renderer keeps taking a const Scene& and a frame cannot be made to
// look different by rendering it twice.
RigStats updateRigs(Scene& scene, const FrameTime& time);

} // namespace avgen::scene
