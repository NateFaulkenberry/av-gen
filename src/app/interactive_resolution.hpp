#pragma once

// Adaptive render scale for the editor viewport (interactive-performance pass, §15-§17).
//
// ---- the problem this exists for -----------------------------------------------------------------
//
// The editor renders the world into the canvas at the display's *backing scale*, so a maximised
// window on a Retina screen asks for several times the pixel count any benchmark quotes
// (`docs/application-performance.md` §7, and the log line `application.cpp` prints at frame 60).
// On `tests/fixtures/landscape/glowmere-valley-2-multicam.json` that is single-digit frames per second, and
// the lever that fixes it -- ADR-084's `canvasRenderScale` -- has been a manual slider in Settings
// since it was built. A previous session diagnosed exactly this on Tree of Life and filed it as
// "awaiting the owner". A quality lever nobody touches is not a quality lever.
//
// ---- what was measured, and why the controller has the shape it does ------------------------------
//
// `tools/resolution_sweep.sh` on the multicam film, 2068x1326 down to 724x464, minima over repeats
// under `tools/gpu-lock.sh` (ADR-170). The GPU frame is very close to **affine in pixel count**:
//
//     GPU ms  =  4.63 ms  +  8.45 ms per megapixel        (Apple M2 Max, release, 3 repeats)
//
// A least-squares fit over the five points from 2.74 down to 0.69 Mpx has a maximum residual of
// **0.24 ms**, which is smaller than the spread between repeats at any one point. Two things
// follow.
//
// **ADR-137's prior is wrong in this range and this is what replaces it.** That ADR deferred
// dynamic resolution behind a measurement that the scene pass is "only 44% resolution-dependent",
// taken at 640x400 against 1280x800. Between 2.74 and 1.38 Mpx -- the range an editor canvas
// actually lives in -- the local log-log slope is **0.80**, not 0.44. The old number is not wrong
// about where it was taken: below about 1 Mpx the affine law's fixed term dominates and the slope
// collapses, which is exactly the 44% region. It was measured in the part of the curve the editor
// never visits.
//
// **The fixed 4.5 ms is the floor and the ladder stops above it.** Scaling past the point where the
// fixed term dominates spends image quality and buys nothing, so the ladder's lowest rung is 0.5
// (a quarter of the pixels) and not ADR-084's 0.25.
//
// ---- the control law -----------------------------------------------------------------------------
//
// A short ladder of rungs, one decision per dwell period, and a deliberately *pessimistic*
// prediction: the next rung's cost is estimated with the naive proportional model
// (`cost * pixelRatio`), which the affine law says always **under**-estimates the saving. So the
// controller never drops further than the evidence supports; when one step is not enough it takes
// another at the next decision. Downward it may take up to two rungs at once, because a person at
// 5 fps should not wait eight seconds for the ladder to walk down. Upward it takes one rung and
// only when the higher rung is predicted to fit with margin, which is what stops it oscillating
// across the budget.
//
// ---- §33/§34: this changes presentation and nothing else -------------------------------------------
//
// The rung is applied as `QualitySettings::renderScale` (ADR-137): the scene renders into a smaller
// HDR target and the tonemap filters it up into the output the canvas asked for. Authoritative
// scene state, parameters, the timeline and the flattened `scene::Scene` are untouched -- the
// renderer reads them and does not write back. An offline render cannot see this at all: the
// Offline tier pins `renderScale = 1.0` and `QualityPolicy::assertOfflineIsUncompromised()` is the
// test that says so. The controller is only ever driven from the live editor's frame loop, and
// `RenderJob` sizes its own targets from `RenderSettings`.
//
// One consequence is load-bearing and is the reason `SceneRenderer::resize` was split: a rung
// change reallocates the render targets, and until this pass that reallocation also reset the
// particle pools. A presentation change that throws away thirty seconds of simulation is not a
// presentation change. `resetScreenHistory()` is the narrower reset resize now uses.

