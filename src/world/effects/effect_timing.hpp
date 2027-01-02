#pragma once

// When an effect exists, and what it can ask the world (ADR-207, ADR-230, ADR-702).
//
// Every effect type shares these, whatever technique draws it: the activation that gates it on the
// director's cut, the delay/fade/lifetime/repeat envelope, the shot schedule it gates against, and
// the one context the evaluator hands every type each frame. They lived in ADR-207's surface-wave
// header until ADR-702, and ADR-230's sky effects reached into that header for them -- which is
// the clearest sign they were never the waves' to own.

#include "core/error.hpp"
#include "world/hero.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace avgen::world::fields {
class FieldBus;
}

namespace avgen::world {

class TriggerClock; // effect_trigger.hpp (Wave 2, TRIGGER)
struct EffectContext;
struct FlashSchedule;

// When the effect exists at all. §15 of the brief: an effect that is permanently on is scenery, and
// the two shipped effects are both *events* -- one belongs to a camera move, one to a held subject.
enum class Activation : std::uint8_t {
    // The window is open for the whole timeline. Note what that does and does not mean: the *front*
    // still makes one pass from t = 0 and is then past its range, so a permanently-visible effect is
    // one with a `repeatSeconds`, not one with `Always`.
    Always,
    Window,       // an authored [start, start + seconds) on the transport clock
    CameraTravel, // while the director's cut says the camera is travelling between subjects
    HeroFocus,    // while the director's cut is spotlighting this effect's source
    // Wave 2 (TRIGGER, shared-infrastructure.md). From the most recent EVENT at or before the
    // transport second -- a beat, an onset, a musical event, a timeline marker, a schedule, or the
    // owner coming within reach of another entity -- for `Timing::lifetime` seconds (0: until the
    // next one). Which event is `Timing::trigger`. The events come from one pure function,
    // `TriggerClock::lastTriggers`, so a scrub to second N lands where a play to N does.
    Trigger,
};
[[nodiscard]] const char* activationName(Activation a);
[[nodiscard]] std::optional<Activation> activationFromName(std::string_view name);

// Procedural sparkle around the leading edge. Cells are static in world space and each cell's
// brightness is a smooth function of how near the front is, so the pattern does not crawl when the
// camera moves -- which is the failure mode §8 names. The distance fade is the anti-aliasing: a cell
// smaller than a pixel is faded out rather than sampled.
struct Sparkle {
    bool enabled = false;
    float density = 1.1f;     // cells per metre; coarse cells read as blobs, not as sparkle
    float size = 0.22f;       // 0..1 of a cell
    float intensity = 1.6f;
    float speed = 0.6f;       // twinkle rate, in cycles per second, off the effect's own clock
    float fadeDistance = 85.0f; // metres at which sparkle is gone, so it cannot alias at range
    std::uint32_t seed = 1;
    [[nodiscard]] Result<void> validate() const;
};

// What a `Trigger` activation fires on (shared-infrastructure.md "TRIGGER"). Plain data: the times
// themselves come from `TriggerClock` (effect_trigger.hpp), which searches the offline analysis
// track, the sequence's markers, the schedule or the recorded history BACKWARD from the transport
// second. Nothing here, and nothing in a consumer, keeps state: `age = t - t0` is recomputed every
// frame from the answer.
enum class TriggerSource : std::uint8_t {
    Beat,           // every `everyN`th musical beat of the offline beat tracker, from beat `offset`
    Onset,          // a peak-picked onset whose strength is at least `threshold`
    MusicEvent,     // a musical event (`drop`, `impact`, `build`, `downbeat`, ...) by `name`
    TimelineMarker, // a marker of the sequence (a cue, a section label, a beat marker) by `name`
    Repeat,         // `phase`, `phase + period`, `phase + 2 period`, ... on the transport clock
    Proximity,      // the owner coming within `radius` metres of the entity `entity` (HIST-recorded)
    Signal,         // ADR-1061: an EVENT signal of the bus, `name`, whose strength reaches `threshold`: derived
                    // from the piece where the signal is a function of it, recorded from the bus live
};
[[nodiscard]] const char* triggerSourceName(TriggerSource s);
[[nodiscard]] std::optional<TriggerSource> triggerSourceFromName(std::string_view name);

struct Trigger {
    TriggerSource source = TriggerSource::Beat;
    int everyN = 1;          // Beat: fire on every Nth beat...
    int offset = 0;          // ...counting from this musical beat (0 = beat 1 of bar 1, ADR-896:
                             // the beat `beat.count` reads 0 on and `music.downbeat` fires on)
    float threshold = 1.0f;  // Onset: the onset strength (flux over its adaptive threshold) to reach;
                             // Signal: the event's strength to reach (0 when the file leaves it out)
    std::string name;        // MusicEvent: the event's name; TimelineMarker: the marker's name; Signal: the
                             // bus signal's name (`response.onset`, `notes.noteOn`, `role.drums.onset`, ...)
    double period = 2.0;     // Repeat: seconds between firings
    double phase = 0.0;      // Repeat: the first firing
    std::string entity;      // Proximity: the other entity
    float radius = 5.0f;     // Proximity: metres between the two node origins that counts as "near"
    [[nodiscard]] Result<void> validate() const;
    [[nodiscard]] bool operator==(const Trigger&) const = default;
};

struct Timing {
    double delay = 0.0;      // seconds after activation before the front starts
    double lifetime = 0.0;   // seconds the effect lives; 0 = as long as its activation lasts
    double fadeIn = 0.35;
    double fadeOut = 0.9;
    double windowStart = 0.0;    // Activation::Window
    double windowSeconds = 6.0;  // Activation::Window
    // Restart the front every this many seconds while the activation holds. 0 = one pass. What makes
    // a hero pulse a *pulse* rather than a single expanding ring -- and what a beat route modulates
    // when somebody wants one ring per bar.
    double repeatSeconds = 0.0;
    // Activation::Trigger only: what fires it. Serialised as the instance's `trigger` block, and only
    // when the activation is Trigger (effect_instance.cpp).
    Trigger trigger;
    [[nodiscard]] Result<void> validate() const;
};


// One span of the director's cut, flattened to what an effect needs to know. Baked from an
// `app::Sequence` when the camera is directed (ADR-075) and empty otherwise, in which case
// `CameraTravel` and `HeroFocus` effects simply never activate -- which is the honest answer for a
// camera nobody is directing.
struct ShotSpan {
    double start = 0.0;
    double end = 0.0;
    bool travel = false;     // the camera is moving from one subject to another
    // The camera has landed: this shot is not travelling and it is about something. Deliberately a
    // geometric fact rather than the director's own `Spotlight::emphasis`, which is how much of the
    // *film* a subject owns and is zero for a whole intro. An effect gated on "the camera is on this
    // hero" wants the former. (The span used to carry `emphasis` too, saved and read by nothing;
    // ADR-922 cut it.)
    bool spotlight = false;
    std::string subject;     // who the shot is about
    glm::vec3 subjectPosition{0.0f};
    float subjectRadius = 1.0f;
    std::string handoff;     // for a travel shot, who it is going to
    glm::vec3 handoffPosition{0.0f};
};

// The activation window an effect is inside at `seconds`, or nothing.
//
// Exported rather than kept private because ADR-230's atmospheric effects reuse `Activation` and
// `Timing` outright, and two copies of the gating rule would be two places for "why did my effect
// not fire" to have different answers.
struct ActivationWindow {
    double start = 0.0;
    double end = 0.0;
    const ShotSpan* span = nullptr;
};

// `followsFocus` is a source that rides whatever the cut is spotlighting (ADR-207's
// `SourceKind::FocusHero`); `subject` names the one hero a `HeroFocus` effect fires for, empty
// meaning any. Both are ignored by every activation except `HeroFocus`.
[[nodiscard]] std::optional<ActivationWindow> resolveActivationWindow(
    Activation activation, const Timing& timing, double seconds, std::span<const ShotSpan> shots,
    bool followsFocus = true, std::string_view subject = {});

// The same, for every activation INCLUDING `Trigger`, which needs the context's trigger clock: the
// window of a trigger is [t0, t0 + lifetime) for the latest event t0 <= ctx.seconds (unbounded when
// the lifetime is 0). The overload above cannot see events, and answers "not active" for a Trigger
// activation. `owner` is the owner's node name, which a `Proximity` trigger measures from.
[[nodiscard]] std::optional<ActivationWindow> resolveActivationWindow(
    Activation activation, const Timing& timing, const EffectContext& ctx, bool followsFocus,
    std::string_view subject, std::string_view owner);

// The ramp both effect families fade with: a smoothstep over `width` seconds, guarding the
// degenerate width that would otherwise divide by zero and put a hard edge exactly where §7 of
// ADR-207's brief forbids one.
[[nodiscard]] float envelopeRamp(float x, float width);

// Delay, fade-in, lifetime and fade-out multiplied together; 0 when the effect is not alive at
// `local` seconds into its window. `windowLength` is the activation's own length, which is what a
// `lifetime` of 0 means "as long as".
[[nodiscard]] float timingEnvelope(const Timing& timing, double local, double windowLength);

// Where the world's nodes are. An interface rather than a std::function so resolution allocates
// nothing: the engine counts allocations per frame and a lambda capture in this path would show up.
// ADR-703. What an entity-owned effect can learn about the node it is attached to, as DRAWN this
// frame (the last flattening -- not the parameter finals, which are reset at the top of a frame).
// `firstEntity`/`entityCount` is the node's range in `scene::Scene::entities`, which is how a
// material-lane effect (FXL) finds the draws to modify and a distortion finds the depth to exclude.
struct NodeView {
    glm::mat4 world{1.0f};          // the node's world matrix
    glm::vec3 boundsMin{0.0f};      // world-space AABB of the node's drawn meshes...
    glm::vec3 boundsMax{0.0f};
    bool hasBounds = false;         // ...when it has any (a light or an empty node has none)
    std::uint32_t firstEntity = 0;  // range in scene.entities
    std::uint32_t entityCount = 0;
    // ADR-703: a procedural node (one placed asset such as Glowmere's `visitor` saucer, or a scatter
    // layer) draws through `scene.procedurals` rather than entities: its range there, the asset and
    // its other material parts. Zero count for a node that has none.
    std::uint32_t firstProcedural = 0;
    std::uint32_t proceduralCount = 0;
    // ADR-983: whether the node is drawn at all this frame -- it and every ancestor visible, as the
    // last flattening had them. A hidden node still has a transform and bounds; a field that bends
    // the view AROUND its owner (Space Warp, Gravitational Lens, Heat Shimmer, a Velocity
    // Distortion's wake) bends it around nothing when the owner is hidden, so those draw none.
    bool visible = true;
};

// Wave 3 (phase 2). What a Light-owned effect can learn about its light, as the frame places it: an
// authored light by its stable id (ADR-278), carried by its node when it rides one. A Light Beam
// matches a spot's cone; a Halo stands at the light.
struct LightView {
    glm::vec3 position{0.0f};
    glm::vec3 direction{0.0f, -1.0f, 0.0f}; // unit, the way the light travels
    glm::vec3 color{1.0f};
    float intensity = 0.0f;   // candela (point, spot); 0 while its node is hidden or it is disabled
    float range = 0.0f;       // metres; 0 = unbounded
    float outerCone = 0.0f;   // radians, half-angle; 0 for a light that is not a spot
    float innerCone = 0.0f;
    bool spot = false;
    bool directional = false; // no position worth standing at
};

class EffectSceneQuery {
public:
    // Wave 3 (phase 2). The light an effect is attached to, by its id. Optional like `nodeView`.
    [[nodiscard]] virtual bool lightView(std::string_view id, LightView& out) const { (void)id; (void)out; return false; }
    virtual ~EffectSceneQuery() = default;
    // World position of the node named `name`, or false when there is no such node.
    [[nodiscard]] virtual bool nodePosition(std::string_view name, glm::vec3& out) const = 0;
    // The node's forward axis in world space, for DirectionMode::SourceForward. Optional: a scene
    // that cannot answer returns false and the direction falls back to the next mode in the chain.
    [[nodiscard]] virtual bool nodeForward(std::string_view name, glm::vec3& out) const { (void)name; (void)out; return false; }
    // ADR-703. The drawn view of a node (see `NodeView`). Optional like `nodeForward`: false when
    // there is no such node or nothing has been flattened yet.
    [[nodiscard]] virtual bool nodeView(std::string_view name, NodeView& out) const { (void)name; (void)out; return false; }
    // ADR-703. The node's velocity in metres per second, deterministic under seek (a function of the
    // simulation steps, not of wall-clock frame deltas). Optional: false when unknown.
    [[nodiscard]] virtual bool nodeVelocity(std::string_view name, glm::vec3& out) const { (void)name; (void)out; return false; }
    // ADR-983. The earliest instant the node's CURRENT placement reaches back to (ADR-911: a body put
    // somewhere -- a hidden craft shown at its entry point -- does not continue the path it had
    // before), within the history held. A reader of the node's past (a wake laid along the path)
    // reads no further back than this. Optional: false when unknown, and the reader then reads
    // whatever `nodeDrawnPosition` answers.
    [[nodiscard]] virtual bool nodePlacedSince(std::string_view name, double& out) const { (void)name; (void)out; return false; }
    // Wave 2. Where the node's origin was DRAWN at an earlier instant `t`: HIST's sample there (which
    // is the pre-offset, simulated path -- that is what keeps it exact under seek) with the node's
    // XFORM offset re-applied as it was at `t`. What a Trail's body must follow so that it meets the
    // head on an orbiting or bobbing owner. Optional: false when the node has no sample at `t`.
    [[nodiscard]] virtual bool nodeDrawnPosition(std::string_view name, double t, glm::vec3& out) const {
        (void)name; (void)t; (void)out; return false;
    }
    // ADR-1662. A terrain node's feature polyline by name (the points the terrain samples, in the node's
    // space) and the node's world transform, for a PathWave. The span stays valid for the frame. Optional:
    // false when there is no such node or feature.
    [[nodiscard]] virtual bool featurePath(std::string_view node, std::string_view feature,
                                           std::span<const glm::vec3>& points, glm::mat4& transform) const {
        (void)node; (void)feature; (void)points; (void)transform; return false;
    }
};

// Everything an effect may read on a frame, for every type (ADR-702 merged ADR-207's and ADR-230's
// two contexts, which overlapped in the clock, the camera and the cut). All of it is a function of
// the transport second, which is what keeps an offline render of second N equal to a realtime
// playthrough of second N (ADR-091).
struct EffectContext {
    double seconds = 0.0;             // the transport clock, and the only clock
    glm::vec3 cameraPosition{0.0f};
    glm::vec3 cameraTarget{0.0f, 0.0f, -1.0f};
    glm::vec3 cameraForward{0.0f, 0.0f, -1.0f};
    // Metres per second, as a finite difference **in timeline seconds**: taking it from the frame
    // delta would make a travel beam point somewhere different at 30 fps than at 120.
    glm::vec3 cameraVelocity{0.0f};
    std::span<const ShotSpan> shots;
    std::span<const HeroPoint> heroes;
    const EffectSceneQuery* scene = nullptr;
    // ADR-230's one deliberate exception to "audio arrives through a route": an aurora's curtain is
    // shaped by a spectrum, which a scalar route cannot carry. Filled from the same analysis frame
    // every other consumer reads.
    std::span<const float> spectrum;
    const fields::FieldBus* fieldBus = nullptr; // ADR-420 §68
    // Wave 2 (TRIGGER). The event times every type may ask for, through one pure function
    // (`TriggerClock::lastTriggers`). Null when the host has none, in which case a Trigger-activated
    // effect is dormant -- the honest answer for a context nobody bound events to.
    const TriggerClock* triggers = nullptr;
    // ADR-3462: how strong each lightning stroke of the scene may be (flash_limit.hpp). The frame builders fill
    // it in from the effects they are given; null outside them.
    const FlashSchedule* flashes = nullptr;
};

} // namespace avgen::world
