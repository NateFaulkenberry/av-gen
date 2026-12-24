#pragma once

// The animation layer stack (ADR-300): what goes on top of the clip the state machine is playing.
//
// Before this, one cross-fade between two clip slots was the entire blending model of this engine,
// and three-way fades were explicitly refused. That is enough to say "walk, then run" and not
// enough to say anything at all about a *part* of a body: a head that turns while the legs keep
// walking, a flinch in the shoulders that does not interrupt the stride, an aim. Those are not
// enhancements on top of locomotion -- they are the only way the expressive half of a character
// gets expressed, and `entity::LocomotionState` has been publishing `reaction`, `lookTarget` and
// `hasLookTarget` every frame, into nothing, for as long as it has existed (ADR-225 is the rule
// that makes that a defect rather than a spare field).
//
// **Every layer here is ADR-260 `PoseOnly`.** A layer writes `SkinnedRig::pose` and nothing else.
// It cannot write `state().position()`, it cannot write a `MotionOffset`, and it cannot touch the
// node's position parameter -- not by policy but structurally, because this module includes nothing
// from `entity/` or from the composition and has no way to reach any of them. The stride-bob defect
// (ADR-260, defect 1) is exactly what happens when that is a convention instead of a boundary.
//
// **Determinism.** `apply()` is a pure function of (the layers' current intent, the skeleton, the
// clips, and the sample second it is given). Nothing here is integrated, smoothed or remembered
// across frames, which is deliberate: ADR-091 asks the baked tier for scrub == play, and a layer
// that carried state would be the thing that broke it. The smoothing a look-at needs already exists
// one layer up, in the behaviour that decides *where* to look, and that layer is re-simulated on a
// seek.
//
// **The frame.** A layer's target is **entity-local** -- the rig's model space -- for the same
// three reasons ADR-274 gives for `ISkeletonQuery::jointTransform`: a rig is shared, glTF bakes the
// file's chain into the joints, and the GPU multiplies the entity transform in afterwards. Whoever
// sets the intent does the world-to-entity conversion, because the entity is the only thing that
// knows where this rig is standing.

#include "scene/ik.hpp"
#include "scene/skeleton.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace avgen::scene {

struct AnimationClip;

// What a layer does to the joints its mask covers.
enum class PoseLayerKind : std::uint8_t {
    // Turn a group of joints, as a rigid group, about one joint's pivot, so that the body's forward
    // axis points at a target. A head turn, a look, an aim.
    Aim,
    // Add a clip's displacement from its own first frame on top of whatever is already posed. The
    // clip is not played *instead of* the gait, it is played *on* it: the shoulders can perform a
    // reaction while the legs keep the stride they were in.
    Additive,
    // Two-bone inverse kinematics on a named hip->knee->foot chain, so a foot lands on the ground
    // that is actually under it rather than on the ground the walk cycle was authored over
    // (ADR-359). The one kind here that reads a *chain* rather than a mask, for the reason ADR-359
    // gives: a two-bone solve is not maskable per joint, because half a knee does not reach half a
    // target. `weight` still blends the whole correction towards the animated pose.
    Foot,
    // **Stride warping (Phase B §7).** Scale how far a foot swings horizontally away from the
    // body, so a character travelling slower than its walk clip was authored for takes shorter
    // steps instead of sliding long ones.
    //
    // This is the load-bearing half of speed adaptation on this repository's content, and that is
    // a measurement rather than a preference: `Gait::footSlip` reports **97 of 100** mismatches
    // across the shipping cast as the body moving *slower* than its own stride, median ratio
    // **0.250**, with the Glowmere aliens at **0.016-0.042x** and their playback-rate clamp
    // already pushed 7.5x below default and still saturated. There is no second clip to blend
    // toward down there and no rate left to give, so the stride has to get shorter in space.
    //
    // Deliberately *not* a two-bone solve. It moves the named joint and lets the `Foot` layer --
    // which runs after it -- put the foot back on the ground. Stride is how far the step reaches;
    // ground contact is where it lands, and they are different questions.
    Stride,
    // **Secondary motion (Phase B §26-§28).** A small, continuous oscillation added on top of
    // whatever is already posed: breathing, weight shifts, the micro-motion that separates a
    // character from a statue.
    //
    // **A pure function of the timeline second**, with no state and no random number generator.
    // That is not a simplification, it is the requirement: ADR-360 says a render must reproduce,
    // and anything that accumulated per frame would differ between a scrub and a play. A per-layer
    // `secondaryPhase` and a per-joint spread are what stop every joint moving in lockstep, which
    // is what noise would otherwise have been for.
    //
    // Fades out as the body travels (`secondaryStillness`), because idle life is what a standing
    // body does and a walking one has a gait instead.
    Secondary,
    // **Movement lean (Phase B §19, the pose half of B.F).** Tilt the body into what it is doing:
    // forward when accelerating, back when braking, and into the inside of a turn.
    //
    // This is the half of "turn and directional movement" that `stepMotion` cannot supply. B.D
    // built the *rate limits* -- how fast a velocity may change direction, and how fast a body may
    // come round to face somewhere -- and those decide where the character goes. A lean is what
    // the body does about it, and it lives in the pose.
    //
    // Driven by the **measured** acceleration (ADR-545's rule, one derivative out), not by the
    // desired one: a body leans into the force it is actually under, and a character leaning into
    // an acceleration its legs were never given is a character falling over on purpose.
    Lean,
    // **Reach / hand IK (Phase B §23).** Put a hand on a target: touch a mushroom, gesture toward
    // something, hold a prop.
    //
    // **The same solve as `Foot`, deliberately and without a second implementation.** ADR-543's
    // arbitrary-chain write-back was built for the alien's legs, whose three joints sit on three
    // separate branches. Its arms are the same shape and worse: `shoulder.l` hangs off
    // `spine_05.x` while `forearm_stretch.l` and `hand.l` both hang off `rig` -- **three different
    // parents for one limb**. So this is the second consumer of that decision on the same rig, and
    // it needed no change to it. A generality that survives its second consumer unchanged is worth
    // recording as such rather than as a lucky guess.
    //
    // What differs from `Foot` is only the intent: a reach is addressed by a target and never by a
    // ground plane, and §24's reachability is the honest answer when the target is out of range --
    // `IkStatus::Clamped` and a limb stopped at its own limit, rather than a broken arm.
    //
    // §23 is explicit that this is **not** a grasping system. Target -> reach pose -> IK, and
    // nothing about what the hand then does with the thing.
    Reach,
};
[[nodiscard]] const char* poseLayerKindName(PoseLayerKind kind);