// ---- ADR-1080..1089: the LIVE quality ladder ------------------------------------------------------
//
// The controller above was one lever (the render scale) aimed at one constant (16.67 ms). The live
// quality work (`docs/live-quality/00-brief.md`) keeps its law -- the median of the last 20 GPU
// samples, a dwell between decisions, up to two rungs down at once, one rung up only with margin,
// and the CPU-bound hold -- and changes three things about what it moves and what it aims at:
//
//  * **The budget comes from a target frame rate** the performer picks (30, 60, 90 or 120 fps), with 12%
//    headroom, in one function: `liveBudget()` (ADR-1080). It never reads the display's refresh rate:
//    that is where the picture is shown, not what the performer asked for.
//  * **A rung is a bundle of existing `QualitySettings` fields**, not just a scale: the render scale,
//    the volume march's resolution and step scale, motion blur, depth of field and the shadow
//    cascades and atlas (ADR-1083). Five named levels -- Ultra, High, Medium, Low, Emergency -- so a
//    performer can be told which one is in force in a word.
//  * **The order the levers engage in is the project's** (`live.qualityStrategy`, ADR-1084): pixel-
//    bound scenes give up resolution first, scenes whose cost is fixed give up effects first. One
//    table per strategy, chosen by data; no scene is named anywhere in code.
//
// And one thing about how it climbs back (ADR-1085): a rung that only switches effects back on has
// no pixel ratio to predict its cost by, so the controller remembers the cost ratio it *measured*
// across each step on the way down and uses it on the way up, and it climbs only after the frame
// has fit comfortably for a sustained stretch (`raiseHoldFrames`), not after one good window.
//
// ---- ADR-1362: paced to the target, misses decide ---------------------------------------------------------------
//
// With ADR-1107's frame cap on, the GPU idles part of every frame and its clock governor slows it until the busy time
// fills most of the period: THE RIFT LIVE at 30 fps read 24-26 ms at High and 29-30 ms at Emergency, every frame on
// time. Measured that way the span reads the clock, not the level, and the law above walked a scene that held High
// down to Low or Emergency on noise. So while the loop is paced (`setPacing`), the decision is taken on what the
// viewer sees: a level goes down when its frames miss their deadlines (`missesToDrop` in `missWindowFrames`, each
// with a GPU span near it that reached the period, so the main thread's late frames and a lone GPU stall do not
// count), and up -- one level, after the same dwell and hold -- when none has missed; a raise
// that then misses comes back down, and every level left on its misses waits twice as long (up to 16x) before it is
// tried again. Not paced (the cap off, or a target above the refresh), nothing changes.
//
// LIVE only. `RenderJob` and the headless runner never construct this, and the Offline tier's
// promise (`QualityPolicy::assertOfflineIsUncompromised`) includes the two effect gates this adds.

#include "rendering/render_quality.hpp"
#include "scene/detail_limits.hpp"

#include <array>
#include <map>
#include <cstdint>
#include <optional>
#include <span>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::app {

// ---- the budget (ADR-1080) ---------------------------------------------------------------------------

// The one place the live frame budget is calculated. `targetFps` is the performer's choice; the GPU
// budget the controller aims at is the frame it implies minus `kLiveBudgetHeadroom`, which leaves
// room for the work the GPU timestamps do not cover (the UI, the projector's copy, the compositor)
// and for the noise a median of twenty frames still carries.
inline constexpr double kLiveBudgetHeadroom = 0.12;
inline constexpr int kLiveTargetFpsMin = 24;
inline constexpr int kLiveTargetFpsMax = 240;
// The targets the Live and Settings panels offer (30 since ADR-1341: a heavy scene held steady at 30 rather than
// lowered to Emergency chasing 60). Any value in [min, max] loads from a settings file.
inline constexpr std::array<int, 4> kLiveTargetChoices{30, 60, 90, 120};

struct LiveBudget {
    double targetFps = 60.0;
    double targetFrameMs = 1000.0 / 60.0;
    double qualityBudgetMs = 1000.0 / 60.0 * (1.0 - kLiveBudgetHeadroom);
};

[[nodiscard]] constexpr LiveBudget liveBudget(double targetFps) {
    const double fps = targetFps < kLiveTargetFpsMin   ? static_cast<double>(kLiveTargetFpsMin)
                       : targetFps > kLiveTargetFpsMax ? static_cast<double>(kLiveTargetFpsMax)
                                                       : targetFps;
    const double frame = 1000.0 / fps;
    return {fps, frame, frame * (1.0 - kLiveBudgetHeadroom)};
}

// ---- the frame cap (ADR-1107) -------------------------------------------------------------------------

// The period the live loop is paced to, in milliseconds; 0 means no cap. Uncapped, a GPU that finishes in
// 13 ms presents whenever it is done and Fifo lands those frames on alternate 9 and 25 ms intervals; capped,
// they land on a steady cadence. With the display's refresh known the period is a whole number of vsyncs,
// the most that is still at least the target rate (60 on 120 Hz: every 2nd vsync; 60 on 144 Hz: every 2nd,
// 72 fps, rather than an uneven 2-3 alternation). A target above the refresh is not capped: the display
// is already the lower ceiling. A target equal to it is: measured on this machine, Fifo through the editor
// and the projection window does not hold the loop at the refresh (72 fps mean on a 60 Hz display).
// Unknown refresh: the target's own period.
[[nodiscard]] double liveFrameCapPeriodMs(bool enabled, double targetFps, double refreshHz);

// One step of the pacer: how long to wait now, and the next deadline. Deadlines advance on a fixed grid, so
// a wake-up that oversleeps does not lengthen the next period; a frame later than half a period restarts
// the grid from now instead of bursting to catch up. `deadlineMs <= 0` is the first frame (no wait).
struct LivePaceStep {
    double waitMs = 0.0;
    double nextDeadlineMs = 0.0;
};
[[nodiscard]] LivePaceStep livePaceStep(double nowMs, double deadlineMs, double periodMs);

