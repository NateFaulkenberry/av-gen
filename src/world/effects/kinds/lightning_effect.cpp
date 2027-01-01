// Lightning (Effect Library Wave 3, catalog-energy.md "Lightning"): a discrete strike -- a branching
// channel from the sky (or a thing) to the ground (or a thing), with the temporal structure a real
// strike has, lighting the world while it lasts.
//
// **The strike, as a function of its age** (`age = t - t0`, t0 the event that fired it; no state):
//   1. the stepped LEADER: a dim channel growing from the cloud end over `leader` seconds -- an
//      arc-length reveal of the whole branching bolt, bright at its tips, so branches appear as it passes;
//   2. the RETURN STROKE: the whole channel at full brightness for a twenty-fourth of a second, then
//      most of it gone within ~45 ms and the rest within ~150;
//   3. the RESTRIKE: one more stroke `strokeDuration` later, dimmer, down the MAIN channel only (the
//      branches barely relight, as in a real flash), after a dark gap. Never more: a strike lights up at
//      most twice, and the scene's lightning at most twice in any second (flash_limit.hpp);
//   4. the AFTERGLOW: a faint channel in the glow's colour, breaking into beads over `afterglow` seconds.
// A LIGHTMOD flash (a pool point light a third of the way up the channel) follows the same curve, so
// the valley flickers with the strokes.
//
// **Shape.** BOLT (world/effects/bolt_path): a path crooked at every scale, with branches, keyed by (the
// instance's seed, the strike's own instant) -- so a strike scrubbed to is the strike played to, bit
// for bit -- placed between the endpoints. Level of detail by the strike's size on screen.
//
// **Where.** The Source is what is struck (the owner by default). Without a Target the bolt comes
// down from `height` metres above it, leaning up to `lean` metres, scattered per strike over
// `scatter` metres; with a Target it runs from the Source to the Target (an entity smiting another,
// a sprite shooting upward). A body endpoint is met at its bounds, not its centre.
//
// **Drawn** through RIBBON as two additive strips of lines of light (ADR-3462): the hot core, never
// under 1.5 px, and the glow round it with the lit cloud at the top and the bloom where it
// lands. Depth-tested, fogged, into the emission target so it blooms; camera-only velocity.
//
// **Shadows and sky (ADR-3461).** The flash casts shadows (`castsShadows`) and brightens the sky, clouds, haze and
// ambient light (`skyFlash`) on the strokes' own curve. Both are on unless a scene says otherwise.
//
// **Not here:** snapping a target to the terrain.