// ---- the pipeline order (Phase B §5) -----------------------------------------------------------
//
// §5's chain is `base locomotion -> speed/direction adaptation -> stride adjustment -> turn
// adaptation -> foot placement -> body adaptation`, and until this existed the order layers ran in
// was **the order a scene file happened to list them**.
//
// That is a convention an author can break silently, and the way it breaks is specific: **a foot
// planted and then displaced by a stride warp is planted nowhere.** The IK solves the foot onto the
// ground, the stride layer then scales the foot's excursion about the body, and the carefully
// solved contact slides off the surface. Nothing reports it; the character just has bad feet.
//
// So the order is a property of the *kind*, not of the file. `poseLayerStage` is the contract, and
// `PoseLayerStack` sorts by it -- a scene may list layers in any order and get the right one. The
// same move as the `-Wswitch` tripwire: the thing that cannot be got wrong beats the thing that is
// currently right (ADR-600).
//
// Ties inside a stage keep their authored order, which is what makes two foot layers stay left
// then right.
[[nodiscard]] int poseLayerStage(PoseLayerKind kind);

// Phase B §49. A phase in [0,1) derived from two seeds, with **no generator and no state**: the
// same pair gives the same number for the life of the repository, which is what makes a render
// reproducible, a test repeatable and an offline bake deterministic.
//
// `seedPhase(0, 0)` is exactly 0.0f, so an unseeded layer is byte-for-byte unchanged.
[[nodiscard]] float seedPhase(std::uint32_t characterSeed, std::uint32_t layerSeed);

// The seed a name deterministically produces. FNV-1a, so it is the same on every platform and
// does not depend on `std::hash`, whose value is explicitly allowed to differ between runs of the
// same program -- which would make a "deterministic" seed reproducible only by accident.
[[nodiscard]] std::uint32_t seedFromName(std::string_view name);
[[nodiscard]] bool poseLayerKindFromName(std::string_view name, PoseLayerKind& out);

// Which field of the animation-intent seam moves this layer.
//
// A layer with `Manual` drive is one a timeline, a tool or a test sets by hand. The other two are
// the point of the exercise: they name a field of `entity::LocomotionState` that was published
// every frame and read by nobody. The binding is by *role* and never by layer name, so an author
// may call a layer whatever they like and a second look layer on the same body still works.
// How a held foot is held (ADR-987): see `PoseLayer::footLockMode`.
enum class FootLockMode : std::uint8_t { Velocity, Stance };
// Seconds between two posed frames past which a `Stance` lock no longer trusts what it held on the first.
// Longer than the slowest a rig is posed at when it is posed at all (a far rig at 15 Hz is 0.067 s), and
// far shorter than any stance lasts at a walk.
inline constexpr double kStanceGap = 0.25;
// The share of a contact span, at its end, over which a `Stance` lock hands its foot back to the clip: the
// hoof lifts from where the clip lifts it, and the difference is taken up while it is coming off the ground.
inline constexpr float kStanceRelease = 0.3f;

enum class PoseLayerDrive : std::uint8_t {
    Manual,
    Look,     // weight from `hasLookTarget`, target from `lookTarget`
    Reaction, // weight from `reaction`
    // Weight 1 while the body is standing on something, and the ground plane under it -- the one
    // the entity's own `GroundFollower` already smoothed -- handed down as `groundPoint` and
    // `groundNormal`. ADR-359 §4: the smoothing lives up there, where it is re-simulated on a seek,
    // and never down here, where it would be memory a pose layer is not allowed to have.
    Ground,
};
[[nodiscard]] const char* poseLayerDriveName(PoseLayerDrive drive);
[[nodiscard]] bool poseLayerDriveFromName(std::string_view name, PoseLayerDrive& out);

struct PoseLayer {
    std::string name;
    PoseLayerKind kind = PoseLayerKind::Aim;
    PoseLayerDrive drive = PoseLayerDrive::Manual;
    JointMaskSpec mask;

    // ---- Aim ----------------------------------------------------------------------------------
    // The joint the group turns about. Empty means the first joint of the mask this rig actually
    // carries. Naming it matters on a flat rig: the eyes and the mouth of `alien-scout.glb` are
    // siblings of the head rather than children of it, so "turn the head" is five joints turning
    // about the head's pivot, and which of the five holds the pivot is not a detail.
    std::string pivot;
    // The direction, **in the rig's own model space**, that counts as the body's forward. The
    // default is not a guess about glTF: it is this engine's own yaw convention, which sets a
    // body's facing as `yaw = atan2(direction.x, direction.z)` (`entity/behaviors.cpp`), so yaw
    // zero is +Z and an asset that did not face +Z would already be walking backwards everywhere.
    // Authorable because the day an asset arrives that does not, the alternative is a silent 180.
    glm::vec3 forward{0.0f, 0.0f, 1.0f};
    float maxYawDegrees = 70.0f;   // horizontal swing away from `forward`
    float maxPitchDegrees = 35.0f; // vertical

    // ---- Additive -----------------------------------------------------------------------------
    // The clip whose displacement from its own first frame is added. Resolved through
    // `SkinnedRig::findClip`, so a scene may name "React" and get "Alien_Low_Green|React".
    std::string clip;
    float clipRate = 1.0f;
    // The phase is the timeline second, wrapped, and not the time this layer's weight started
    // rising. That is a limitation and it is a deliberate one: a start time is state carried across
    // frames, and the only place it could be kept correctly across a seek is inside the simulation
    // that a seek replays -- `entity::LocomotionState`, whose publish site is `entity.cpp`. ADR-300
    // §6 says what that costs and who owns the field.