// ADR-1609: vsync-aware pacing. Under Fifo a frame is shown at the first vsync after its GPU finishes, so with the
// grid's phase left where it fell a frame waited a uniform 0-1 refresh for it (8.3 ms on average at 60 Hz) after its
// GPU was done. The grid's phase is slewed instead so that a frame's start + its lead (start -> GPU end, with margin)
// lands just before a vsync. Only the phase moves, by at most `maxStepMs` a frame, so the period, the grid and the
// controller's miss logic (ADR-1107/1362) are as they were: an interval changes by a fraction of a millisecond.
//
// `deadlineMs` is the next frame's start, `vsyncMs` any vsync (on the same clock), `refreshMs` the display's period.
// Returns the shift to add to the deadline: the smaller of "later, so the end lands on the next vsync" and "earlier, so
// it lands on the one before", clamped to +-maxStepMs. 0 when an input is unknown.
[[nodiscard]] double liveVsyncShiftMs(double deadlineMs, double leadMs, double vsyncMs, double refreshMs,
                                      double maxStepMs);

// ADR-1609: a frame's lead, start -> GPU end: the CPU's start -> submit plus the GPU span, as the 95th percentile of the
// recent frames plus a margin, so the occasional slow frame still finishes before its vsync rather than one later.
class LiveLeadEstimate {
public:
    static constexpr std::size_t kFrames = 60;
    static constexpr double kMarginMs = 2.0; // and the compositor's own deadline, which nothing here can see
    void add(double submitOffsetMs, double gpuSpanMs);
    void reset() { count_ = 0; next_ = 0; }
    [[nodiscard]] bool ready() const { return count_ >= 15; }
    // The 95th percentile of the recent leads + kMarginMs; 0 until ready.
    [[nodiscard]] double leadMs() const;

private:
    std::array<double, kFrames> leads_{};
    std::size_t count_ = 0;
    std::size_t next_ = 0;
};

// ---- the ladder (ADR-1083, ADR-1084) -------------------------------------------------------------------

enum class LiveQualityLevel : std::uint8_t { Ultra, High, Medium, Low, Emergency };
inline constexpr std::size_t kLiveQualityLevels = 5;

// ADR-3191: the ceiling a ladder level puts on a placed volume's shadow march (steps a sample). Ultra is the tier's own.
[[nodiscard]] constexpr std::uint32_t liveVolumeShadowStepsCeiling(LiveQualityLevel level) {
    switch (level) {
    case LiveQualityLevel::Ultra: return 8;
    case LiveQualityLevel::High: return 4;
    case LiveQualityLevel::Medium: return 2;
    case LiveQualityLevel::Low:
    case LiveQualityLevel::Emergency: return 0;
    }
    return 0;
}

[[nodiscard]] constexpr const char* liveQualityLevelName(LiveQualityLevel level) {
    switch (level) {
    case LiveQualityLevel::Ultra: return "Ultra";
    case LiveQualityLevel::High: return "High";
    case LiveQualityLevel::Medium: return "Medium";
    case LiveQualityLevel::Low: return "Low";
    case LiveQualityLevel::Emergency: return "Emergency";
    }
    return "Ultra";
}
// Lower-case tokens for settings files and the command line ("ultra" .. "emergency"). Header-only
// (like the rest of the names here) because the settings and project code that read them is also
// compiled into tools that do not link the controller.
[[nodiscard]] constexpr std::string_view liveQualityLevelToken(LiveQualityLevel level) {
    switch (level) {
    case LiveQualityLevel::Ultra: return "ultra";
    case LiveQualityLevel::High: return "high";
    case LiveQualityLevel::Medium: return "medium";
    case LiveQualityLevel::Low: return "low";
    case LiveQualityLevel::Emergency: return "emergency";
    }
    return "ultra";
}
[[nodiscard]] constexpr std::optional<LiveQualityLevel> liveQualityLevelFromToken(std::string_view token) {
    for (std::size_t i = 0; i < kLiveQualityLevels; ++i) {
        if (token == liveQualityLevelToken(static_cast<LiveQualityLevel>(i))) {
            return static_cast<LiveQualityLevel>(i);
        }
    }
    return std::nullopt;
}