#include "world/effects/effect_lights.hpp"
#include "world/effects/flash_limit.hpp"
#include "world/effects/kinds/bolt_rows.hpp"
#include "world/effects/kinds/stored_rows.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::world {
namespace {

using E = EffectInstance;
using namespace bolt_rows;

constexpr EffectField kFields[] = {
    // ---- the bolt ----
    storedFloat("jaggedness", "Jaggedness", 0.26f, 0.0f, 1.0f, 0.05f, 0.5f).main().sec("Bolt")
        .tooltip("How crooked the channel is, at every scale: about 0.1 is calm, 0.26 is a real strike,\n"
                 "0.5 is wild. However high, it never doubles back: no stretch leans more than 37 degrees\n"
                 "off its course."),
    storedFloat("branchProbability", "Branching", 0.55f, 0.0f, 1.0f, 0.0f, 1.0f).main()
        .tooltip("How readily the channel forks: long branches, and fine twigs between them. Forks are\n"
                 "commoner near the cloud."),
    storedFloat("branchDecay", "Branch length", 0.5f, 0.1f, 0.9f, 0.2f, 0.8f).main()
        .tooltip("A branch's length and brightness relative to what it leaves."),
    storedFloat("depth", "Detail", 7.0f, 2.0f, 8.0f, 3.0f, 8.0f).fmt("%.0f").main().clampTo(2.0f, 8.0f)
        .tooltip("Levels of refinement: 7 is 128 segments on the main channel. Lowered automatically\n"
                 "for a strike that is small on screen, and raised by up to 3 for one that is close."),
    storedFloat("height", "Height", 90.0f, 1.0f, 5000.0f, 10.0f, 400.0f).fmt("%.0f m").log().main().floorAt(1.0f)
        .tooltip("Without a Target: how far above the Source the strike comes from. Negative\n"
                 "directions are a Target's job (a Red Sprite shoots up)."),
    storedFloat("lean", "Lean", 18.0f, 0.0f, 5000.0f, 0.0f, 200.0f).fmt("%.0f m").main().floorAt(0.0f)
        .tooltip("Without a Target: how far sideways the cloud end may sit, a different way per strike."),
    storedFloat("scatter", "Scatter", 0.0f, 0.0f, 5000.0f, 0.0f, 300.0f).fmt("%.0f m").main().floorAt(0.0f)
        .tooltip("How far each strike lands from the Source: 0 always hits it, 200 wanders a storm\n"
                 "over a valley."),
    storedColor("coreColor", "Core colour", glm::vec3(0.86f, 0.9f, 1.0f)).main().sec("Light"),
    storedFloat("coreIntensity", "Core brightness", 60.0f, 0.0f, 1000.0f, 0.0f, 200.0f).main().floorAt(0.0f)
        .tooltip("HDR brightness of the white-hot channel (20-200 is lightning)."),
    storedFloat("coreWidth", "Core width", 0.3f, 0.005f, 20.0f, 0.02f, 2.0f).fmt("%.2f m").log().main().floorAt(0.005f)
        .tooltip("Never drawn thinner than 1.5 pixels, so a distant strike is a thread, not dashes, and\n"
                 "held to a fine line when the camera is close. Branches are hair-thin beside it."),
    storedColor("glowColor", "Glow colour", glm::vec3(0.42f, 0.58f, 1.0f)).main(),
    storedFloat("glowIntensity", "Glow brightness", 1.5f, 0.0f, 200.0f, 0.0f, 20.0f).main().floorAt(0.0f),
    storedFloat("glowWidth", "Glow width", 5.0f, 0.05f, 200.0f, 0.2f, 20.0f).fmt("%.1f m").log().main().floorAt(0.05f),
    storedFloat("flashIntensity", "Flash", 20000.0f, 0.0f, 10000000.0f, 0.0f, 200000.0f).main().floorAt(0.0f)
        .tooltip("The strike's light on the world (candela, a pool point light a third of the way up\n"
                 "the channel). 0 draws the bolt without lighting anything."),
    storedFloat("flashRange", "Flash reach", 220.0f, 1.0f, 10000.0f, 20.0f, 1000.0f).fmt("%.0f m").log().sec("Flash").floorAt(1.0f),
    storedFloat("flashFog", "Flash in fog", 0.6f, 0.0f, 1.0f, 0.0f, 1.0f)
        .tooltip("How much the flash lights the volumetric fog."),
    storedBool("castsShadows", "Casts shadows", true).main().sec("Flash")
        .tooltip("The flash throws shadows. The two strongest flashes of a frame cast; any others light without."),
    storedFloat("skyFlash", "Sky flash", 1.0f, 0.0f, 10.0f, 0.0f, 3.0f).main()
        .tooltip("How much the flash brightens the sky, clouds, haze and surrounding light. 0 is none.\n"
                 "A sky painted by a project's own shader layer does not brighten."),
    // ---- the strike's timing ----
    storedFloat("leader", "Leader", 0.07f, 0.0f, 2.0f, 0.0f, 0.3f).fmt("%.2f s").sec("Strike").floorAt(0.0f)
        .tooltip("How long the dim leader takes to grow down before the stroke."),
    storedFloat("restrikes", "Restrikes", 1.0f, 0.0f, 1.0f, 0.0f, 1.0f).fmt("%.0f").clampTo(0.0f, 1.0f)
        .tooltip("1: the channel flashes a second time after a dark gap. 0: one flash. Never more than two\n"
                 "a strike, nor two in any second over all the lightning in the scene: a strike past that\n"
                 "is drawn faint, with a faint light."),
    storedFloat("strokeDuration", "Flicker span", 0.16f, 0.02f, 3.0f, 0.1f, 1.0f).fmt("%.2f s").floorAt(0.02f)
        .tooltip("Seconds from the first flash to the second. Under a tenth the two run together as one."),
    storedFloat("afterglow", "Afterglow", 0.35f, 0.0f, 5.0f, 0.0f, 1.5f).fmt("%.2f s").floorAt(0.0f)
        .tooltip("How long the channel's faint glow lingers after the last flash."),
    storedFloat("seed", "Seed", 1.0f, 0.0f, 100000.0f, 0.0f, 100.0f).fmt("%.0f").floorAt(0.0f)
        .tooltip("A different seed is a different storm; the same seed is the same strikes, always."),
};

constexpr kinds::StoredRows kRows{"lightning", kFields};

// One stroke: full for a twenty-fourth of a second, so a film of 24 frames a second or more always has a
// frame of it at full strength, then most of it gone at once and the rest slower (the current that goes on
// flowing down a channel after its stroke).
constexpr float kStrokeHold = static_cast<float>(kFlashHoldSeconds);
constexpr float kStrokeTau = 0.045f;
constexpr float kStrokeSlowTau = 0.15f;
constexpr float kStrokeSlowShare = 0.2f;

float strokeAt(float a) {
    if (a <= kStrokeHold) {
        return 1.0f;
    }
    const float d = a - kStrokeHold;
    return (1.0f - kStrokeSlowShare) * std::exp(-d / kStrokeTau) + kStrokeSlowShare * std::exp(-d / kStrokeSlowTau);
}

// The strikes an instance draws at once: the brightest of those in the air.
constexpr std::size_t kMaxStrikes = 3;

// ---- the strokes of a strike ------------------------------------------------------------------------

struct Strokes {
    float leader = 0.0f;
    int restrikes = 0;       // 0 or 1: a strike lights its channel at most twice, whatever a setting asks
    float gap = 0.0f;        // from the first stroke to the second
    float afterglow = 0.0f;
    // From the last stroke to dark. A stroke needs a moment to fall even with no afterglow.
    [[nodiscard]] float fall() const { return std::max(afterglow, 0.2f); }
    [[nodiscard]] float seconds() const { return leader + gap * static_cast<float>(restrikes) + fall(); }
    // When stroke `k` of the strike fired at `t0` lands. Its strength is looked up by exactly this number.
    [[nodiscard]] double at(double t0, int k) const {
        return t0 + static_cast<double>(leader) + static_cast<double>(gap) * static_cast<double>(k);
    }
};

Strokes strokesOf(const E& e) {
    Strokes s;
    s.leader = std::max(kRows.f(e, "leader"), 0.0f);
    s.restrikes = std::clamp(static_cast<int>(kRows.f(e, "restrikes") + 0.5f), 0, kMaxFlashesPerWindow - 1);
    s.gap = s.restrikes > 0 ? std::max(kRows.f(e, "strokeDuration"), 0.02f) : 0.0f;
    s.afterglow = std::max(kRows.f(e, "afterglow"), 0.0f);
    return s;
}

// ---- one strike, as a function of its age ----------------------------------------------------------

struct Strike {
    double t0 = 0.0;
    float brightness = 0.0f; // 1 = the return stroke's peak
    float branchGain = 1.0f; // how lit the branches are relative to the main channel
    float cold = 0.0f;       // 0 while it strikes, to 1 at the end of its afterglow
    float reveal = 1e30f;    // the leader's reach, as a fraction of the bolt's full arc length
    float envelope = 1.0f;   // the effect's own fades
    bool live = false;
};

Strike strikeAt(const E& e, const EffectContext& ctx, double t0) {
    Strike s;
    s.t0 = t0;
    const float age = static_cast<float>(ctx.seconds - t0);
    if (age < 0.0f) {
        return s;
    }
    const Strokes strokes = strokesOf(e);
    // How strong the scene's flash limit lets each stroke be (flash_limit.hpp).
    const auto strength = [&](int k) { return ctx.flashes != nullptr ? ctx.flashes->strengthAt(strokes.at(t0, k)) : 1.0f; };
    const float first = strength(0);
    if (age < strokes.leader) {
        const float x = age / strokes.leader;
        s.reveal = x * x * (3.0f - 2.0f * x) * 0.999f + 0.001f;
        s.brightness = (0.12f + 0.1f * x) * first;
        s.branchGain = 1.0f;
        s.live = s.brightness >= 2e-3f;
        return s;
    }
    const float a = age - strokes.leader;
    const float last = strokes.gap * static_cast<float>(strokes.restrikes);
    if (a >= last + strokes.fall()) {
        return s;
    }
    // The strokes' own tails are gone when the afterglow is, so the channel cools once and is dark.
    const float fallen = a > last ? (a - last) / strokes.fall() : 0.0f;
    const float ending = 1.0f - fallen * fallen * fallen * fallen;
    s.cold = fallen;
    const float stroke = first * strokeAt(a) * ending;
    float restroke = 0.0f;
    float strongest = first;
    if (strokes.restrikes > 0 && a >= strokes.gap) {
        // The second stroke is a little weaker than the first, by a per-strike amount.
        const float second = strength(1);
        restroke = second * strokeAt(a - strokes.gap) * ending * 0.8f *
                   (0.75f + 0.25f * boltHash(0x51u, boltEventIndex(t0), 1u, 0u, 1u));
        strongest = std::max(strongest, second);
    }
    // The faint channel between the strokes and after the last one.
    float glow = 0.0f;
    if (a <= last) {
        glow = 0.08f * strongest;
    } else if (strokes.afterglow > 0.0f && a < last + strokes.afterglow) {
        const float x = 1.0f - (a - last) / strokes.afterglow;
        glow = 0.08f * strongest * x * x;
    }
    s.brightness = std::max(stroke + restroke, glow);
    if (s.brightness < 2e-3f) {
        return s;
    }
    // Branches take the first stroke fully and next to nothing of the second, which runs down the channel the
    // first one opened and no other -- unless the first was held back, when the second is the strike.
    const float shared = first < 1.0f ? 1.0f : 0.06f;
    s.branchGain = std::clamp((stroke + shared * restroke + 0.3f * glow) / std::max(s.brightness, 1e-6f), 0.0f, 1.0f);
    s.live = true;
    return s;
}

// The strikes in the air now, newest first. When more are in the air than are drawn, the faintest are left out.
//
// Each triggered strike fades by its own age. One envelope for them all, from the newest event, would put out
// the ones still glowing for as long as the new one waits or fades in: a dark blink nobody asked for.
std::size_t liveStrikes(const E& e, const EffectContext& ctx, std::array<Strike, kMaxStrikes>& out) {
    if (!e.enabled || (e.owner.kind != EffectTarget::World && e.owner.kind != EffectTarget::Entity)) {
        return 0;
    }
    const bool triggered = e.activation == Activation::Trigger;
    float window = 1.0f;
    if (!triggered && !windowEnvelope(e, ctx, window)) {
        return 0;
    }
    std::array<double, 32> times{};
    const std::size_t n = effectEventTimes(e, ctx, times);
    std::size_t live = 0;
    for (std::size_t i = 0; i < n; ++i) {
        Strike s = strikeAt(e, ctx, times[i]);
        s.envelope = triggered ? timingEnvelope(e.timing, ctx.seconds - s.t0, std::numeric_limits<double>::infinity()) : window;
        if (!s.live || !(s.envelope > 1e-4f)) {
            continue;
        }
        if (live < out.size()) {
            out[live++] = s;
            continue;
        }
        const auto faintest = std::min_element(out.begin(), out.end(), [](const Strike& x, const Strike& y) {
            return x.brightness * x.envelope < y.brightness * y.envelope;
        });
        if (faintest->brightness * faintest->envelope < s.brightness * s.envelope) {
            std::move(faintest + 1, out.end(), faintest);
            out.back() = s;
        }
    }
    return live;
}

// Every strike of `e` fired in [from, now], whether or not its window is still open: a strike whose window
// has closed has still flashed.
void firedStrikes(const E& e, const EffectContext& ctx, double from, std::vector<double>& out) {
    static thread_local std::vector<double> events;
    const auto take = [&](const EffectContext& at, auto&& newest) {
        for (std::size_t room = 64;; room *= 2) {
            events.assign(room, 0.0);
            const std::size_t n = newest(at, std::span<double>(events));
            if (n == room && events[n - 1] >= from && room < 8192) {
                continue; // it may have fired more often than that
            }
            for (std::size_t i = 0; i < n; ++i) {
                if (events[i] >= from && events[i] <= ctx.seconds) {
                    out.push_back(events[i]);
                }
            }
            return;
        }
    };
    if (e.activation == Activation::Trigger) {
        if (ctx.triggers == nullptr) {
            return;
        }
        const std::string_view owner =
            e.owner.kind == EffectTarget::Entity ? std::string_view(e.owner.name) : std::string_view();
        take(ctx, [&](const EffectContext& at, std::span<double> into) {
            const std::size_t n = at.triggers->lastTriggers(e.timing.trigger, owner, at.seconds, into);
            for (std::size_t i = 0; i < n; ++i) {
                into[i] += e.timing.delay;
            }
            return n;
        });
        return;
    }
    const auto at = [&](double seconds) {
        EffectContext then = ctx;
        then.seconds = seconds;
        take(then, [&](const EffectContext& c, std::span<double> into) { return effectEventTimes(e, c, into); });
    };
    at(ctx.seconds);
    // And as it was just before each window of it that has closed since.
    const auto closed = [&](double end) {
        if (end > from && end <= ctx.seconds) {
            at(end - 1e-6);
        }
    };
    if (e.activation == Activation::Window) {
        closed(e.timing.windowStart + e.timing.windowSeconds);
    } else if (e.activation != Activation::Always) {
        for (const ShotSpan& shot : ctx.shots) {
            closed(shot.end);
        }
    }
}

// Where strike `index` runs: from its cloud end to the point it lands.
bool placeStrike(const E& e, const EffectContext& ctx, std::uint64_t seed, std::uint32_t index, BoltPlacement& out) {
    Resolved src;
    if (!resolveEndpoint(e, e.wave.source, ctx, src)) {
        return false;
    }
    const float scatter = std::max(kRows.f(e, "scatter"), 0.0f);
    const auto disc = [&](std::uint32_t channel) {
        // A point in the unit disc (square-root radius: even coverage), from the strike's own hashes.
        const float r = std::sqrt(boltHash(seed, index, 0x5ca7u, channel, 0u));
        glm::vec2 d(boltHash(seed, index, 0x5ca7u, channel, 1u) * 2.0f - 1.0f,
                    boltHash(seed, index, 0x5ca7u, channel, 2u) * 2.0f - 1.0f);
        const float l = glm::length(d);
        d = l > 0.05f ? d / l : glm::vec2(1.0f, 0.0f);
        return d * r;
    };
    glm::vec3 top;
    glm::vec3 bottom;
    if (e.wave.hasTarget) {
        Resolved dst;
        if (!resolveEndpoint(e, e.wave.target, ctx, dst)) {
            return false;
        }
        const glm::vec2 j = disc(1u) * scatter;
        top = bodyExit(src, dst.point);
        bottom = bodyExit(dst, src.point) + glm::vec3(j.x, 0.0f, j.y);
    } else {
        const glm::vec2 j = disc(1u) * scatter;
        const glm::vec2 l = disc(2u) * std::max(kRows.f(e, "lean"), 0.0f);
        const float height = std::max(kRows.f(e, "height"), 1.0f);
        const glm::vec3 landing = src.point + glm::vec3(j.x, 0.0f, j.y);
        top = landing + glm::vec3(l.x, height, l.y);
        Resolved struck = src;
        struck.point = landing;
        struck.lo += glm::vec3(j.x, 0.0f, j.y);
        struck.hi += glm::vec3(j.x, 0.0f, j.y);
        bottom = bodyExit(struck, top);
    }
    out.start = top;
    out.end = bottom;
    out.bow = glm::vec3(0.0f);
    return glm::length(out.end - out.start) > 1e-3f;
}

BoltParams shapeOf(const E& e) {
    BoltParams p;
    p.depth = std::clamp(static_cast<int>(kRows.f(e, "depth") + 0.5f), 2, kBoltAuthoredDepth);
    p.jaggedness = std::clamp(kRows.f(e, "jaggedness"), 0.0f, 1.0f);
    p.branchProbability = std::clamp(kRows.f(e, "branchProbability"), 0.0f, 1.0f);
    p.branchDecay = std::clamp(kRows.f(e, "branchDecay"), 0.1f, 0.9f);
    p.generations = 3;
    return p;
}

// ---- where it leaves the cloud, and where it lands ------------------------------------------------

constexpr std::size_t kMaxLamps = 5;

// The light at a strike's two ends, as photographs have it: a strike from the sky lights the cloud it
// leaves from inside, a soft bright patch low in a wider dim one, and where it lands there is a small bright
// bloom with a little lit air round it. Sized by the strike, and a little different each time.
std::size_t strikeLamps(const E& e, const BoltPlacement& p, std::uint64_t seed, std::uint32_t index, float gain,
                        const BoltLook& look, std::array<BoltLamp, kMaxLamps>& out) {
    std::size_t n = 0;
    const float size = p.length();
    if (!(gain > 0.0f) || !(size > 0.0f)) {
        return n;
    }
    const auto vary = [&](std::uint32_t c) { return 0.7f + 0.6f * boltHash(seed, index, 0x1a3bu, c, 0u); };
    // Level, and across the view, so the lens is seen from the side it is flat on.
    const auto add = [&](const glm::vec3& at, float left, float right, float radius, float strength) {
        glm::vec3 side(1.0f, 0.0f, 0.0f);
        const glm::vec2 v(look.eye.x - at.x, look.eye.z - at.z);
        if (const float l = glm::length(v); l > 1e-3f) {
            side = glm::vec3(v.y / l, 0.0f, -v.x / l);
        }
        out[n++] = BoltLamp{at, at - side * (left * size), at + side * (right * size), radius * size, look.glow * (gain * strength)};
    };
    if (!e.wave.hasTarget) {
        const glm::vec3 top = p.start + (p.end - p.start) * 0.025f;
        const float up = 0.03f * size;
        add(top, 0.05f * vary(1u), 0.05f * vary(2u), 0.055f, 0.24f);
        add(top, 0.08f * vary(3u), 0.10f * vary(4u), 0.11f, 0.15f);
        add(top + glm::vec3(0.0f, up, 0.0f), 0.22f * vary(5u), 0.18f * vary(6u), 0.24f, 0.07f);
    }
    add(p.end, 0.006f * vary(7u), 0.006f * vary(8u), 0.011f, 1.2f);
    add(p.end, 0.02f * vary(9u), 0.02f * vary(10u), 0.04f, 0.14f);
    return n;
}

// ---- the producer -----------------------------------------------------------------------------------

EffectStatus emit(const E& e, const EffectContext& ctx, const HistoryBank&, RibbonSink& sink, std::string& reason) {
    std::array<Strike, kMaxStrikes> strikes{};
    const std::size_t n = liveStrikes(e, ctx, strikes);
    if (n == 0) {
        if (const char* waiting = effectTriggerDormancy(e, ctx); waiting != nullptr && reason.empty()) {
            reason.assign(waiting);
        }
        return EffectStatus::Dormant;
    }
    static thread_local std::vector<RibbonLight> scratch;
    const std::uint64_t seed = instanceSeed(e, kRows.f(e, "seed"));
    const BoltParams authored = shapeOf(e);
    const glm::vec3 core = glm::max(kRows.rgb(e, "coreColor"), glm::vec3(0.0f)) * std::max(kRows.f(e, "coreIntensity"), 0.0f);
    const glm::vec3 glow = glm::max(kRows.rgb(e, "glowColor"), glm::vec3(0.0f)) * std::max(kRows.f(e, "glowIntensity"), 0.0f);
    std::size_t drawn = 0;
    std::size_t reduced = 0;
    std::size_t refused = 0;
    // Oldest first, so the newest strike is drawn last (additive: the order changes nothing on screen,
    // but a full budget then refuses the older one).
    for (std::size_t k = n; k-- > 0;) {
        const Strike& s = strikes[k];
        const std::uint32_t index = boltEventIndex(s.t0);
        BoltPlacement placement;
        if (!placeStrike(e, ctx, seed, index, placement)) {
            continue;
        }
        BoltParams params = authored;
        params.depth = boltLodDepth(authored.depth, placement.length(),
                                    chordDistance(placement.start, placement.end, ctx.cameraPosition));
        const BoltPath& path = boltCache().get(params, seed, index);
        BoltLook look;
        const bool leading = s.reveal < 1e29f;
        // The channel's own light falls faster than the light it throws, and goes the colour of its glow as
        // it cools. A leader is a thread with a bright tip, a hundredth of the stroke it opens the way for.
        const float heat = leading ? 0.0f : std::clamp(s.brightness / 0.4f, 0.0f, 1.0f);
        const glm::vec3 cool = glm::max(kRows.rgb(e, "glowColor"), glm::vec3(0.0f)) * std::max(kRows.f(e, "coreIntensity"), 0.0f);
        look.core = glm::mix(cool, core, 0.35f + 0.65f * heat) *
                    (leading ? 0.05f * s.brightness : s.brightness * std::sqrt(s.brightness));
        look.glow = glow * (leading ? 0.25f * s.brightness : s.brightness);
        look.tip = leading ? 8.0f : 0.0f;
        look.coreWidth = std::max(kRows.f(e, "coreWidth"), 0.005f);
        look.glowWidth = std::max(kRows.f(e, "glowWidth"), look.coreWidth);
        look.opacity = s.envelope;
        look.eye = ctx.cameraPosition;
        look.hasEye = true;
        look.branchGain = s.branchGain;
        look.beads = s.cold;
        look.beadSeed = seed ^ index;
        look.reveal = leading ? s.reveal * path.maxS : 1e30f;
        std::array<BoltLamp, kMaxLamps> lamps;
        const std::size_t lampCount = strikeLamps(e, placement, seed, index, leading ? 0.0f : 1.0f, look, lamps);
        look.lamps = std::span<const BoltLamp>(lamps.data(), lampCount);
        // From the sky, the channel comes out of the cloud rather than starting at a point in the air.
        look.fadeIn = e.wave.hasTarget ? 0.0f : 0.14f;
        drawBolt(sink, params, authored.depth, seed, index, placement, look, scratch, drawn, reduced, refused);
    }
    return ribbonStatus(drawn, reduced, refused, reason);
}

std::size_t records(const E& e, const EffectContext& ctx) {
    std::array<Strike, kMaxStrikes> strikes{};
    const std::size_t n = liveStrikes(e, ctx, strikes);
    const std::uint64_t seed = instanceSeed(e, kRows.f(e, "seed"));
    std::size_t placed = 0;
    for (std::size_t k = 0; k < n; ++k) {
        BoltPlacement p;
        placed += placeStrike(e, ctx, seed, boltEventIndex(strikes[k].t0), p) ? 1u : 0u;
    }
    return std::min<std::size_t>(placed, 1u); // one record: the instance's strip pair
}

// LIGHTMOD: the flash, a third of the way up the brightest live strike's channel.
bool light(const E& e, const EffectContext& ctx, EffectLight& out) {
    const float intensity = std::max(kRows.f(e, "flashIntensity"), 0.0f);
    if (!(intensity > 0.0f)) {
        return false;
    }
    std::array<Strike, kMaxStrikes> strikes{};
    const std::size_t n = liveStrikes(e, ctx, strikes);
    const std::uint64_t seed = instanceSeed(e, kRows.f(e, "seed"));
    float best = 0.0f;
    for (std::size_t k = 0; k < n; ++k) {
        BoltPlacement p;
        if (!placeStrike(e, ctx, seed, boltEventIndex(strikes[k].t0), p)) {
            continue;
        }
        // The leader barely lights anything; the strokes do.
        const float b = (strikes[k].reveal < 1e29f ? 0.02f : strikes[k].brightness) * strikes[k].envelope;
        if (b > best) {
            best = b;
            out.position = glm::mix(p.start, p.end, 0.67f);
        }
    }
    if (!(best > 1e-3f)) {
        return false;
    }
    out.intensity = intensity * best;
    out.color = glm::max(glm::mix(kRows.rgb(e, "glowColor"), kRows.rgb(e, "coreColor"), 0.6f), glm::vec3(0.0f));
    out.range = std::max(kRows.f(e, "flashRange"), 1.0f);
    out.volumetric = std::clamp(kRows.f(e, "flashFog"), 0.0f, 1.0f);
    out.castsShadow = kRows.b(e, "castsShadows");
    // ADR-3461: the sky follows the same curve, and is as strong as the flash is against the presets' 20 000 cd
    // (never more than twice that), so "Flash" 0 still means the bolt lights nothing.
    out.skyFlash = std::max(kRows.f(e, "skyFlash"), 0.0f) * best * std::min(intensity / 20000.0f, 2.0f);
    return true;
}

bool lightShadows(const E& e) { return kRows.b(e, "castsShadows") && kRows.f(e, "flashIntensity") > 0.0f; }

// ---- presets ------------------------------------------------------------------------------------------

Trigger repeat(double period, double phase) {
    Trigger t;
    t.source = TriggerSource::Repeat;
    t.period = period;
    t.phase = phase;
    return t;
}
Trigger music(const char* name) {
    Trigger t;
    t.source = TriggerSource::MusicEvent;
    t.name = name;
    return t;
}

struct Look {
    const char* name;
    float jag, branching, decay, height, lean, scatter;
    glm::vec3 coreColor;
    float coreIntensity, coreWidth;
    glm::vec3 glowColor;
    float glowIntensity, glowWidth, flash, leader, restrikes, span, afterglow;
    Trigger trigger;
};

const Look kLooks[] = {
    // A storm over a valley: tall, heavily branched, wandering, blue-white, flashing twice.
    {"Storm Strike", 0.26f, 0.6f, 0.5f, 140.0f, 30.0f, 120.0f, {0.86f, 0.9f, 1.0f}, 70.0f, 0.4f,
     {0.42f, 0.58f, 1.0f}, 1.4f, 5.0f, 25000.0f, 0.08f, 1.0f, 0.18f, 0.4f, repeat(2.7, 0.4)},
    // On the music's drops: two hard strokes close together and a quick release.
    {"Beat Lightning", 0.22f, 0.45f, 0.45f, 90.0f, 14.0f, 40.0f, {0.9f, 0.92f, 1.0f}, 80.0f, 0.3f,
     {0.55f, 0.5f, 1.0f}, 1.8f, 5.0f, 25000.0f, 0.04f, 1.0f, 0.14f, 0.25f, music("drop")},
    // Gold judgement from above onto the owner: straight-ish, few branches, slow to fade.
    {"Divine Smite", 0.14f, 0.3f, 0.4f, 60.0f, 4.0f, 0.0f, {1.0f, 0.93f, 0.7f}, 90.0f, 0.5f,
     {1.0f, 0.68f, 0.22f}, 2.0f, 6.0f, 25000.0f, 0.12f, 1.0f, 0.2f, 0.9f, repeat(4.0, 0.5)},
    // A red sprite: slow, soft and red, a tall jagged tendril (use a Target above to shoot it up).
    {"Red Sprite", 0.34f, 0.7f, 0.6f, 200.0f, 50.0f, 60.0f, {1.0f, 0.55f, 0.5f}, 25.0f, 0.8f,
     {1.0f, 0.12f, 0.18f}, 1.5f, 14.0f, 8000.0f, 0.3f, 1.0f, 0.24f, 1.4f, repeat(5.0, 1.0)},
};

void applyLook(E& e, const Look& l) {
    kRows.set(e, "jaggedness", l.jag);
    kRows.set(e, "branchProbability", l.branching);
    kRows.set(e, "branchDecay", l.decay);
    kRows.set(e, "height", l.height);
    kRows.set(e, "lean", l.lean);
    kRows.set(e, "scatter", l.scatter);
    kRows.setRgb(e, "coreColor", l.coreColor);
    kRows.set(e, "coreIntensity", l.coreIntensity);
    kRows.set(e, "coreWidth", l.coreWidth);
    kRows.setRgb(e, "glowColor", l.glowColor);
    kRows.set(e, "glowIntensity", l.glowIntensity);
    kRows.set(e, "glowWidth", l.glowWidth);
    kRows.set(e, "flashIntensity", l.flash);
    kRows.set(e, "leader", l.leader);
    kRows.set(e, "restrikes", l.restrikes);
    kRows.set(e, "strokeDuration", l.span);
    kRows.set(e, "afterglow", l.afterglow);
    e.activation = Activation::Trigger;
    e.timing.trigger = l.trigger;
    e.timing.lifetime = 0.0;
    e.style = l.name;
}
void style0(E& e) { applyLook(e, kLooks[0]); }
void style1(E& e) { applyLook(e, kLooks[1]); }
void style2(E& e) { applyLook(e, kLooks[2]); }
void style3(E& e) { applyLook(e, kLooks[3]); }

constexpr EffectStyle kStyles[] = {
    {"Storm Strike", style0},
    {"Beat Lightning", style1},
    {"Divine Smite", style2},
    {"Red Sprite", style3},
};

// What fires a strike is its trigger; the music shapes it. Loudness brightens the stroke; the treble
// roughens the channel (catalog 2.7).
constexpr EffectRoute kRoutes[] = {
    {"audio.rms", "coreIntensity", 60.0f, 10.0f, 400.0f},
    {"audio.treble", "jaggedness", 0.15f, 20.0f, 300.0f},
};

E make(std::string name) {
    E e;
    e.name = std::move(name);
    e.kind = EffectKind::Lightning;
    e.timing.fadeIn = 0.0;
    e.timing.fadeOut = 0.0;
    e.wave.source = EffectEndpoint{};
    e.wave.source.kind = SourceKind::Owner;
    e.wave.hasTarget = false;
    e.wave.target = EffectEndpoint{};
    // The plain type: every two and a half seconds, onto its owner from 90 m up.
    e.activation = Activation::Trigger;
    e.timing.trigger = repeat(2.5, 0.25);
    return e;
}

Result<void> readExtra(E& e, const nlohmann::json& block) { return readEndpoints(e, block); }

EffectSchema buildSchema() {
    EffectSchema s;
    s.kind = EffectKind::Lightning;
    s.key = "lightning";
    s.enumName = "Lightning";
    s.displayName = "Lightning";
    s.description =
        "A lightning strike: a branching channel from the sky down to its target, with a leader, a "
        "blinding return stroke, one restrike and a fading afterglow, flashing light over the "
        "world. Fires on a trigger -- a beat, a drop, a marker, a schedule -- and every strike is the "
        "same strike however the timeline reaches it.";
    s.performance = PerformanceClass::Low;
    s.primaryCost = CostCpu | CostVertex | CostFragment;
    s.addLabel = "Lightning";
    s.addTip = "Lightning strikes onto this entity (or a point), on the beat, a drop or a schedule.";
    s.targets = targetBit(EffectTarget::World) | targetBit(EffectTarget::Entity);
    s.category = EffectCategory::Lighting;
    s.stage = RenderStage::Particles;
    s.priority = 0;
    s.fields = kFields;
    s.styles = kStyles;
    s.routes = kRoutes;
    s.beatLeaf = "coreIntensity";
    s.factory = make;
    s.getSource = getSource;
    s.setSource = setSource;
    s.hasTarget = hasTarget;
    s.getTarget = getTarget;
    s.setTarget = setTarget;
    s.writeExtra = writeEndpoints;
    s.readExtra = readExtra;
    s.validate = validateEndpoints;
    s.resolve.bucket = EffectBucket::Ribbon;
    s.resolve.records = records;
    s.resolve.light = light;
    s.resolve.lightShadows = lightShadows;
    registerRibbonProducer(EffectKind::Lightning, RibbonProducer{emit, nullptr});
    return s;
}

} // namespace