    // ---- Foot (ADR-359) -------------------------------------------------------------------------
    // The chain, named outright and in order: the hip, the knee, and the joint that touches the
    // ground. Three names rather than "the leg and its descendants", because the nine farm rigs
    // spell the same anatomy three different ways -- the bull ends at `HoofB.L`, the goat runs
    // `LowerLegB.L -> AnkleB.L -> FootB.L`, the chick stops at `Foot.L` -- and there is no rule
    // that turns one into the others. Any joints *between* the named three ride along unchanged,
    // which is what makes the goat's ankle a non-problem.
    //
    // The three need NOT be an ancestor chain (ADR-543). They were required to be, and the
    // requirement was measured wrong: `tools/motion_probe.cpp` solved the alien's three detached
    // leg joints and wrote them back faithful to 1.2e-7 with bone lengths preserved to 0.000000,
    // while the ancestor-only write-back missed by 0.206 and moved the foot not at all. What
    // ancestry decides is which model-space transform each written joint's *parent* has undergone,
    // and `apply` works that out per joint instead of assuming it. `bind` records the linkage and
    // `PoseLayerStats::detachedChains` reports it; the only refusal left is naming one joint twice.
    std::string chainRoot;
    std::string chainMid;
    std::string chainTip;

    // Which way the knee points, **as a direction in the rig's model space**, not a position: a
    // position would have to be rewritten every frame by whoever moved the body, and this is a fact
    // about the animal. Zero means "keep the bend plane the animation is already in", which is the
    // right default whenever the clip bends the knee at all -- the solver has no better opinion
    // than the animator. It is only needed for a chain the clip leaves straight, and there it is
    // required: `IkStatus::DegenerateBend` refuses rather than picking a side.
    glm::vec3 poleDirection{0.0f};
    // How straight the limb may go, as a fraction of its own length. 1 by default, and ADR-359 has
    // the measurement that says so: the farm pack binds its legs at 97.9% to 100.0% of their own
    // span, so anything less clamps a hoof standing exactly where the artist put it.
    float extension = 1.0f;

    // ---- Foot: the ground, as a plane ----------------------------------------------------------
    // Foot planting takes a plane rather than a point so that one piece of intent serves all four
    // of a bull's feet: each foot drops onto the plane *underneath itself*, along model-space -Y,
    // rather than all of them converging on one spot. An explicit `target` overrides it, which is
    // how a test or a timeline drives one foot by hand.
    //
    // Entity-local, like every other target here (ADR-274).
    glm::vec3 groundPoint{0.0f};
    glm::vec3 groundNormal{0.0f, 1.0f, 0.0f};
    bool hasGround = false;
    // An extra nudge above the plane, in the rig's own model units, on top of the height the foot
    // already stands at.
    //
    // It defaults to zero and usually stays there, because "on the ground" is not "the joint is on
    // the plane": a hoof joint is not the sole of the hoof, and on this pack it sits 0.120 model
    // units above it (0.097 on the front leg). A plant reads that height out of the **rest pose**
    // and preserves it, so the rule is "stand on this slope the way you stand on the flat" and
    // there is nothing to author and nothing to measure wrong. This field is for the cases the rest
    // pose cannot know about -- a hoof sunk into mud, a foot on a step.
    float groundOffset = 0.0f;
    // How much of the clip's own foot in the air a planted foot keeps (ADR-988). 0, the default and
    // every scene before it: the foot is put on the plane at the height it stands at, its sole laid
    // flat on it, on every frame -- the heel never rises and the swing never lifts (GV3's aliens drew
    // 6 mm of lift against their Walking clip's 0.24 m at the ankle, and a sole the clip rolls 78
    // degrees onto its toes stayed flat). 1: the clip's foot, carried onto the ground -- put on the plane
    // at its standing height PLUS the height the clip has it above that, and turned by the plane's tilt
    // rather than laid on it, so a foot the clip holds flat stands flat on a slope and one it rolls
    // stays rolled. A stance foot is at its standing height and flat in the clip, so the two agree
    // there; a foot the clip has below its standing height is planted at it either way.
    float keepSwing = 0.0f;
    // The foot's toe joint, for a layer that keeps the swing (ADR-988): a joint hanging from the chain's
    // tip that is kept at least at its own standing height above the plane, by turning the foot up about
    // the ankle. A foot carried onto the ground in the clip's own orientation puts its toes where the clip
    // has them relative to the ANKLE, and wherever the drawn ankle is lower than the clip's -- a stride
    // shortened, a leg at the end of its reach, a steep slope -- the clip's pointed toes go into the ground.
    // Empty: no floor.
    std::string toeJoint;
    // 0 keeps the foot's animated orientation; 1 lays its sole flat on the plane. The same shape as
    // `entity::GroundSettings::slopeAlign`, one level down, and complementary to it -- `slopeAlign`
    // tilts the body, this tilts one foot -- but **not** the same argument, and the default is the
    // other way round on purpose. A body leans part of the way into a hill; a hoof is flat on it.
    //
    // 1 rather than 0 because 0 is not the conservative default, it is the broken one: the tip
    // joint rides whatever rotations the hip and the knee needed to reach the target, and on an
    // 18-degree bank a bull's four hooves come out at 18, 27, 27 and 56 degrees from vertical --
    // one of them on its edge -- while every distance assertion about them passes. The scene
    // parser defaults this to 1 too; the two diverging is the kind of thing nobody finds twice.
    float footAlign = 1.0f;
    // Which way is *out of the sole*, as a direction in the tip joint's own bind frame.
    //
    // **Zero means "whatever was up when the animal was standing"**, resolved once by `bind` from
    // the rig's rest pose, and that default is a measurement rather than a convenience. The obvious
    // convention is a cardinal axis -- the tip joint's +Y -- and on this pack it is wrong on all
    // nine: these joints are aligned along the *bone*, not along the ground. Not one of them has an
    // axis within 26 degrees of vertical, and a bull's hind hoof is 42.8 degrees off, so a +Y
    // convention lays the sole at 43 degrees to the slope and calls it aligned. Taking the rest
    // pose's up needs no authoring and cannot be wrong about a rig it has read.
    glm::vec3 soleUp{0.0f};