// Which lever a project gives up first. Project data (`live.qualityStrategy`), never inferred from a
// scene's name.
enum class LiveQualityStrategy : std::uint8_t {
    Balanced,        // resolution and the volume march together, then motion blur (the default)
    ResolutionFirst, // pixel-bound scenes (an SDF march, a volume): resolution carries the ladder
    EffectsFirst,    // scenes with a large fixed cost: effects go before the picture gets soft
};
[[nodiscard]] constexpr std::string_view liveQualityStrategyToken(LiveQualityStrategy strategy) {
    switch (strategy) {
    case LiveQualityStrategy::Balanced: return "balanced";
    case LiveQualityStrategy::ResolutionFirst: return "resolution_first";
    case LiveQualityStrategy::EffectsFirst: return "effects_first";
    }
    return "balanced";
}
[[nodiscard]] constexpr std::optional<LiveQualityStrategy> liveQualityStrategyFromToken(std::string_view token) {
    for (const auto s : {LiveQualityStrategy::Balanced, LiveQualityStrategy::ResolutionFirst,
                         LiveQualityStrategy::EffectsFirst}) {
        if (token == liveQualityStrategyToken(s)) {
            return s;
        }
    }
    return std::nullopt;
}
// Plain words for the Live panel ("resolution first").
[[nodiscard]] constexpr const char* liveQualityStrategyLabel(LiveQualityStrategy strategy) {
    switch (strategy) {
    case LiveQualityStrategy::Balanced: return "balanced";
    case LiveQualityStrategy::ResolutionFirst: return "resolution first";
    case LiveQualityStrategy::EffectsFirst: return "effects first";
    }
    return "balanced";
}

// One rung: the values it allows, as ceilings on the live tier's own. A rung never *raises* a
// setting above what the tier (and any quality arm) asked for -- `applyLiveRung` takes the minimum --
// so Ultra is exactly the tier, and a rung's reductions are the only difference a performer sees.
struct LiveQualityRung {
    LiveQualityLevel level = LiveQualityLevel::Ultra;
    float renderScale = 1.0f;            // QualitySettings::renderScale (clamped up to the floor)
    float volumeResolutionScale = 1.0f;  // ceiling on QualitySettings::volumeResolutionScale
    float volumeStepScale = 1.0f;        // ceiling on QualitySettings::volumeStepScale
    bool motionBlur = true;              // QualitySettings::motionBlur
    bool depthOfField = true;            // QualitySettings::depthOfField
    std::uint32_t cascadeCount = 4;      // ceiling on QualitySettings::cascadeCount
    std::uint32_t shadowResolution = 4096; // ceiling on QualitySettings::shadowResolution
    bool reducedShadowFiltering = false; // the Preview tier's filtering: no PCSS, 6 PCF taps
    // ADR-1094..1098 (Stage 2's levers). Ceilings like the rest: each only ever lowers the base's own value. Heroes are
    // exempt from all of them in the renderer (ADR-1097).
    float lodBias = 1.0f;               // floor on QualitySettings::lodBias (higher = coarser)
    float drawDistanceScale = 1.0f;     // ceiling on QualitySettings::drawDistanceScale
    float shadowCasterMinPixels = 0.0f; // floor on QualitySettings::shadowCasterMinPixels
    float postEffectQuality = 1.0f;   // ceiling on QualitySettings::postEffectQuality
    float particleCullDistance = 0.0f;  // QualitySettings::particleCullDistance (0 = none; the nearer limit wins)
    float particleSpawnScale = 1.0f;    // ceiling on QualitySettings::particleSpawnScale
    std::uint32_t sdfShadowScale = 1;   // ADR-1165: floor on QualitySettings::sdfShadowScale (higher = coarser)
    std::uint32_t astralTier = 0;       // ADR-1222: floor on QualitySettings::astralTier (higher = fewer particles)
    bool refraction = true;             // ADR-1603: QualitySettings::refraction (off: refractive surfaces opaque)
    float waterSsrScale = 1.0f;         // ADR-1603: ceiling on QualitySettings::waterSsrScale (0 = no water SSR)
    bool refractionDispersion = true;   // ADR-1640: QualitySettings::refractionDispersion (off: the single read)
    float auroraStepScale = 1.0f;       // ADR-1651: ceiling on QualitySettings::auroraStepScale (the ribbons' planes)
    // ADR-2134: ceilings on QualitySettings' cloud march levers (resolution, view steps, light taps, erosion octaves)
    float cloudResolutionScale = 1.0f;
    float cloudStepScale = 1.0f;
    float cloudLightStepScale = 1.0f;
    std::uint32_t cloudErosionOctaves = 3;
    // ADR-1816: QualitySettings::contactShadows (off: no screen-space contact march). Ultra and High keep it.
    bool contactShadows = true;
    // ADR-1820: QualitySettings::glossySsr (off: a scene's glossy reflections fall back to the environment). Ultra and
    // High keep it.
    bool glossySsr = true;
    [[nodiscard]] bool operator==(const LiveQualityRung&) const = default;
};

using LiveQualityLadder = std::array<LiveQualityRung, kLiveQualityLevels>;
[[nodiscard]] const LiveQualityLadder& liveQualityLadder(LiveQualityStrategy strategy);