double lightningLookbackSeconds(const EffectInstance& e) {
    return static_cast<double>(strokesOf(e).seconds()) + kFlashLookbackSeconds;
}

void scheduleLightning(std::span<const EffectInstance> effects, const EffectContext& ctx, FlashSchedule& out) {
    static thread_local std::vector<double> fired;
    out.strokes.clear();
    // The strikes still in the air reach back by the longest one's length, and the limit some way further.
    float longest = 0.0f;
    const auto counts = [](const E& e) { return e.enabled && e.kind == EffectKind::Lightning; };
    for (const E& e : effects) {
        if (counts(e)) {
            longest = std::max(longest, strokesOf(e).seconds());
        }
    }
    const double from = ctx.seconds - static_cast<double>(longest) - kFlashLookbackSeconds;
    for (const E& e : effects) {
        if (!counts(e)) {
            continue;
        }
        fired.clear();
        firedStrikes(e, ctx, from, fired);
        const Strokes strokes = strokesOf(e);
        for (const double t0 : fired) {
            for (int k = 0; k <= strokes.restrikes; ++k) {
                out.strokes.push_back(strokes.at(t0, k));
            }
        }
    }
    limitFlashes(out);
}

const EffectSchema& lightningSchema() {
    static const EffectSchema kSchema = buildSchema();
    return kSchema;
}

} // namespace avgen::world