    // ---- Foot planting and release (Phase B §14/§15) ---------------------------------------------
    // How strongly a foot is held in the WORLD while its contact span lasts. 0 is the behaviour
    // every scene had before this: the foot lands on the ground under it and then travels with the
    // body, which is the foot slide `Gait::footSlip` has been reporting across the whole cast.
    //
    // **The anchor is derived, never accumulated.** A lock that remembered where the foot landed
    // would be state in a pose layer, and `EntityWorld::seek` poses the rigs once at the end of a
    // replay -- so a scrubbed frame would hold an anchor from a timeline the scrub abolished. This
    // one computes the same answer from values already on the seam: in the body's own frame a
    // planted foot must slide **backwards at the body's speed**, so the offset is
    // `-velocity * elapsed-in-contact` and needs no memory at all. (A `Stance` lock, below, is the
    // exception, and says why and how its memory is kept from outliving its stance.)
    //
    // The approximation is exact at constant velocity and drifts under acceleration by
    // `0.5 * a * t^2` over a stance -- at 2 m/s^2 across a 0.3 s stance, 9 cm, which is why the
    // lock is weighted rather than absolute and why `lockBlendSeconds` eases both edges.
    // How hard a planted foot is held in place. **0 is off, and 0 is still the default** -- no
    // scene in this repository sets it, so this subsystem is dormant rather than merely unused.
    //
    // **It had no authoring surface at all until ADR-615 found the gap**: zero parse sites, zero
    // serialisation sites, and absent from `kLayerKeys`, so a scene that wrote `"footLock"` was
    // told the key "is not one this build reads and was ignored" -- true, and the reason ADR-557
    // derives a foot-lock anchor for something no scene could switch on. Its four neighbours in
    // this struct (`footAlign`, `groundOffset`, `extension`, `soleUp`) were always parsed and
    // always serialised; this one was missed. It is wired now, which changed no behaviour and
    // stopped the system lying to the next author.
    //
    // What it gates: the contact-span lookup in `driveLayers`, `inContact`, `contactElapsed`,
    // `contactRemaining`, `bodyVelocity`, and the lock itself with `lockBlendSeconds`.
    float footLock = 0.0f;
    // Seconds of ease at each end of a contact span: §15's approach and release. A lock that
    // switched on and off at the span boundary is the "foot locked, then teleports" failure §15
    // names outright. A `Velocity` lock's: a `Stance` lock starts from the clip's own foot and hands
    // it back over `kStanceRelease`, so it has no edge to ease.
    float lockBlendSeconds = 0.08f;
    // **What the lock holds the foot to (ADR-987).** `Velocity` is ADR-557's: the foot the clip poses
    // NOW, pushed back by the body's travel since contact. That is right for a clip whose planted foot
    // stands still in the rig's frame -- an idle under a moving body -- and wrong for a walk cycle,
    // whose stance foot already sweeps back under the hips, so the two would count the travel twice.
    //
    // `Stance` is for a walk: from the first posed frame of a contact span the foot stays at the point
    // in the WORLD where the clip had it then -- whatever the body does meanwhile, turning included --
    // and over the span's last `kStanceRelease` it is handed back to the clip, so it leaves the ground
    // from where the clip lifts it. Outside the span the layer leaves the foot as the clip has it, lift
    // and all; and only the horizontal is held, at the height the clip gives it.
    //
    // **This one is remembered, and the memory cannot outlive its stance.** A derived anchor needs the
    // body's travel and turn since touchdown, and the seam carries only what the body is doing NOW: the
    // first derived form (the clip's elapsed contact time at the walk's authored speed, turned by the
    // turn rate over the elapsed time) was exact on a steady walk and threw a bull's hoof 1.16 m in one
    // frame the moment it began to turn mid-stance. So the stack keeps the point (`stance`) and trusts
    // it only on the next posed frame of the same span -- later in the timeline, within `kStanceGap`,
    // not started again. A seek, a step backwards, a cull or a new stance finds nothing to trust and
    // starts holding from where the clip has the foot on that frame: a scrubbed frame shows the clip's
    // own foot, never one held from a timeline the scrub abolished (ADR-557's objection), and a render,
    // which plays every frame from its first, holds every stance from its touchdown.
    FootLockMode footLockMode = FootLockMode::Velocity;

    // ---- Stride (Phase B §7) --------------------------------------------------------------------
    // The joint whose horizontal excursion is scaled -- a foot, or a hand on a quadruped forelimb.
    std::string strideJoint;
    // The joint the excursion is measured FROM: the body, not the world. Empty means the rig's
    // first translated joint, which is ADR-337's rule and the one `motion_analysis` already uses;
    // naming it matters on a rig whose armature wrapper is joint 0 and whose body is a child of it.
    std::string strideOrigin;
    // How far the scaling may go. A clip played at a twentieth of its authored speed does not want
    // a twentieth of a stride -- that is a character mincing, not walking. Below the floor the
    // honest answer is a different clip, and §12's locomotion modes are where that belongs; this
    // clamps, and `LayerResolution::Clamped` says that it did.
    float strideMin = 0.35f;
    float strideMax = 1.6f;
    // Scale the vertical lift with the stride too. A short step does not lift the foot as high,
    // and shortening the reach while leaving the lift alone is what makes a shortened walk read as
    // a march. 0 keeps the authored height; 1 scales it with the stride.
    float strideLift = 0.7f;
    // §40. How much a slope shortens the step, as a fraction removed per radian of incline.
    // **Bounded by `strideSlopeFloor`, and the bound is the point**: a stride that shortens
    // indefinitely is a character mincing up a hill, and the cost of shortening it is that the
    // feet slide by whatever the body still travels -- which is the opposing quantity the tests
    // measure (ADR-559).
    float strideSlopeGain = 0.45f;
    float strideSlopeFloor = 0.55f;

    // ---- Secondary (Phase B §26-§28) ------------------------------------------------------------
    // The axis the oscillation turns about, in each masked joint's own local frame. Defaults to
    // the rig's forward roll, which is what a breath looks like on a chest.
    glm::vec3 secondaryAxis{1.0f, 0.0f, 0.0f};
    float secondaryDegrees = 1.2f;   // peak amplitude; a breath is small and a shiver is not
    float secondaryPeriod = 4.0f;    // seconds for one full cycle
    float secondaryPhase = 0.0f;     // 0..1, so two layers on one body are not in lockstep

