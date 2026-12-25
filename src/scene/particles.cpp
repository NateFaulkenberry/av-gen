#include "scene/particles.hpp"

#include <algorithm>
#include <fmt/format.h>
#include <cmath>
#include <string>

namespace avgen::scene {

const char* fieldForceModeName(FieldForceMode mode) {
    switch (mode) {
    case FieldForceMode::Force:
        return "force";
    case FieldForceMode::Velocity:
        return "velocity";
    case FieldForceMode::Turbulence:
        return "turbulence";
    case FieldForceMode::Kill:
        return "kill";
    }
    return "force";
}

std::optional<FieldForceMode> fieldForceModeFromName(std::string_view name) {
    for (const auto mode : {FieldForceMode::Force, FieldForceMode::Velocity, FieldForceMode::Turbulence, FieldForceMode::Kill}) {
        if (name == fieldForceModeName(mode)) {
            return mode;
        }
    }
    return std::nullopt;
}

const char* collisionResponseName(CollisionResponse mode) {
    switch (mode) {
    case CollisionResponse::None:
        return "none";
    case CollisionResponse::Kill:
        return "kill";
    case CollisionResponse::Bounce:
        return "bounce";
    case CollisionResponse::Splash:
        return "splash";
    }
    return "none";
}

std::optional<CollisionResponse> collisionResponseFromName(std::string_view name) {
    for (const auto mode : {CollisionResponse::None, CollisionResponse::Kill, CollisionResponse::Bounce,
                            CollisionResponse::Splash}) {
        if (name == collisionResponseName(mode)) {
            return mode;
        }
    }
    return std::nullopt;
}

namespace {
// The exact rule shaders/particles.wgsl `curveAt` implements: clamp below the first key, clamp
// above the last, linear between the bracketing pair. Keys are assumed ascending in t.
template <typename Key, typename Value, typename Get>
Value evaluateCurve(const std::vector<Key>& keys, float t, Get get, Value fallback) {
    if (keys.size() < 2) {
        return keys.empty() ? fallback : get(keys.front());
    }
    const std::size_t n = std::min(keys.size(), static_cast<std::size_t>(kMaxCurveKeys));
    if (t <= keys[0].t) {
        return get(keys[0]);
    }
    for (std::size_t i = 1; i < n; ++i) {
        if (t <= keys[i].t) {
            const float span = keys[i].t - keys[i - 1].t;
            const float u = span > 1e-6f ? (t - keys[i - 1].t) / span : 0.0f;
            return get(keys[i - 1]) + (get(keys[i]) - get(keys[i - 1])) * u;
        }
    }
    return get(keys[n - 1]);
}
} // namespace

float ParticleCurve::evaluate(float t) const {
    return evaluateCurve<CurveKey, float>(
        keys, t, [](const CurveKey& k) { return k.value; }, 0.0f);
}

glm::vec3 ParticleColorCurve::evaluate(float t) const {
    return evaluateCurve<ColorKey, glm::vec3>(
        keys, t, [](const ColorKey& k) { return k.color; }, glm::vec3(1.0f));
}

float particleStretchLength(float speed, float shutterSeconds, const ParticleSystem& s) {
    if (s.velocityStretch <= 0.0f || shutterSeconds <= 0.0f) {
        return 0.0f;
    }
    const float length = std::max(0.0f, speed) * shutterSeconds * s.velocityStretch;
    if (length < s.stretchMin) {
        return 0.0f; // slow particles stay round
    }
    return std::min(length, std::max(0.0f, s.stretchMax));
}

std::uint32_t trailHistoryPoints(const ParticleSystem& s) {
    if (!s.trailEnabled) {
        return 0;
    }
    return std::clamp<std::uint32_t>(s.trailLength, 2, kMaxTrailPoints) - 1;
}

std::uint64_t trailMemoryBytes(const ParticleSystem& s) {
    return static_cast<std::uint64_t>(s.capacity) * trailHistoryPoints(s) * kTrailBytesPerPoint;
}

std::uint64_t densityMemoryBytes(int resolution) {
    const auto r = static_cast<std::uint64_t>(std::max(resolution, 0));
    const auto c = static_cast<std::uint64_t>(densityCoarseResolution(resolution));
    return r * r * r * (4 + 8) + c * c * c * 8; // u32 splat cell + rgba16float texel; ADR-1150's coarse grid
}

Result<void> validateLatentAndDensity(const ParticleSystem& s) {
    const ParticleLatent& l = s.latent;
    if (l.active()) {
        const auto finite = [](float v) { return std::isfinite(v); };
        if (!finite(l.coherence) || l.coherence < 0.0f || l.coherence > 1.0f) {
            return fail("particle system '{}': latent.coherence must be in 0..1, got {}", s.name, l.coherence);
        }
        if (!finite(l.width) || l.width < 0.005f || l.width > 0.5f) {
            return fail("particle system '{}': latent.width must be in 0.005..0.5, got {}", s.name, l.width);
        }
        if (!finite(l.strength) || l.strength < 0.0f || l.strength > 100.0f) {
            return fail("particle system '{}': latent.strength must be in 0..100, got {}", s.name, l.strength);
        }
        if (!finite(l.flow) || l.flow < 0.0f || l.flow > 100.0f) {
            return fail("particle system '{}': latent.flow must be in 0..100, got {}", s.name, l.flow);
        }
        if (!finite(l.release) || l.release < 0.0f || l.release > 1000.0f) {
            return fail("particle system '{}': latent.release must be in 0..1000, got {}", s.name, l.release);
        }
        if (l.stagger < 1 || l.stagger > 4) { // ADR-1155
            return fail("particle system '{}': latent.stagger must be in 1..4, got {}", s.name, l.stagger);
        }
        if (l.stagger > 1 && (l.tendons.active() || s.scatterAnchor.active())) {
            return fail("particle system '{}': latent.stagger stores the projection in the record's home lane, which "
                        "{} uses",
                        s.name, l.tendons.active() ? "nothing (tendons do not project; drop stagger)" : "a scatter anchor");
        }
        const ParticleTendons& t = l.tendons; // ADR-1146
        if (t.active()) {
            if (t.curves.size() > static_cast<std::size_t>(kMaxTendonCurves)) {
                return fail("particle system '{}': latent.tendons has {} curves (max {})", s.name, t.curves.size(),
                            kMaxTendonCurves);
            }
            for (std::size_t c = 0; c < t.curves.size(); ++c) {
                const auto& curve = t.curves[c];
                if (curve.size() < 2 || curve.size() > static_cast<std::size_t>(kMaxTendonPoints)) {
                    return fail("particle system '{}': latent.tendons.curves[{}] needs 2..{} points (got {})", s.name, c,
                                kMaxTendonPoints, curve.size());
                }
                float length = 0.0f;
                for (std::size_t k = 0; k < curve.size(); ++k) {
                    if (!finite(curve[k].x) || !finite(curve[k].y) || !finite(curve[k].z)) {
                        return fail("particle system '{}': latent.tendons.curves[{}] has a non-finite point", s.name, c);
                    }
                    length += k > 0 ? glm::length(curve[k] - curve[k - 1]) : 0.0f;
                }
                if (!(length > 1e-4f)) {
                    return fail("particle system '{}': latent.tendons.curves[{}] has no length", s.name, c);
                }
            }
            if (!finite(t.speed) || t.speed < 0.0f || t.speed > 1000.0f || !finite(t.stiffness) || t.stiffness < 0.0f ||
                t.stiffness > 1.0e4f || !finite(t.spray) || t.spray < 0.0f || !finite(t.ramp) || t.ramp < 0.0f ||
                t.ramp > 0.9f) {
                return fail("particle system '{}': latent.tendons: speed in 0..1000, stiffness in 0..10000, spray >= 0, "
                            "ramp in 0..0.9",
                            s.name);
            }
        }
        const ParticleHeat& h = l.heat; // ADR-1148
        if (h.enabled) {
            if (s.trailEnabled) {
                return fail("particle system '{}': latent.heat keeps the heat in the trail lane; a heated system "
                            "cannot have trails",
                            s.name);
            }
            if (!finite(h.origin.x) || !finite(h.origin.y) || !finite(h.origin.z) || !finite(h.speed) ||
                h.speed < 0.0f || !finite(h.width) || !(h.width > 0.0f) || !finite(h.inject) || h.inject < 0.0f ||
                !finite(h.decay) || h.decay < 0.0f || !finite(h.fraction) || h.fraction < 0.0f || h.fraction > 1.0f ||
                !finite(h.gain) || h.gain < 0.0f) {
                return fail("particle system '{}': latent.heat: speed, inject, decay and gain >= 0, width > 0, "
                            "fraction in 0..1",
                            s.name);
            }
        }
    }
    if (s.shards.enabled) { // ADR-1147
        if (s.shape2d != ParticleShape::Flake) {
            return fail("particle system '{}': shards are near flakes; shape2d must be \"flake\"", s.name);
        }
        const ParticleShards& sh = s.shards;
        if (!(sh.pixels > 0.0f) || sh.fraction < 0.0f || sh.fraction > 1.0f || !(sh.size > 0.0f) || sh.grooves < 0.0f ||
            sh.bevel < 0.0f || sh.bevel > 0.9f || !std::isfinite(sh.pixels + sh.fraction + sh.size + sh.grooves + sh.bevel)) {
            return fail("particle system '{}': shards: pixels and size > 0, fraction in 0..1, grooves >= 0, bevel in 0..0.9",
                        s.name);
        }
    }
    const ParticleDensity& d = s.density;
    if (d.enabled) {
        if (d.resolution < kMinDensityResolution || d.resolution > kMaxDensityResolution) {
            return fail("particle system '{}': density.resolution must be in {}..{} (a {}^3 volume costs {} MiB; got {})",
                        s.name, kMinDensityResolution, kMaxDensityResolution, kMaxDensityResolution,
                        densityMemoryBytes(kMaxDensityResolution) >> 20, d.resolution);
        }
        for (int a = 0; a < 3; ++a) {
            if (!std::isfinite(d.boundsMin[a]) || !std::isfinite(d.boundsMax[a]) || !(d.boundsMax[a] > d.boundsMin[a])) {
                return fail("particle system '{}': density bounds must be finite with boundsMax > boundsMin on every axis",
                            s.name);
            }
        }
        if (!std::isfinite(d.weight) || d.weight < 0.0f || d.weight > 1.0e4f) {
            return fail("particle system '{}': density.weight must be in 0..10000, got {}", s.name, d.weight);
        }
    }
    return Result<void>{};
}

std::uint32_t particlePoolCapacity(const ParticleSystem& s) {
    return std::clamp<std::uint32_t>(s.capacity, 64, 4u << 20);
}

std::uint32_t particleEmitCount(const ParticleSystem& s, double renderTime, double deltaTime, double rateScale) {
    if (!s.enabled) {
        return 0;
    }
    const std::uint32_t capacity = particlePoolCapacity(s);
    const double dt = std::clamp(deltaTime, 0.0, 0.1);
    // ADR-360. How many spawns this frame owes, as a function of WHERE ON THE TIMELINE it is rather than of a carry
    // accumulated since the render started. The total emitted by time t is floor(rate * t), so a frame owes the
    // difference across its own interval. At a constant rate from t = 0 this is arithmetically identical to the carry
    // it replaced; it is also partition independent, so a stalled frame and two short ones emit the same total.
    const double rate = static_cast<double>(s.spawnRate) * rateScale;
    const double owed = std::floor(rate * renderTime) - std::floor(rate * (renderTime - dt));
    std::uint32_t count = owed > 0.0 ? static_cast<std::uint32_t>(std::min(owed, static_cast<double>(capacity))) : 0u;
    count += static_cast<std::uint32_t>(std::max(0.0f, s.burst));
    return std::min(count, capacity);
}

std::uint32_t SpawnLedger::headroom(double time, std::uint32_t capacity, double lifetimeMax) const {
    // Spawns born at or before time - lifetimeMax are dead by age (a particle lives at most lifetimeMax), as is anything
    // born before the pool was last emptied; every other spawn may still hold its slot.
    std::uint64_t dead = emptiedAt_;
    const double cutoff = time - std::max(lifetimeMax, 0.0);
    for (const auto& [t, cumulative] : recent_) {
        if (t <= cutoff) {
            dead = std::max(dead, cumulative);
        } else {
            break;
        }
    }
    const std::uint64_t live = total_ > dead ? total_ - dead : 0;
    return live >= capacity ? 0u : static_cast<std::uint32_t>(capacity - live);
}

void SpawnLedger::add(double time, std::uint32_t count, double lifetimeMax) {
    total_ += count;
    if (count > 0) {
        recent_.emplace_back(time, total_);
    }
    // Keep the newest entry at or before the window's start (it is what `headroom` reads) and everything after it.
    const double keepFrom = time - std::max(lifetimeMax, 0.0);
    while (recent_.size() > 1 && recent_[1].first <= keepFrom) {
        recent_.pop_front();
    }
}

std::string particleRingBudgetWarning(const ParticleSystem& s) {
    const double life = std::max(0.0f, s.lifetimeMax);
    const double standing = static_cast<double>(std::max(0.0f, s.spawnRate)) * life + std::max(0.0f, s.burst);
    const std::uint32_t capacity = particlePoolCapacity(s);
    if (!(standing > static_cast<double>(capacity))) {
        return {};
    }
    return fmt::format("particle system '{}': {:.0f} spawns per lifetime (spawnRate {:g} x lifetimeMax {:g} s, burst {:g}) "
                       "exceed its capacity {}: the pool cannot hold them, so the newest spawns are withheld (not born) until "
                       "a slot is free (ADR-2393)",
                       s.name, std::ceil(standing), s.spawnRate, life, s.burst, capacity);
}

Result<void> validateParticleSystem(const ParticleSystem& s) {
    auto checkCurve = [&](const char* what, std::size_t count, auto at) -> Result<void> {
        if (count > static_cast<std::size_t>(kMaxCurveKeys)) {
            return fail("particle system '{}': {} has {} keys, at most {} are allowed", s.name, what, count,
                        kMaxCurveKeys);
        }
        for (std::size_t i = 1; i < count; ++i) {
            if (at(i) < at(i - 1)) {
                return fail("particle system '{}': {} keys must be sorted by t", s.name, what);
            }
        }
        return Result<void>{};
    };
    if (auto r = checkCurve("sizeCurve", s.sizeCurve.keys.size(), [&](std::size_t i) { return s.sizeCurve.keys[i].t; }); !r) {
        return r;
    }
    if (auto r = checkCurve("opacityCurve", s.opacityCurve.keys.size(),
                            [&](std::size_t i) { return s.opacityCurve.keys[i].t; });
        !r) {
        return r;
    }
    if (auto r = checkCurve("colorCurve", s.colorCurve.keys.size(), [&](std::size_t i) { return s.colorCurve.keys[i].t; });
        !r) {
        return r;
    }
    if (s.trailEnabled) {
        if (s.trailLength < 2 || s.trailLength > kMaxTrailPoints) {
            return fail("particle system '{}': trailLength {} is out of range 2..{}", s.name, s.trailLength,
                        kMaxTrailPoints);
        }
        if (s.trailStride == 0 || s.trailStride > 64) {
            return fail("particle system '{}': trailStride {} is out of range 1..64", s.name, s.trailStride);
        }
        const std::uint64_t bytes = trailMemoryBytes(s);
        if (bytes > kMaxTrailBytes) {
            return fail("particle system '{}': a {}-point trail over {} particles needs {} MiB of history, over the "
                        "{} MiB budget; lower the capacity or the trail length, or use velocityStretch instead",
                        s.name, s.trailLength, s.capacity, bytes >> 20, kMaxTrailBytes >> 20);
        }
    }
    // ---- ADR-520 ----
    // The two that are not merely ugly when wrong but *silently empty the system*, which is the
    // failure mode this repository keeps paying for: a system that renders nothing and reports
    // nothing. A wrapping volume with a zero half-extent has no interior to wrap into, and a
    // splash with a zero lifetime is a ring that is born dead.
    if (s.volumeWrap && (s.extent.x <= 0.0f || s.extent.y <= 0.0f || s.extent.z <= 0.0f)) {
        return fail("particle system '{}': volumeWrap needs a box with a positive half-extent on every axis, "
                    "got ({}, {}, {}) -- wrapping into a zero-thickness slab teleports every particle onto one "
                    "plane and the system renders as a line",
                    s.name, s.extent.x, s.extent.y, s.extent.z);
    }
    if (s.collision == CollisionResponse::Splash && s.splashLifetime <= 0.0f) {
        return fail("particle system '{}': splashLifetime must be positive, got {} -- a ring with no life is born "
                    "dead and the collision response is then indistinguishable from 'kill'",
                    s.name, s.splashLifetime);
    }
    if (s.sizeSkew <= 0.0f) {
        return fail("particle system '{}': sizeSkew must be positive, got {}", s.name, s.sizeSkew);
    }
    // Scatter anchors: the same "silently empty" family. No clusters means no table to spawn from,
    // a gate of 0 admits no tree, and a view distance of 0 reaches none; each would be a system that
    // loads, draws nothing and says nothing.
    if (s.scatterAnchor.active()) {
        if (s.clusterCount == 0 || s.clusterCount > kMaxScatterAnchors) {
            return fail("particle system '{}': scatterAnchor needs clusterCount in 1..{} (the most trees that "
                        "carry a swarm at once), got {}",
                        s.name, kMaxScatterAnchors, s.clusterCount);
        }
        if (!(s.scatterAnchor.randomBelow > 0.0f && s.scatterAnchor.randomBelow <= 1.0f)) {
            return fail("particle system '{}': scatterAnchor.randomBelow must be in (0, 1], got {}", s.name,
                        s.scatterAnchor.randomBelow);
        }
        if (!(s.scatterAnchor.viewDistance > 0.0f)) {
            return fail("particle system '{}': scatterAnchor.viewDistance must be positive, got {}", s.name,
                        s.scatterAnchor.viewDistance);
        }
    }
    return Result<void>{};
}

namespace {
params::ParamDesc<float> f(const std::string& base, const char* name, float def, float lo, float hi, float slo, float shi) {
    params::ParamDesc<float> d;
    d.path = base + name;
    d.defaultValue = def;
    d.hardMin = lo;
    d.hardMax = hi;
    d.softMin = slo;
    d.softMax = shi;
    return d;
}
params::ParamDesc<glm::vec3> v3(const std::string& base, const char* name, glm::vec3 def, float lo, float hi) {
    params::ParamDesc<glm::vec3> d;
    d.path = base + name;
    d.defaultValue = def;
    d.hardMin = glm::vec3(lo);
    d.hardMax = glm::vec3(hi);
    return d;
}
params::ParamDesc<glm::vec4> color(const std::string& base, const char* name, glm::vec4 def) {
    params::ParamDesc<glm::vec4> d;
    d.path = base + name;
    d.defaultValue = def;
    d.hardMin = glm::vec4(0.0f);
    d.hardMax = glm::vec4(1.0f);
    d.isColor = true;
    return d;
}
} // namespace

glm::vec3 particleExtentFromRadius(const glm::vec3& authored, float radius) {
    const float base = std::max(authored.x, 1e-4f);
    const float ratio = radius / base;
    return glm::vec3(radius, authored.y * ratio, authored.z * ratio);
}

ParticleParameters registerParticleParameters(params::ParameterSet& params, const ParticleSystem& s) {
    const std::string base = "particles/" + s.name + "/";
    ParticleParameters p;
    p.spawnRate = &params.add(f(base, "spawnRate", s.spawnRate, 0.0f, 2000000.0f, 0.0f, std::max(s.spawnRate * 4.0f, 1000.0f)));
    // Seeded from the scene, like `spawnRate` above and `spread` and `position` below. It was a
    // hard-coded 0, which is the same defect the comment under `extent` describes -- a parameter
    // whose default ignores the authored value silently deletes it on the first
    // `applyParticleParameters`, so a scene key that parses, round-trips through
    // `particlesToJson` and appears in the panel does nothing at all. Found by the Particle Lab
    // fixture (ADR-399), whose burst system rendered nothing. Every scene that ships authors 0,
    // so no existing frame moves.
    p.burst = &params.add(f(base, "burst", s.burst, 0.0f, 100000.0f, 0.0f, 500.0f));
    p.lifetime = &params.add(f(base, "lifetime", 1.0f, 0.01f, 20.0f, 0.1f, 4.0f));
    p.speed = &params.add(f(base, "speed", 1.0f, 0.0f, 50.0f, 0.0f, 5.0f));
    // The scene's own direction may have any length (the shader normalizes it), so only the slider stops at 1.
    {
        params::ParamDesc<glm::vec3> d = v3(base, "direction", s.direction, -1.0e5f, 1.0e5f);
        d.softMin = glm::vec3(-1.0f);
        d.softMax = glm::vec3(1.0f);
        p.direction = &params.add(std::move(d));
    }
    p.spread = &params.add(f(base, "spread", s.spread, 0.0f, 1.0f, 0.0f, 1.0f));
    // Art Pass 2 (M1b): a world position, like a node's; the old +-1000 m hard range silently clamped an emitter
    // placed further out (the Strange Attractor's campfire, 1.35 km from the origin, drew its flames 350 m away)
    {
        params::ParamDesc<glm::vec3> d = v3(base, "position", s.position, -1.0e5f, 1.0e5f);
        d.softMin = glm::vec3(-1000.0f); // the slider keeps its old reach
        d.softMax = glm::vec3(1000.0f);
        p.position = &params.add(std::move(d));
    }
    // Absolute metres, seeded from the scene, exactly like `position` above and `spread` below.
    //
    // It was a multiplier over the authored value, defaulting to 1.0, and that is what this defect
    // was. `lifetime`, `speed` and `size` are multipliers for a reason a scalar cannot avoid: each
    // scales a *pair* (min/max, start/end) that one number cannot replace, and each says "x" on the
    // control that writes it. `extent` scales a single vector and the control that writes it says
    // "m" -- so a project file recorded `0.0538` for a beam somebody had set to 0.42 m, a number
    // meaningless without opening the scene file to find the 7.8 it multiplied. The owner set a
    // beam radius through the UI and what persisted was neither the radius nor findable as one.
    p.extent = &params.add(v3(base, "extent", s.extent, 0.0f, 10000.0f));
    p.gravity = &params.add(v3(base, "gravity", s.gravity, -50.0f, 50.0f));
    p.drag = &params.add(f(base, "drag", s.drag, 0.0f, 20.0f, 0.0f, 3.0f));
    p.turbulence = &params.add(f(base, "turbulence", s.turbulence, 0.0f, 50.0f, 0.0f, 5.0f));
    p.turbulenceScale = &params.add(f(base, "turbulenceScale", s.turbulenceScale, 0.01f, 50.0f, 0.1f, 5.0f));
    p.turbulenceSpeed = &params.add(f(base, "turbulenceSpeed", s.turbulenceSpeed, 0.0f, 20.0f, 0.0f, 3.0f));
    p.attractorPosition = &params.add(v3(base, "attractorPosition", s.attractorPosition, -1.0e5f, 1.0e5f));
    p.attractorStrength = &params.add(f(base, "attractorStrength", s.attractorStrength, -100.0f, 100.0f, -10.0f, 10.0f));
    p.orbit = &params.add(f(base, "orbit", s.orbit, -50.0f, 50.0f, -5.0f, 5.0f));
    // Field forces (ADR-025): one strength per existing slot (1-based).
    const std::size_t fieldSlots = std::min(s.fieldForces.size(), static_cast<std::size_t>(kMaxFieldForces));
    for (std::size_t slot = 0; slot < fieldSlots; ++slot) {
        const std::string rel = "fieldForce/" + std::to_string(slot + 1) + "/strength";
        params::ParamDesc<float> d = f(base, rel.c_str(), s.fieldForces[slot].strength, -100.0f, 100.0f, -10.0f, 10.0f);
        d.label = std::string(fieldForceModeName(s.fieldForces[slot].mode)) + "/strength";
        p.fieldStrength[slot] = &params.add(std::move(d));
    }
    p.size = &params.add(f(base, "size", 1.0f, 0.0f, 100.0f, 0.0f, 5.0f));
    p.colorStart = &params.add(color(base, "colorStart", s.colorStart));
    p.colorEnd = &params.add(color(base, "colorEnd", s.colorEnd));
    p.emissive = &params.add(f(base, "emissive", s.emissive, 0.0f, 100.0f, 0.0f, 20.0f));
    // ADR-367: reachable now that it does something. A value that reaches the GPU and is ignored is
    // one defect; a value that reaches the GPU, is obeyed, and cannot be turned is the next one.
    p.softness = &params.add(f(base, "softness", s.softness, 0.0f, 50.0f, 0.0f, 4.0f));
    // ADR-370: the leaf card's three artist controls. Registered for every system, not only leaf
    // ones, because `shape2d` itself is structural and a system that is not a leaf simply ignores
    // them -- and a control that appears and disappears depending on another control is worse to
    // find than one that is always there.
    p.windInfluence = &params.add(f(base, "windInfluence", s.windInfluence, 0.0f, 8.0f, 0.0f, 2.0f));
    p.tumbleRate = &params.add(f(base, "tumbleRate", s.tumbleRate, 0.0f, 40.0f, 0.0f, 8.0f));
    p.leafAspect = &params.add(f(base, "leafAspect", s.leafAspect, 0.05f, 4.0f, 0.1f, 1.5f));
    p.twoSided = &params.add(f(base, "twoSided", s.twoSided, 0.0f, 1.0f, 0.0f, 1.0f));
    p.stretch = &params.add(f(base, "stretch", s.velocityStretch, 0.0f, 20.0f, 0.0f, 4.0f));
    p.trailWidth = &params.add(f(base, "trailWidth", s.trailWidth, 0.0f, 20.0f, 0.0f, 4.0f));
    // ADR-520. Registered for every system for ADR-370's reason: a control that appears and
    // disappears with another control is harder to find than one that is always there, and §77
    // asks for findable, not present-under-conditions. Every one of these is seeded from the
    // scene, because a default that ignores the authored value deletes it on the first apply.
    p.collisionHeight = &params.add(f(base, "collisionHeight", s.collisionHeight, -1000.0f, 1000.0f, -20.0f, 20.0f));
    p.splashSize = &params.add(f(base, "splashSize", s.splashSize, 0.0f, 200.0f, 0.0f, 30.0f));
    p.sizeVariance = &params.add(f(base, "sizeVariance", s.sizeVariance, 0.0f, 1.0f, 0.0f, 1.0f));
    p.sizeSkew = &params.add(f(base, "sizeSkew", s.sizeSkew, 0.05f, 16.0f, 0.2f, 6.0f));
    p.dragSizeBias = &params.add(f(base, "dragSizeBias", s.dragSizeBias, 0.0f, 1.0f, 0.0f, 1.0f));
    p.pulseRate = &params.add(f(base, "pulseRate", s.pulseRate, 0.0f, 60.0f, 0.0f, 8.0f));
    p.pulseDepth = &params.add(f(base, "pulseDepth", s.pulseDepth, 0.0f, 1.0f, 0.0f, 1.0f));
    p.pulseSync = &params.add(f(base, "pulseSync", s.pulseSync, 0.0f, 1.0f, 0.0f, 1.0f));
    p.pulseSharpness = &params.add(f(base, "pulseSharpness", s.pulseSharpness, 0.1f, 64.0f, 0.5f, 16.0f));
    p.clusterRadius = &params.add(f(base, "clusterRadius", s.clusterRadius, 0.0f, 1000.0f, 0.0f, 20.0f));
    p.pauseRate = &params.add(f(base, "pauseRate", s.pauseRate, 0.0f, 20.0f, 0.0f, 4.0f));
    p.pauseFraction = &params.add(f(base, "pauseFraction", s.pauseFraction, 0.0f, 1.0f, 0.0f, 1.0f));
    p.scatterStrength = &params.add(f(base, "scatterStrength", s.scatterStrength, 0.0f, 20.0f, 0.0f, 6.0f));
    p.scatterAnisotropy = &params.add(f(base, "scatterAnisotropy", s.scatterAnisotropy, -0.95f, 0.95f, -0.9f, 0.9f));
    if (s.latent.active()) { // ADR-1140: a performance control (the "summon" fader), so it is reachable
        p.latentCoherence = &params.add(f(base, "latent/coherence", s.latent.coherence, 0.0f, 1.0f, 0.0f, 1.0f));
        p.latentStrength = &params.add(f(base, "latent/strength", s.latent.strength, 0.0f, 100.0f, 0.0f, 4.0f));
        p.latentFlow = &params.add(f(base, "latent/flow", s.latent.flow, 0.0f, 100.0f, 0.0f, 4.0f));
        p.latentRelease = &params.add(f(base, "latent/release", s.latent.release, 0.0f, 1000.0f, 0.0f, 40.0f));
        p.latentWidth = &params.add(f(base, "latent/width", s.latent.width, 0.005f, 0.5f, 0.01f, 0.3f));
        if (s.latent.tendons.active()) { // ADR-1146
            p.tendonSpeed = &params.add(f(base, "latent/tendons/speed", s.latent.tendons.speed, 0.0f, 1000.0f, 0.0f, 4.0f));
        }
        if (s.latent.heat.enabled) { // ADR-1148
            p.heatInject = &params.add(f(base, "latent/heat/inject", s.latent.heat.inject, 0.0f, 100.0f, 0.0f, 4.0f));
            p.heatSpeed = &params.add(f(base, "latent/heat/speed", s.latent.heat.speed, 0.0f, 1000.0f, 0.0f, 80.0f));
        }
    }
    if (s.shards.enabled) { // ADR-1147
        p.shardFraction = &params.add(f(base, "shards/fraction", s.shards.fraction, 0.0f, 1.0f, 0.0f, 1.0f));
        p.shardPixels = &params.add(f(base, "shards/pixels", s.shards.pixels, 0.1f, 100.0f, 0.5f, 8.0f));
    }
    if (s.density.enabled) { // ADR-1141
        p.densityWeight = &params.add(f(base, "density/weight", s.density.weight, 0.0f, 1.0e4f, 0.0f, 8.0f));
    }
    if (s.shape2d == ParticleShape::Flake) { // ADR-1153
        p.flakeTemper = &params.add(f(base, "flake/temper", s.flake.temper, 0.0f, 2000.0f, 0.0f, 120.0f));
        p.flakeGlint = &params.add(f(base, "flake/glint", s.flake.glint, 0.001f, 1.0f, 0.002f, 0.1f));
        p.flakeTumble = &params.add(f(base, "flake/tumble", s.flake.tumble, 0.0f, 100.0f, 0.0f, 8.0f));
        p.flakeFree = &params.add(f(base, "flake/free", s.flake.free, 0.0f, 100.0f, 0.0f, 2.0f));
        p.flakeBound = &params.add(f(base, "flake/bound", s.flake.bound, 0.0f, 100.0f, 0.0f, 2.0f));
        p.flakeSparkle = &params.add(f(base, "flake/sparkle", s.flake.sparkle, 0.0f, 1.0f, 0.0f, 0.05f));
        p.flakeFuse = &params.add(f(base, "flake/fuse", s.flake.fuse, 0.0f, 1.0f, 0.0f, 1.0f));
    }
    {
        params::ParamDesc<bool> d;
        d.path = base + "enabled";
        d.defaultValue = s.enabled;
        d.hardMin = false;
        d.hardMax = true;
        p.enabled = &params.add(std::move(d));
    }
    return p;
}

void applyParticleParameters(const ParticleParameters& p, const ParticleSystem& rest, ParticleSystem& s) {
    if (p.spawnRate == nullptr) {
        return;
    }
    s.spawnRate = p.spawnRate->value();
    s.burst = p.burst->value();
    s.lifetimeMin = rest.lifetimeMin * p.lifetime->value();
    s.lifetimeMax = rest.lifetimeMax * p.lifetime->value();
    s.speedMin = rest.speedMin * p.speed->value();
    s.speedMax = rest.speedMax * p.speed->value();
    s.direction = p.direction->value();
    s.spread = p.spread->value();
    s.position = p.position->value();
    s.extent = p.extent->value();
    s.gravity = p.gravity->value();
    s.drag = p.drag->value();
    s.turbulence = p.turbulence->value();
    s.turbulenceScale = p.turbulenceScale->value();
    s.turbulenceSpeed = p.turbulenceSpeed->value();
    s.attractorPosition = p.attractorPosition->value();
    s.attractorStrength = p.attractorStrength->value();
    s.orbit = p.orbit->value();
    if (s.fieldForces.size() != rest.fieldForces.size()) {
        s.fieldForces = rest.fieldForces;
    }
    for (std::size_t slot = 0; slot < s.fieldForces.size() && slot < p.fieldStrength.size(); ++slot) {
        if (p.fieldStrength[slot] != nullptr) {
            s.fieldForces[slot].strength = p.fieldStrength[slot]->value();
        }
    }
    s.sizeStart = rest.sizeStart * p.size->value();
    s.sizeEnd = rest.sizeEnd * p.size->value();
    s.colorStart = p.colorStart->value();
    s.colorEnd = p.colorEnd->value();
    s.emissive = p.emissive->value();
    s.softness = p.softness != nullptr ? p.softness->value() : rest.softness; // ADR-367
    if (p.windInfluence != nullptr) { s.windInfluence = p.windInfluence->value(); } // ADR-370
    if (p.tumbleRate != nullptr) { s.tumbleRate = p.tumbleRate->value(); }   // ADR-370
    if (p.leafAspect != nullptr) { s.leafAspect = p.leafAspect->value(); }
    if (p.twoSided != nullptr) { s.twoSided = p.twoSided->value(); }
    s.velocityStretch = p.stretch->value();
    s.trailWidth = p.trailWidth->value();
    // ADR-520. Null-checked like ADR-370's above, so a ParticleParameters built by an older caller
    // (or zero-initialised in a test) leaves the authored value alone instead of writing a 0 over it.
    if (p.collisionHeight != nullptr) { s.collisionHeight = p.collisionHeight->value(); }
    if (p.splashSize != nullptr) { s.splashSize = p.splashSize->value(); }
    if (p.sizeVariance != nullptr) { s.sizeVariance = p.sizeVariance->value(); }
    if (p.sizeSkew != nullptr) { s.sizeSkew = p.sizeSkew->value(); }
    if (p.dragSizeBias != nullptr) { s.dragSizeBias = p.dragSizeBias->value(); }
    if (p.pulseRate != nullptr) { s.pulseRate = p.pulseRate->value(); }
    if (p.pulseDepth != nullptr) { s.pulseDepth = p.pulseDepth->value(); }
    if (p.pulseSync != nullptr) { s.pulseSync = p.pulseSync->value(); }
    if (p.pulseSharpness != nullptr) { s.pulseSharpness = p.pulseSharpness->value(); }
    if (p.clusterRadius != nullptr) { s.clusterRadius = p.clusterRadius->value(); }
    if (p.pauseRate != nullptr) { s.pauseRate = p.pauseRate->value(); }
    if (p.pauseFraction != nullptr) { s.pauseFraction = p.pauseFraction->value(); }
    if (p.scatterStrength != nullptr) { s.scatterStrength = p.scatterStrength->value(); }
    if (p.scatterAnisotropy != nullptr) { s.scatterAnisotropy = p.scatterAnisotropy->value(); }
    // ADR-1140 / ADR-1141: the block itself is structural (from rest); only its levels are live.
    s.latent = rest.latent;
    s.density = rest.density;
    s.shards = rest.shards; // ADR-1147
    if (p.latentCoherence != nullptr) { s.latent.coherence = p.latentCoherence->value(); }
    if (p.latentStrength != nullptr) { s.latent.strength = p.latentStrength->value(); }
    if (p.latentFlow != nullptr) { s.latent.flow = p.latentFlow->value(); }
    if (p.latentRelease != nullptr) { s.latent.release = p.latentRelease->value(); }
    if (p.latentWidth != nullptr) { s.latent.width = p.latentWidth->value(); }
    if (p.tendonSpeed != nullptr) { s.latent.tendons.speed = p.tendonSpeed->value(); }
    if (p.heatInject != nullptr) { s.latent.heat.inject = p.heatInject->value(); }
    if (p.heatSpeed != nullptr) { s.latent.heat.speed = p.heatSpeed->value(); }
    if (p.shardFraction != nullptr) { s.shards.fraction = p.shardFraction->value(); }
    if (p.shardPixels != nullptr) { s.shards.pixels = p.shardPixels->value(); }
    if (p.densityWeight != nullptr) { s.density.weight = p.densityWeight->value(); }
    s.flake = rest.flake; // ADR-1153
    if (p.flakeTemper != nullptr) { s.flake.temper = p.flakeTemper->value(); }
    if (p.flakeGlint != nullptr) { s.flake.glint = p.flakeGlint->value(); }
    if (p.flakeTumble != nullptr) { s.flake.tumble = p.flakeTumble->value(); }
    if (p.flakeFree != nullptr) { s.flake.free = p.flakeFree->value(); }
    if (p.flakeBound != nullptr) { s.flake.bound = p.flakeBound->value(); }
    if (p.flakeSparkle != nullptr) { s.flake.sparkle = p.flakeSparkle->value(); }
    if (p.flakeFuse != nullptr) { s.flake.fuse = p.flakeFuse->value(); }
    s.enabled = p.enabled->value();
}

} // namespace avgen::scene