// ---- ADR-1105: a degradation priority, as data ----------------------------------------------------------------------
//
// The brief's §4.3: the order in which lever groups are given up, configurable. A project may name an ordered list of
// groups (`live.priority`); the ladder is then built from it: High gives up the first group a little, Medium the first
// fully and the second a little, Low the first two fully and the next two a little, Emergency everything named fully.
// A group the list does not name is only touched at Emergency, a little -- so "resolution", left out, keeps the output
// sharp until the last level. Groups: particles, shadows, volumes, post, lod, resolution.
inline constexpr std::array<std::string_view, 6> kLeverGroups{"particles", "shadows", "volumes", "post", "lod",
                                                             "resolution"};
// Empty `error` and a ladder, or an error naming the bad entry.
[[nodiscard]] std::optional<LiveQualityLadder> ladderFromPriority(const std::vector<std::string>& groups,
                                                                  std::string& error);

// ---- ADR-1101: an optimization's lever, as a ceiling the project keeps ---------------------------------------------
// Applies an A/B lever's reduction (`volumequarter`, `castercull`, ...) to a ceiling rung. False for a lever that has no
// ceiling form (a diagnostic arm such as `noprograms`, or a pass arm).
[[nodiscard]] bool applyLeverToCeiling(LiveQualityRung& ceiling, std::string_view lever);
// The ceiling's JSON: only the fields that differ from a neutral rung. And back (unknown keys are an error).
[[nodiscard]] std::string ceilingJsonText(const LiveQualityRung& ceiling);
[[nodiscard]] std::optional<LiveQualityRung> ceilingFromJsonText(const std::string& text, std::string& error);
// The ceiling applied to settings, like a profile.
[[nodiscard]] rendering::QualitySettings applyCeiling(const rendering::QualitySettings& q, const LiveQualityRung& c);

// The lowest render scale any ladder uses, and the choices the "lowest adaptive scale" setting
// offers (ADR-1024's floor, extended below 0.5 for pixel-bound scenes, ADR-1083).
inline constexpr float kLiveScaleFloorMin = 0.38f;
inline constexpr std::array<float, 6> kLiveScaleFloorChoices{1.0f, 0.85f, 0.71f, 0.5f, 0.42f, 0.38f};

// `base` with every field the ladder owns set from `rung`: the rung's value where it is lower, the
// base's otherwise; the scale at no less than `scaleFloor`. Fields the ladder does not own are
// `current`'s, untouched, so a setting written elsewhere (the live antialiasing floor) survives a
// rung change. Pure; the unit tests and the application share it.
[[nodiscard]] rendering::QualitySettings applyLiveRung(const rendering::QualitySettings& current,
                                                       const rendering::QualitySettings& base,
                                                       const LiveQualityRung& rung, float scaleFloor);

// The detail limits the viewport sets each frame (ADR-186: the checkbox's policy, rebuilt every frame so a project
// load cannot lose it), with the live ladder's CPU-side draw-distance lever (ADR-1094) carried in. The ladder writes
// `distanceScale` only on the frame a rung changes, so a limits value rebuilt from the default every frame held the
// ladder's distance for that one frame and 1.0 for every frame after (ADR-2500). Pure; the tests and the application share it.
[[nodiscard]] scene::DetailLimits viewportDetailLimits(bool liftLimits, float liveDrawDistanceScale);

// The rung as the frame will see it: the scale after the floor.
[[nodiscard]] float effectiveRenderScale(const LiveQualityRung& rung, float scaleFloor);

// ---- ADR-1099: the named profiles, QUALITY / BALANCED / PERFORMANCE ---------------------------------------------------
//
// A profile is a row of the same table family as the ladder's rungs (a `LiveQualityRung` of ceilings), applied to the
// tier BEFORE the ladder: it is the ceiling the live controller works under, so Ultra under PERFORMANCE is the
// PERFORMANCE picture and the five levels go down from there. QUALITY is the tier exactly. Chosen per project
// (`live.profile`), from the Live panel, or with `--live-profile --quality <profile>`.
enum class QualityProfile : std::uint8_t { Quality, Balanced, Performance };
inline constexpr std::size_t kQualityProfiles = 3;
[[nodiscard]] std::string_view qualityProfileToken(QualityProfile profile);
[[nodiscard]] const char* qualityProfileLabel(QualityProfile profile); // "QUALITY", ...
[[nodiscard]] std::optional<QualityProfile> qualityProfileFromToken(std::string_view token);
[[nodiscard]] const LiveQualityRung& qualityProfileCeiling(QualityProfile profile);
// The profile's ceilings applied to `q` (the scale too, which no floor raises).
[[nodiscard]] rendering::QualitySettings applyQualityProfile(const rendering::QualitySettings& q, QualityProfile profile);

// ---- ADR-1100: the project's live block, beyond the strategy (ADR-1084) --------------------------------------------
// `"live": {"qualityStrategy", "profile", "minimumLevel", "priority": [...], "overrides": {...}}`. Every field
// optional and written only when stated, so a project that never chose round-trips unchanged. `overrides` is what the
// Optimize review applies: ceilings the project keeps, never an edit to the scene. There is no project frame-rate
// target (ADR-1360): the Live panel's Target is the one target for every scene, `--live-target` overrides it for a run.
struct LiveProjectSettings {
    std::optional<QualityProfile> profile;
    std::optional<LiveQualityLevel> minimumLevel;
    std::vector<std::string> priority;
    std::optional<LiveQualityRung> overrides;
    [[nodiscard]] bool operator==(const LiveProjectSettings&) const = default;
};