    // **Phase B §49: deterministic randomness.** §49 asks for `characterSeed` and `layerSeed` by
    // name, and for a reason: "reproducible renders, reproducible tests, deterministic offline
    // baking, debugging. Do not use uncontrolled global randomness."
    //
    // The secondary layer was already free of global randomness -- it is a pure function of the
    // timeline second (ADR-360) -- so an audit could call §49 met, and mine did. It was generous.
    // What was missing is the other half: a body's variation was *hand-authored*, one `phase`
    // number per layer per character in the scene file. That works for five aliens and does not
    // work for a hundred, and hand-authored spread is not a seed.
    //
    // These two are **hashed into a phase offset, never into a generator**. `seedPhase` is a pure
    // function of the pair: same seeds, same render, on any machine, in any order, under a scrub.
    // Zero and zero hash to exactly zero, so a layer that sets neither is byte-for-byte what it
    // was -- and because a knob nobody sets refuses nothing (ADR-600), `driveLayers` sets
    // `characterSeed` from the node's name and `layerSeed` from the layer's.
    //
    // The authored `secondaryPhase` survives as an **offset on top**, rather than being replaced
    // when it happens to be zero. A rule of the form "the seed applies unless you authored
    // something" makes the two mechanisms fight over the same field, and which one won would
    // depend on a number an artist typed.
    std::uint32_t characterSeed = 0;
    std::uint32_t layerSeed = 0;
    // How much each successive masked joint lags the one before, in cycles. Zero makes a chest and
    // a head move as one rigid block, which reads as a mechanism rather than a body; a small
    // value is what makes the motion travel up the spine.
    float secondarySpread = 0.08f;
    // Above this ground speed the layer has faded out entirely, in metres per second. Idle life is
    // what a standing body does; a walking one has a gait. Zero disables the fade.
    float secondaryStillness = 0.6f;

    // ---- Lean (Phase B §19) ---------------------------------------------------------------------
    // Degrees of tilt per metre-per-second-squared of acceleration. Small: 1 m/s^2 is a brisk
    // start, and a body does not lean ten degrees into one.
    float leanDegreesPerAccel = 2.2f;
    // Degrees of roll per radian-per-second of turn. A body cornering leans into the inside of the
    // turn, which is a different input from acceleration and needs its own gain.
    float leanDegreesPerTurn = 6.0f;
    // The most it may ever tilt, in degrees, after both terms. A clamp rather than a soft knee,
    // and `LayerResolution::Clamped` reports it -- the engine has been bitten once by a limiter
    // that saturated silently for the whole shipping cast (`Gait::playbackRate`).
    float leanMaxDegrees = 9.0f;
    // Seconds for the lean to follow a change in acceleration. **Zero, and deliberately so.**
    // Smoothing here would be memory in a pose layer, which ADR-359 §4 puts in the entity tier
    // instead: the acceleration this reads has already been measured from a simulation a seek
    // replays, so the lean is a pure function of it and a scrubbed frame reproduces a played one.
    // The field exists to say that, and to be the place an argument happens if anyone wants lag.
    float leanSmoothing = 0.0f;
    // §40. Degrees of forward lean per radian of uphill slope -- a body leans into a hill. Capped
    // by `leanMaxDegrees` along with everything else, because a lean that grows without bound is a
    // character falling over, and the balance margin is what measures that (ADR-559).
    float leanSlopeDegrees = 14.0f;

    // ---- intent, written per frame by whatever drives the layer --------------------------------
    float weight = 0.0f;         // 0 = this layer does nothing at all this frame

    // Phase B §46. A layer that switches on at full weight in one frame teleports whatever it
    // drives. The slice found it at exactly one place -- the reach layer coming on moved the hand
    // 0.803 m between two frames, thirty-five times the distance the body covers in that frame --
    // and it was identical with the motion controller bypassed, which is how it was clear the
    // controller was not the thing at fault.
    //
    // The blend is **derived from a time, never accumulated**, for ADR-557's reason: a scrub poses
    // the rig once, at frame N, with no frame N-1 to have ramped from. So the driver states the
    // schedule -- what the weight was, what it is now, and when it changed -- and the realized
    // weight is a pure function of `now`. Seek to the middle of a blend and you get the middle of
    // the blend, not the end of it.
    //
    // `blendSeconds` at 0 means instant, which is what every caller that has not been taught about
    // this gets. That is deliberate rather than an oversight to be fixed later: the blend changes
    // what a layer does, and a default that silently softened every existing layer would rewrite
    // the farm pack's contacts and this repository's layer tests at the same time.
    // `blendElapsed` is **seconds since the target changed, not an absolute time**, and that is
    // not a convenience. The layer stack is applied on the rig's sample clock (ADR-086's fixed
    // grid), while a driver knows about the entity's; handing this struct an absolute second from
    // one clock to be compared against `now` from the other is a bug that would only show on a
    // rate-limited rig. An elapsed duration is computed where both of its terms live, so there is
    // no clock to get wrong.
    float blendSeconds = 0.0f;
    float weightBefore = 0.0f;   // the target weight this layer is blending *from*
    float blendElapsed = 0.0f;   // seconds since `weight` became the target
    // The realized weight: `weightBefore` -> `weight` over `blendSeconds`, smoothstepped.
    [[nodiscard]] float effectiveWeight() const {
        if (blendSeconds <= 0.0f) {
            return weight;
        }
        const float t = blendElapsed / blendSeconds;
        if (t <= 0.0f) {
            return weightBefore;
        }
        if (t >= 1.0f) {
            return weight;
        }
        const float s = t * t * (3.0f - 2.0f * t);
        return weightBefore + (weight - weightBefore) * s;
    }
    // Stride: how far the body travels against the stride its clip was authored for. 1 means they
    // agree and this layer is a no-op. Written per frame from `MotionContext::strideRatio`, which
    // is `Gait::footSlip` -- one answer to that question rather than a second (ADR-260).
    float strideRatio = 1.0f;
    // Secondary: the body's horizontal speed, so the oscillation can fade as it walks. Written per
    // frame from `MotionContext::groundSpeed` -- the measurement (ADR-545), not the intent.
    float bodySpeed = 0.0f;
    // Lean: the body's MEASURED acceleration and turn rate, in the rig's own frame. Written per
    // frame from `MotionContext`, which took them from the seam.
    glm::vec3 bodyAcceleration{0.0f};
    float bodyTurnRate = 0.0f;
    // §40, written per frame: the incline the body is on, and which way is downhill in the rig's
    // own frame. A stride shortens on any slope; a lean only tips into an *uphill* one.
    float bodySlope = 0.0f;
    glm::vec3 bodyDownhill{0.0f};
    // Foot lock, written per frame: whether this foot's contact span is running, how long it has
    // been running, how long is left, and how fast the body is travelling in its own frame.
    bool inContact = false;
    float contactElapsed = 0.0f;
    float contactRemaining = 0.0f;
    glm::vec3 bodyVelocity{0.0f};
    // ...and, for a `Stance` lock (ADR-987), which of the foot's spans that is, and the rig's model space
    // to the world this frame.
    int contactSpan = -1;
    glm::mat4 modelToWorld{1.0f};
    glm::vec3 target{0.0f};      // ENTITY-LOCAL (the rig's model space), never world
    bool hasTarget = false;

    // ---- written by the stack, read back by it the next frame (ADR-987) --------------------------
    // Where a `Stance` lock is holding its foot in the world, and the frame it last did. Trusted only by
    // the next posed frame of the same stance -- see `footLockMode` -- and reset by anything else.
    struct StanceMemory {
        bool holding = false;
        int span = -1;
        float elapsed = 0.0f;
        double time = 0.0;
        glm::vec3 world{0.0f};
    };
    StanceMemory stance;
    // Whether this layer holds a foot for a whole stance, and so remembers something between frames.
    [[nodiscard]] bool locksStance() const {
        return kind == PoseLayerKind::Foot && footLock > 0.0f && footLockMode == FootLockMode::Stance;
    }
    // Whether `contactSpan` at `contactElapsed`, on a frame at `now`, is the stance `stance` is holding: the same
    // span, not begun again, and the next posed frame after it rather than one a seek, a step back or a cull
    // arrived at. The solve asks it, and so does a seek's replay (ADR-3230), which must agree with the solve.
    [[nodiscard]] bool continuesStance(double now) const {
        return stance.holding && stance.span == contactSpan && contactElapsed + 1e-4f >= stance.elapsed &&
               now > stance.time && now - stance.time <= kStanceGap;
    }
    void rememberStance(double now) {
        stance.holding = true;
        stance.span = contactSpan;
        stance.elapsed = contactElapsed;
        stance.time = now;
    }
};

// What one layer did this frame, for the same reason `entity::SocketResolution` exists: "it did
// nothing" has four different causes and three of them are mistakes.
// **Computed in full, consumed as a boolean (ADR-615).** All nine values are produced inside
// `pose_layers.cpp`, and outside it the product reads them in exactly two places: the debug
// visualizer tests `!= Inactive`, and `Composition::MotionDebug` copies them into a struct whose
// only caller is a test. `layerResolutionName` has no caller in `src/` or `tools/`. So the engine
// works out which of `NoJoints`, `NoPivot`, `NoSource`, `NoTarget`, `NoChain` or `Degenerate`
// happened, and then answers "it did nothing" -- which is the question the comment below says it
// exists to stop being the only answer available.
enum class LayerResolution : std::uint8_t {
    Inactive, // weight 0: nothing was asked of it
    NoJoints, // its mask named joints and this rig carries none of them
    NoPivot,  // an aim layer whose pivot joint is not in this rig
    NoSource, // an additive layer whose clip this rig does not have
    NoTarget, // an aim layer with no target this frame, or a target on top of its own pivot
    // A foot layer whose three chain names this rig does not carry, or carries in something that is
    // not a chain: the named knee is not below the named hip, or the named foot is not below the
    // knee. The alien pack is the reason this is a first-class answer rather than an assertion --
    // `foot.l` is a direct child of `root.x` and `leg_stretch.l` is not even under it, so the three
    // names an author would reach for name three branches and not a limb.
    NoChain,
    // A foot layer that solved, but on a target its leg cannot reach: the limb is extended towards
    // it and stopped at its own limit. Separate from `Applied` because it is the honest report of
    // a foot that is *not* where it was asked to be, and a scene in which every foot says this is
    // a scene whose ground intent is wrong by more than a leg length.
    Clamped,
    // A foot layer the solver refused: a zero-length bone, a target on top of the hip, or a
    // straight chain with no pole to say which way the knee folds. `scene::ikStatusName` says
    // which; this says that it happened.
    Degenerate,
    Applied,  // it wrote at least one joint
};
[[nodiscard]] const char* layerResolutionName(LayerResolution r);

struct PoseLayerStats {
    std::uint32_t layers = 0;  // layers in the stack
    std::uint32_t applied = 0; // layers that wrote a joint
    std::uint32_t joints = 0;  // joint writes, summed over the layers that applied
    // ADR-543: foot layers that solved this frame on a chain with at least one DETACHED link --
    // a knee that is not beneath its hip, or a foot not beneath its knee. Zero on every properly
    // nested rig in this repository and non-zero on every Glowmere alien, which is the point: a
    // reader can tell which write-back rule a character is exercising without reading the rig.
    std::uint32_t detachedChains = 0;
    // ADR-544: 1 when reachable-contact solving moved the body this frame, 0 otherwise. The
    // translation itself and why it was that size are in `PoseLayerStack::bodyCompensation()`;
    // this is the count a stats line can carry beside the others.
    std::uint32_t bodyCompensations = 0;
};