// ---- the controller --------------------------------------------------------------------------------------

struct InteractiveResolutionSettings {
    // Off is the honest default for the *type*; the editor turns it on (see `application.cpp`).
    // Every other consumer of a QualitySettings -- the render job, the benchmark harness, the GPU
    // tests -- gets a controller that does nothing unless somebody asked for one.
    bool enabled = false;
    // The GPU frame time the controller aims at (ADR-1080: `liveBudget(targetFps).qualityBudgetMs`).
    // It is the *GPU* budget, not the wall clock: the wall clock contains costs a quality level
    // cannot touch, and aiming the ladder at them would degrade the picture to punish the CPU (§8).
    double budgetMs = liveBudget(60.0).qualityBudgetMs;
    // The target the budget came from, kept for the status line.
    double targetFps = 60.0;
    // Which ladder (ADR-1084).
    LiveQualityStrategy strategy = LiveQualityStrategy::Balanced;
    // ADR-1105: a ladder built from the project's degradation priority (`live.priority`), used instead of the
    // strategy's table when set. Same five levels, same row type.
    std::optional<LiveQualityLadder> ladder;
    // ADR-1103: the project's hard minimum (`live.minimumLevel`): the controller never goes below this level.
    std::size_t lowestLevel = kLiveQualityLevels - 1;
    // The lowest render scale (ADR-1024's setting). Rungs below it keep their other reductions at
    // this scale, so a raised floor still lets the effects go.
    float scaleFloor = kLiveScaleFloorMin;
    // Frames at a rung before another decision may be taken. A decision costs a render-target
    // reallocation and a screen-space history reset, so decisions have to be rare compared to
    // frames; 30 is half a second at 60 Hz.
    int dwellFrames = 30;
    // The decision is taken on the median of this many recent GPU samples, so one stalled frame
    // (a shader compile, another agent's process) cannot move the rung.
    int windowFrames = 20;
    // Not paced (ADR-1362 decides paced frames on their misses instead):
    // a higher rung must be predicted to fit inside `budgetMs * raiseMargin` ... ADR-1107 raised it from
    // 0.80: at 0.80 the level that would hold a 60 target sat within 20% of the budget and was never climbed
    // back to. A raise that then misses is undone by ADR-1104's probation.
    double raiseMargin = 0.90;
    // ... for this many consecutive frames before the controller climbs (ADR-1085). Two seconds at
    // 60 fps: recovering is the cautious direction, degrading the quick one.
    int raiseHoldFrames = 120;
    // The GPU must be the binding constraint before quality is worth reducing: when the wall clock
    // is much longer than the GPU frame, the frame is waiting on the main thread and a smaller,
    // plainer world buys nothing. "The GPU must be at least this fraction of the wall clock".
    double gpuShareToAct = 0.70;
    // ADR-1362: paced to the target (ADR-1107's cap), the decision is taken on deadline misses, not the GPU span (the
    // clock governor fills the idle part of each frame, so the span reads the clock rather than the level). A level
    // goes down when at least `missesToDrop` of its last `missWindowFrames` frames missed -- three in ten seconds at
    // 30 fps (1%), so a stray hitch is not a reason but a level losing a frame every few seconds is left -- and goes
    // up only after that whole window has been clean.
    int missWindowFrames = 300;
    int missesToDrop = 3;
};

// ADR-3062: the rung a project opens at -- the one it last settled at on this machine (`remembered`, keyed by the project
// file), else Medium. Pure; the application and the unit test share it.
inline constexpr std::size_t kLiveOpeningRungDefault = static_cast<std::size_t>(LiveQualityLevel::Medium);
[[nodiscard]] std::size_t liveOpeningRung(const std::map<std::string, std::size_t>& remembered, const std::string& project);

// Pure decision logic: no GPU, no renderer, no clock of its own. Everything it knows arrives
// through `note()`, which makes it a unit test rather than a benchmark.
class InteractiveResolution {
public:
    struct Decision {
        std::size_t rung = 0;
        bool changed = false;
    };

    void configure(const InteractiveResolutionSettings& s);
    // The ladder in force: the priority-built one when the settings carry it, else the strategy's table.
    [[nodiscard]] const LiveQualityLadder& ladder() const {
        return settings_.ladder ? *settings_.ladder : liveQualityLadder(settings_.strategy);
    }
    // ADR-1103: at the project's minimum and still over the budget, for at least one decision window. Shown as
    // "LIVE TARGET UNSUSTAINABLE"; cleared as soon as a window fits.
    [[nodiscard]] bool unsustainable() const { return unsustainable_; }
    // ADR-2135: true exactly once per controller run (until `reset`) -- the first time it is unsustainable -- so the
    // application can say so in the log once instead of every dwell. A later clear and return does not say it again.
    [[nodiscard]] bool takeUnsustainableNotice();
    [[nodiscard]] const InteractiveResolutionSettings& settings() const { return settings_; }