// Reachable contact solving, as a property of the whole stack rather than of one layer (ADR-544).
//
// It is not a layer because it is not about one limb. Every `Foot` layer on this rig is asking the
// same body to be somewhere, and the body has one answer; a per-layer version would have four feet
// each translating the pelvis by their own amount. So the stack gathers the demands, solves once,
// and moves the body before any limb runs.
//
// **Off by default**, because it moves a joint that no layer moved before it and a scene that did
// not ask for that must not get it.
struct BodyCompensationSpec {
    bool enabled = false;
    // The joint that carries the body. Empty means the skeleton's own root -- joint 0, whose parent
    // is -1 -- which is the right default for the same reason `root_motion.hpp` compensates there:
    // translating a parentless joint's local IS a rigid model-space translation of everything
    // beneath it, and on a nearly flat rig like the alien's that is the only joint every limb and
    // the spine share. Naming one is for a rig with a real pelvis.
    std::string joint;
    BodyCompensationLimits limits;
    friend bool operator==(const BodyCompensationSpec&, const BodyCompensationSpec&) = default;
};

// ADR-3280: how much of each kind of adjustment reaches the pose, 0 to 1, where a sequence says how far a performed
// clip may be adjusted. All ones, the default, is every layer exactly as it was authored and driven. Written each frame
// and each replayed step before the rig is posed, as a function of the timeline second; nothing here is remembered.
struct PoseFit {
    float ground = 1.0f;     // the height of feet a ground drive stands on the surface
    float groundLock = 1.0f; // the hold that stops such a foot sliding; and the body's tilt to the ground
    float feet = 1.0f;       // foot layers a timeline drives by hand
    float rest = 1.0f;       // every other layer
    friend bool operator==(const PoseFit&, const PoseFit&) = default;
    [[nodiscard]] float forLayer(const PoseLayer& layer) const {
        if (layer.kind != PoseLayerKind::Foot) {
            return rest;
        }
        if (layer.drive != PoseLayerDrive::Ground) {
            return feet;
        }
        return layer.locksStance() ? groundLock : ground;
    }
    [[nodiscard]] float forLock(const PoseLayer& layer) const {
        return layer.drive == PoseLayerDrive::Ground ? groundLock : rest;
    }
};

// An ordered stack of layers over one skeleton. Lives on `SkinnedRig`; copied with it, because
// ADR-086 copies a rig per node instance and two characters must be able to be looking at
// different things.
class PoseLayerStack {
public:
    [[nodiscard]] bool empty() const { return layers_.empty(); }
    [[nodiscard]] std::size_t size() const { return layers_.size(); }
    // Per-frame intent is written through here; masks are resolved by `bind`.
    [[nodiscard]] std::vector<PoseLayer>& layers() { return layers_; }
    [[nodiscard]] const std::vector<PoseLayer>& layers() const { return layers_; }
    [[nodiscard]] const std::vector<JointMask>& masks() const { return masks_; }
    // Parallel to `layers()`: {strideJoint, strideOrigin} resolved, or -1. Exposed for the same
    // reason `chains()` is -- "which joint did this layer actually bind to" is the first question
    // of any report about it, and re-deriving the rule in a debug view would be a second copy.
    [[nodiscard]] const std::vector<glm::ivec2>& strides() const { return stride_; }
    // The order `apply` runs the layers in: indices into `layers()`, sorted by pipeline stage.
    // Exposed so a test can assert the contract rather than infer it from an outcome.
    [[nodiscard]] const std::vector<std::uint32_t>& order() const { return order_; }
    [[nodiscard]] const std::vector<LayerResolution>& results() const { return results_; }
    // Per layer, what the two-bone solver said the last time a `Foot` layer ran. `Solved` on every
    // layer that is not one, which is a lie a caller has to read alongside `results()` -- the point
    // is to say *which* degeneracy, and `LayerResolution::Degenerate` only says that there was one.
    [[nodiscard]] const std::vector<IkStatus>& ikStatuses() const { return ikStatus_; }
    // Per layer, the chain's three joint indices, or -1 (ADR-543).
    [[nodiscard]] const std::vector<glm::ivec3>& chains() const { return chain_; }
    // Per layer, whether each link is an ancestor link: x = mid beneath root, y = tip beneath mid.
    [[nodiscard]] const std::vector<glm::ivec2>& chainLinkage() const { return chainLinked_; }

    // ---- reachable contact solving (ADR-544) ---------------------------------------------------
    // Installed with the layers and resolved against the same skeleton. **It takes effect at the
    // next `bind`/`rebind`**, which is where the body joint is looked up and where a name this rig
    // does not carry is reported -- the same rule the masks follow, and for the same reason: a
    // setter that resolved names would need a skeleton it has not been given. Set it first, then
    // bind.
    [[nodiscard]] const BodyCompensationSpec& bodyCompensationSpec() const { return bodySpec_; }
    void setBodyCompensation(BodyCompensationSpec spec) { bodySpec_ = std::move(spec); }
    // What the last `apply()` decided. `NotNeeded` with a zero translation on a stack that is not
    // using it, which is the same answer as "every foot could reach" and is deliberately not
    // distinguished: neither moved the body.
    [[nodiscard]] const BodyCompensation& bodyCompensation() const { return bodyResult_; }
    // The joint the body translation is applied to, or -1 when the stack is not compensating.
    [[nodiscard]] int bodyJoint() const { return bodyJoint_; }
    // The layer with this role, or nullptr. Roles are how the animation-intent seam reaches a
    // layer; a name is how a person does.
    [[nodiscard]] PoseLayer* find(PoseLayerDrive drive);
    [[nodiscard]] const PoseLayer* find(std::string_view name) const;

    // ADR-3280: this frame's share of every adjustment.
    void setFit(const PoseFit& fit) { fit_ = fit; }
    [[nodiscard]] const PoseFit& fit() const { return fit_; }

    void clear();
    // Installs `layers` and resolves every mask against `skeleton`, reporting in prose what it
    // could not resolve: a joint name this rig does not carry, a pivot it does not carry, a clip it
    // does not have, a mask that resolved to nothing, and a mask whose joints nest inside one
    // another. The caller logs them. An unreported no-op is the failure this whole unit exists to
    // stop repeating.
    [[nodiscard]] std::vector<std::string> bind(std::vector<PoseLayer> layers, const Skeleton& skeleton,
                                                const std::vector<AnimationClip>& clips);
    // Re-resolves the installed layers against a (possibly different) skeleton, keeping the intent.
    [[nodiscard]] std::vector<std::string> rebind(const Skeleton& skeleton,
                                                  const std::vector<AnimationClip>& clips);