    // ADR-1362: the frame cap the live loop is paced to (`liveFrameCapPeriodMs`, 0 = not capped) and the display's
    // refresh (0 = unknown), set by the loop before each `note()`. Not settings: the refresh changes with the display
    // the projection is on, and nothing learned is stale when it does.
    struct Pacing {
        double periodMs = 0.0;
        double refreshMs = 0.0;
    };
    void setPacing(double periodMs, double refreshHz) {
        pacing_ = {periodMs > 0.0 ? periodMs : 0.0, refreshHz > 0.0 ? 1000.0 / refreshHz : 0.0};
    }
    [[nodiscard]] const Pacing& pacing() const { return pacing_; }

    // One frame's measurement. `gpuMs < 0` means the GPU timeline had nothing to report (the first
    // frames, or a build without timestamps) and the frame is ignored rather than counted as free.
    Decision note(double gpuMs, double wallMs);

    // The rung in force, its ladder entry, and the scale the frame renders at.
    [[nodiscard]] std::size_t rung() const { return rung_; }
    [[nodiscard]] const LiveQualityRung& current() const { return ladder()[rung_]; }
    [[nodiscard]] LiveQualityLevel level() const { return current().level; }
    [[nodiscard]] float scale() const { return effectiveRenderScale(current(), settings_.scaleFloor); }
    // The GPU cost a decision now would see (-1 before the first sample): the median timestamp span,
    // capped by the mean frame interval (ADR-1085).
    [[nodiscard]] double gpuCostMs() const { return gpuCost(); }
    // Put the ladder back at the top and forget the history and the learned step costs. Used when
    // the controller is switched off, and when the thing being measured changes underneath it (a
    // new project, a new strategy).
    void reset();
    // ADR-3062: the rung `reset` puts the ladder at, and a reset to it now: a project opens at the rung it last held on
    // this machine, or at Medium, and climbs from there -- never at Ultra, whose first frames of a heavy project ran
    // 7-10 s each on the GPU (Neon Dreams, 2026-12-18). Clamped to the ladder and to the project's minimum level.
    void startAt(std::size_t rung);
    [[nodiscard]] std::size_t startRung() const { return startRung_; }
    // ADR-1493: the frame got cheaper underneath the controller (a compiled-materials variant arrived after the
    // interpreter drew the scene's first seconds). The levels it left on the interpreter's misses are no evidence
    // against the new cost, so their backoff and the miss window are forgotten; the level in force is kept, and the
    // climb proceeds at the ordinary hold.
    void forgetBackoff();
    // ADR-3459: while held, no frame is judged: the picture shown is not the scene (the logo before a projection). When
    // it ends, the judging starts with the frames that follow. The level in force and what was learned of it stay.
    void setHeld(bool held);
    [[nodiscard]] bool held() const { return held_; }

    // The cost ratio between rung k-1 and rung k (cost(k-1) / cost(k)) the controller would use to
    // predict a climb from k: measured on the way down when it has been, the prior otherwise.
    [[nodiscard]] double stepRatio(std::size_t k) const;

    // §42-style counters, so a run can say what the controller did rather than be asked to be
    // believed. Counts, not durations, so they survive a contended machine intact (ADR-170).
    struct Stats {
        std::uint64_t drops = 0;        // decisions that lowered the rung
        std::uint64_t raises = 0;       // decisions that raised it
        std::uint64_t framesReduced = 0;// frames rendered below rung 0
        std::uint64_t framesSeen = 0;
        std::uint64_t heldByCpu = 0;    // decisions declined because the GPU was not the binder
        std::uint64_t reverts = 0;      // ADR-1104: raises undone because the next window missed the budget
        std::uint64_t missedDeadlines = 0; // ADR-1362: paced frames that landed a refresh or more late
        std::uint64_t lateNotGpu = 0;      // ADR-1362: ... of which no GPU span came near the period (not acted on)
    };
    // ADR-1362: deadline misses among the level's recent frames (`missWindowFrames`; always 0 when not paced).
    [[nodiscard]] int recentMisses() const;
    // ADR-1600: the misses the level being left had when the last move was decided (recentMisses() restarts at 0 on
    // the new level), and the GPU reading that move was taken on: the drop reason's first half.
    [[nodiscard]] int missesAtLastMove() const { return missesAtLastMove_; }
    [[nodiscard]] double gpuAtLastMove() const { return gpuAtLastMove_; }
    // The late frames that were counted for the last move, oldest first, and why each was held against the GPU: the
    // two numbers alone cannot tell a level that is too heavy from a loop that woke late beside a slow span.
    struct CountedMiss {
        enum class Why : std::uint8_t { SameFrame, FrameBefore, FrameAfter, Stretched };
        double wallMs = 0.0; // the late frame's interval
        double gpuMs = 0.0;  // the GPU span it was counted for
        Why why = Why::SameFrame;
        int framesAgo = 0;   // before the move
    };
    [[nodiscard]] const std::vector<CountedMiss>& countedAtLastMove() const { return countedAtLastMove_; }
    // The frames the level being left had run, and its late frames that were not counted (no full GPU span near them).
    [[nodiscard]] int framesAtLastMove() const { return framesAtLastMove_; }
    [[nodiscard]] std::uint64_t notCountedAtLastMove() const { return notCountedAtLastMove_; }
    // One line for the log: "3 counted of a 33.3 ms period: 50.1 ms, 212 frames ago (GPU 31.0 ms, same frame); ...".
    [[nodiscard]] std::string countedText() const;
    [[nodiscard]] const Stats& stats() const { return stats_; }

private:
    [[nodiscard]] double medianGpu() const;
    [[nodiscard]] double medianWall() const;
    [[nodiscard]] double meanWall() const;
    [[nodiscard]] double gpuCost() const;
    [[nodiscard]] double priorRatio(std::size_t k) const;
    [[nodiscard]] bool missedDeadline(double wallMs) const;
    void noteDeadline(double gpuMs, double wallMs);
    Decision decidePaced(double gpu, bool onProbation, double missedCost);
    // ADR-1362: the level was reached by a raise that has not yet held as long as the raise waited.
    [[nodiscard]] bool onWatch() const {
        return raisedInto_ && atLevel_ < settings_.raiseHoldFrames * holdScale_[rung_];
    }
    void moveTo(std::size_t rung, double medianAtLeave);

    InteractiveResolutionSettings settings_{};
    std::size_t rung_ = 0;
    std::size_t startRung_ = 0; // ADR-3062
    int sinceDecision_ = 0;
    int raiseStreak_ = 0;
    std::array<double, 64> gpu_{};
    bool held_ = false;
    std::array<double, 64> wall_{};
    // ADR-1362: per frame, whether it missed its deadline because of the GPU (paced only), its own ring: longer than
    // the GPU window, and filled even on frames the GPU timeline could not report.
    std::array<std::uint8_t, 512> miss_{};
    std::array<CountedMiss, 512> missNote_{}; // beside miss_, valid where it is set
    std::size_t missCursor_ = 0;
    int atLevel_ = 0;          // frames since the last move
    bool raisedInto_ = false;  // the last move was a raise
    static constexpr int kTransitionFrames = 3;
    int lateWaiting_ = 0;     // a late frame waiting this many more frames for a GPU span to attribute it
    int gpuFullAge_ = 1000;   // frames since a GPU span reached `kGpuFull` of the period
    static constexpr int kAttributeFrames = 5;
    static constexpr double kGpuFull = 1.0;
    static constexpr double kGpuStall = 2.0;
    static constexpr double kStretched = 1.02; // ADR-1363: interval and median span this far past the period
    // ADR-1362: paced, a probe is the only way to learn that a level holds, so a failed one backs off further than
    // ADR-1104's 8x: 16x the hold, about a minute at 30 fps, before the same raise is tried again.
    static constexpr int kPacedMaxHoldScale = 16;
    static constexpr double kClearlyOver = 1.10; // a missing level's span over the period by this much: not marginal
    std::size_t count_ = 0;
    std::size_t cursor_ = 0;
    // ADR-1085: measured cost ratio across step k (rung k-1 -> k), 0 = not measured. Index 0 unused.
    std::array<double, kLiveQualityLevels> measuredRatio_{};
    // The step just taken, waiting for the new rung's window to fill so its ratio can be measured.
    struct Pending {
        std::size_t from = 0;
        std::size_t to = 0;
        double fromMs = 0.0;
        bool active = false;
    };
    Pending pending_{};
    Stats stats_{};
    // ADR-1104: recovery. A raise is on probation until the first decision after it; a miss there reverts it and
    // doubles the hold before the same raise is tried again (up to 8x).
    bool probation_ = false;
    std::array<int, kLiveQualityLevels> holdScale_{1, 1, 1, 1, 1};
    bool unsustainable_ = false;
    bool unsustainableNoticed_ = false; // ADR-2135
    Pacing pacing_{};
    double lateWallMs_ = 0.0;  // the interval of the late frame that waits for a span (lateWaiting_)
    double gpuFullMs_ = 0.0;   // the last span that reached the period
    std::uint64_t lateNotGpuSeen_ = 0; // stats_.lateNotGpu at the last move
    std::vector<CountedMiss> countedAtLastMove_;
    int framesAtLastMove_ = 0;
    std::uint64_t notCountedAtLastMove_ = 0;
    int missesAtLastMove_ = 0;
    double gpuAtLastMove_ = -1.0;
};

} // namespace avgen::app