    // Applies every layer in order to `pose`, which must already hold the base pose the state
    // machine produced. `now` is the rig's sample second, not the frame's -- so a rate-limited rig's
    // layers move on the same fixed grid its clips do (ADR-086) rather than on the frame rate.
    PoseLayerStats apply(const Skeleton& skeleton, const std::vector<AnimationClip>& clips, double now,
                         Pose& pose);

private:
    // Brings `model_` up to date with `pose`, recomputing only what changed since it was last
    // brought up to date. Bit-for-bit identical to `poseToModel` for the joints it recomputes,
    // because it composes the same `parent * local` in the same order.
    void ensureModel(const Skeleton& skeleton, const Pose& pose);

    std::vector<PoseLayer> layers_;
    PoseFit fit_;
    std::vector<JointMask> masks_;
    // Stride (Phase B §7): the joint whose excursion is scaled, and the joint it is measured from.
    // Parallel to `layers_`, like every other resolved index here.
    std::vector<glm::ivec2> stride_;
    std::vector<std::uint32_t> order_;
    std::vector<LayerResolution> results_;
    std::vector<int> clipIndex_;  // per layer, resolved once by bind
    std::vector<int> pivotIndex_; // per layer, resolved once by bind
    // Per layer, the three joint indices of a `Foot` chain, or -1. Resolved once by bind, including
    // the check that they are an ancestor chain rather than three names that happen to exist.
    std::vector<glm::ivec3> chain_;
    // Per layer, whether each link of the chain is an ancestor link: x = mid is beneath root,
    // y = tip is beneath mid. Recorded by `bind` (ADR-543) rather than required by it. It changes
    // nothing about the solve and everything about what the intermediate joints do: on a linked
    // chain they ride along, on a detached one they stay where the clip put them.
    std::vector<glm::ivec2> chainLinked_;
    // Per layer, `PoseLayer::soleUp` resolved against this rig's rest pose. Held here rather than
    // recomputed per frame because it is a fact about the asset, and read out of the *rest* pose
    // rather than the current one because "up" has to mean the same thing on every frame of a walk.
    std::vector<glm::vec3> soleUp_;
    // Per layer, the tip joint's model-space height in the rest pose: how far off the ground this
    // foot stands when the animal is standing on flat ground. Read once, for the same reason
    // `soleUp_` is.
    std::vector<float> restTipHeight_;
    std::vector<IkStatus> ikStatus_;
    // ADR-988: each foot layer's toe joint (-1 for none) and the toe's standing height, from the rest pose.
    std::vector<int> toe_;
    std::vector<float> toeStanding_;
    BodyCompensationSpec bodySpec_;
    int bodyJoint_ = -1;
    BodyCompensation bodyResult_;
    // Scratch for the demands gathered from the foot layers, kept so the pre-pass allocates nothing
    // after the first frame.
    std::vector<ReachDemand> demands_;
    // Scratch, kept so a per-frame apply allocates nothing after the first.
    std::vector<glm::mat4> model_;
    // Phase B §53. `model_` is kept valid **across** the layer loop instead of being rebuilt from
    // scratch by every layer that needs it. `modelPose_` is the pose `model_` was last built from;
    // the difference between it and the incoming pose is exactly the set of joints a previous
    // layer wrote, and only those joints and their descendants need recomputing.
    //
    // The dirty set is found by **diffing the pose**, not by consulting each layer's mask. The mask
    // would be faster and it would be a claim: a layer that wrote outside its mask -- which is the
    // defect `docs/testing.md` #25 describes -- would silently get a stale model space and a wrong
    // solve. A diff cannot be wrong about what changed, and 90 transform comparisons are an order
    // of magnitude cheaper than 90 matrix multiplies.
    Pose modelPose_;
    std::vector<std::uint8_t> modelDirty_;
    std::vector<glm::mat4> updated_;
    Pose reference_;
    Pose sampled_;
};

// Is `joint` beneath `ancestor` in this skeleton? False for either index negative, and false for a
// joint compared with itself -- "beneath" is strict. Exposed because ADR-543 made chain ancestry a
// recorded property rather than a precondition, and `bind` and `apply` must not each own a copy of
// the test: two ancestry predicates is two chances to disagree about a rig.
[[nodiscard]] bool descendsFrom(const Skeleton& skeleton, int joint, int ancestor);

// The rotation that takes `from` to `to`, limited to `maxYaw` radians of azimuth and `maxPitch`
// radians of elevation away from `from`, about model-space up (+Y). Exposed because it is the whole
// of what an aim layer decides and a test that could only reach it through a posed rig would be
// testing four things at once.
[[nodiscard]] glm::quat aimRotation(const glm::vec3& from, const glm::vec3& to, float maxYaw, float maxPitch);

// Where a foot standing at `tip` should stand, given the plane through `planePoint` with normal
// `planeNormal` and a joint that rests `offset` above it. The drop is along model-space **-Y**
// rather than along the plane normal, because the foot is over the ground it is over: sliding it
// down the normal would move it sideways across the terrain, and on a 30-degree bank that is half a
// hoof's width of drift for nothing. Exposed because it is the whole of what "plant" means and a
// test that could only reach it through a posed rig would be testing four things at once.
//
// **Model-space -Y is not world down, and that is a known approximation.** The entity carrying this
// rig is itself tilted by `GroundSettings::slopeAlign`, up to 0.55 x 34 degrees, so the drop leans
// with the body and the foot slides along the plane by `tan(tilt) x drop` -- of the order of three
// centimetres on a 0.2 m correction at a 10-degree lean. Fixing it means the caller handing down a
// second direction (world down, in entity-local), and the number did not yet justify the field.
// ADR-359 records it as a revisit trigger.
[[nodiscard]] glm::vec3 plantOnPlane(const glm::vec3& tip, const glm::vec3& planePoint,
                                     const glm::vec3& planeNormal, float offset);

} // namespace avgen::scene
