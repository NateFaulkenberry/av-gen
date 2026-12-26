#include "params/parameter_set.hpp"
#include "scene/particles.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace avgen;

TEST_CASE("Particle parameters register and apply with rest-relative scaling", "[scene][particles]") {
    params::ParameterSet params;
    scene::ParticleSystem rest;
    rest.name = "sparks";
    rest.spawnRate = 1000.0f;
    rest.lifetimeMin = 1.0f;
    rest.lifetimeMax = 3.0f;
    rest.sizeStart = 0.05f;
    rest.sizeEnd = 0.01f;
    auto p = scene::registerParticleParameters(params, rest);
    REQUIRE(p.spawnRate != nullptr);
    CHECK(params.find("particles/sparks/spawnRate") != nullptr);
    CHECK(params.find("particles/sparks/colorStart")->kind() == params::ParamKind::Color);
    CHECK(params.find("particles/sparks/enabled")->kind() == params::ParamKind::Bool);
    CHECK(p.spawnRate->value() == 1000.0f);

    p.spawnRate->setBase(250.0f);
    p.lifetime->setBase(2.0f);
    p.size->setBase(0.5f);
    p.burst->setBase(40.0f);
    p.enabled->setBase(false);
    params.resetFinals();
    scene::ParticleSystem live = rest;
    scene::applyParticleParameters(p, rest, live);
    CHECK(live.spawnRate == 250.0f);
    CHECK(live.lifetimeMin == 2.0f);
    CHECK(live.lifetimeMax == 6.0f);
    CHECK(live.sizeStart == 0.025f);
    CHECK(live.sizeEnd == 0.005f);
    CHECK(live.burst == 40.0f);
    CHECK_FALSE(live.enabled);
    // Registering the same system twice returns the same parameters (no duplicates).
    //
    // This used to assert a literal count, and that count broke three times in one day -- ADR-040's
    // stretch and trailWidth, ADR-367's softness, ADR-370's four leaf controls. Every break was a
    // parameter *correctly* being added, and every fix was editing a number to match reality, which
    // is not a test. The invariant this case exists for is that a second registration adds nothing;
    // state it that way and it survives the next parameter.
    const std::size_t afterFirst = params.size();
    auto again = scene::registerParticleParameters(params, rest);
    CHECK(again.spawnRate == p.spawnRate);
    CHECK(params.size() == afterFirst);
    // A floor rather than an exact count, so a new control does not fail this and a *missing* set
    // still does.
    CHECK(afterFirst >= 23);
    // And the ones whose absence has been a real defect, by name -- a count says a parameter
    // arrived without saying which.
    CHECK(params.find("particles/sparks/softness") == p.softness);   // ADR-367
    CHECK(params.find("particles/sparks/windInfluence") != nullptr); // ADR-370
}

TEST_CASE("Field force modes and per-slot strength parameters", "[scene][particles]") {
    for (const auto mode : {scene::FieldForceMode::Force, scene::FieldForceMode::Velocity, scene::FieldForceMode::Turbulence,
                            scene::FieldForceMode::Kill}) {
        CHECK(scene::fieldForceModeFromName(scene::fieldForceModeName(mode)) == mode);
    }
    CHECK(scene::fieldForceModeName(scene::FieldForceMode::Turbulence) == std::string("turbulence"));
    CHECK_FALSE(scene::fieldForceModeFromName("Force").has_value());

    params::ParameterSet params;
    scene::ParticleSystem rest;
    rest.name = "dust";
    scene::FieldForce a;
    a.field = "wind";
    a.strength = 2.0f;
    scene::FieldForce b;
    b.field = "swirl";
    b.mode = scene::FieldForceMode::Turbulence;
    b.strength = 0.5f;
    rest.fieldForces = {a, b};
    // The count that matters is the *difference* the two field forces make, not the absolute total,
    // which moves whenever anybody adds a control. Registering the same system without them is the
    // control, and it is what makes "+2" a measurement rather than a copied number.
    params::ParameterSet baseline;
    scene::ParticleSystem noForces = rest;
    noForces.fieldForces.clear();
    scene::registerParticleParameters(baseline, noForces);
    auto p = scene::registerParticleParameters(params, rest);
    CHECK(params.size() == baseline.size() + 2);
    REQUIRE(p.fieldStrength[0] != nullptr);
    REQUIRE(p.fieldStrength[1] != nullptr);
    CHECK(p.fieldStrength[2] == nullptr);
    CHECK(params.find("particles/dust/fieldForce/1/strength") == p.fieldStrength[0]);
    CHECK(p.fieldStrength[1]->label() == "turbulence/strength");
    CHECK(p.fieldStrength[0]->value() == 2.0f);
    p.fieldStrength[1]->setBase(3.0f);
    params.resetFinals();
    scene::ParticleSystem live = rest;
    live.fieldForces.clear(); // the list shape follows rest
    scene::applyParticleParameters(p, rest, live);
    REQUIRE(live.fieldForces.size() == 2);
    CHECK(live.fieldForces[0].strength == 2.0f);
    CHECK(live.fieldForces[1].strength == 3.0f);
    CHECK(live.fieldForces[1].field == "swirl");
}

// ---- ADR-040: lifetime curves, velocity stretching and the trail memory budget ----------------

TEST_CASE("Lifetime curves evaluate as clamped piecewise-linear ramps", "[scene][particles][curves]") {
    scene::ParticleCurve curve;
    CHECK_FALSE(curve.active());
    curve.keys = {{0.0f, 0.0f}, {0.25f, 1.0f}, {0.75f, 0.5f}, {1.0f, 0.0f}};
    CHECK(curve.active());
    // Clamped outside the first and last key.
    CHECK(curve.evaluate(-1.0f) == Catch::Approx(0.0f));
    CHECK(curve.evaluate(0.0f) == Catch::Approx(0.0f));
    CHECK(curve.evaluate(2.0f) == Catch::Approx(0.0f));
    // Hand-computed interpolations.
    CHECK(curve.evaluate(0.125f) == Catch::Approx(0.5f));          // half way up 0 -> 1
    CHECK(curve.evaluate(0.25f) == Catch::Approx(1.0f));           // exactly on a key
    CHECK(curve.evaluate(0.5f) == Catch::Approx(0.75f));           // half way 1 -> 0.5
    CHECK(curve.evaluate(0.75f) == Catch::Approx(0.5f));
    CHECK(curve.evaluate(0.875f) == Catch::Approx(0.25f));         // half way 0.5 -> 0
    // A single key is a constant, and no keys is the fallback.
    scene::ParticleCurve one;
    one.keys = {{0.4f, 3.0f}};
    CHECK(one.evaluate(0.0f) == Catch::Approx(3.0f));
    CHECK(one.evaluate(1.0f) == Catch::Approx(3.0f));

    scene::ParticleColorCurve colors;
    colors.keys = {{0.0f, {1.0f, 0.0f, 0.0f}}, {1.0f, {0.0f, 0.0f, 1.0f}}};
    const glm::vec3 mid = colors.evaluate(0.5f);
    CHECK(mid.r == Catch::Approx(0.5f));
    CHECK(mid.g == Catch::Approx(0.0f));
    CHECK(mid.b == Catch::Approx(0.5f));
    CHECK(colors.evaluate(-0.5f).r == Catch::Approx(1.0f));
    CHECK(colors.evaluate(9.0f).b == Catch::Approx(1.0f));
}

TEST_CASE("Velocity stretch length matches the analytic formula", "[scene][particles][stretch]") {
    scene::ParticleSystem s;
    s.velocityStretch = 2.0f;
    s.stretchMax = 0.5f;
    s.stretchMin = 0.0f;
    const float shutter = 1.0f / 60.0f; // 180 degrees at 30 fps
    // length = speed * shutter * stretch, clamped to stretchMax.
    CHECK(scene::particleStretchLength(3.0f, shutter, s) == Catch::Approx(3.0f * shutter * 2.0f));
    CHECK(scene::particleStretchLength(0.0f, shutter, s) == Catch::Approx(0.0f));
    CHECK(scene::particleStretchLength(100.0f, shutter, s) == Catch::Approx(0.5f)); // capped
    // A zero shutter angle is exactly no stretch, whatever the speed.
    CHECK(scene::particleStretchLength(100.0f, 0.0f, s) == Catch::Approx(0.0f));
    // Off by default.
    scene::ParticleSystem round;
    CHECK(scene::particleStretchLength(50.0f, shutter, round) == Catch::Approx(0.0f));
    // The minimum keeps slow particles perfectly round rather than slightly oval.
    s.stretchMin = 0.05f;
    CHECK(scene::particleStretchLength(1.0f, shutter, s) == Catch::Approx(0.0f)); // 0.033 < 0.05
    CHECK(scene::particleStretchLength(3.0f, shutter, s) == Catch::Approx(0.1f));
}

TEST_CASE("The trail memory budget refuses over-large ribbon systems", "[scene][particles][trails]") {
    scene::ParticleSystem hero;
    hero.name = "arcs";
    hero.capacity = 32768;
    hero.trailEnabled = true;
    hero.trailLength = 32;
    // 32 k particles keeping 31 previous positions each: 16 bytes a point.
    CHECK(scene::trailHistoryPoints(hero) == 31);
    CHECK(scene::trailMemoryBytes(hero) == 32768ull * 31 * 16);
    CHECK(scene::trailMemoryBytes(hero) < scene::kMaxTrailBytes);
    CHECK(scene::validateParticleSystem(hero).has_value());

    scene::ParticleSystem crowd = hero;
    crowd.name = "dust";
    crowd.capacity = 1u << 20; // a million particles with trails is 496 MiB
    auto refused = scene::validateParticleSystem(crowd);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message.find("budget") != std::string::npos);
    // The same system without trails costs nothing and is accepted.
    crowd.trailEnabled = false;
    CHECK(scene::trailMemoryBytes(crowd) == 0);
    CHECK(scene::validateParticleSystem(crowd).has_value());

    scene::ParticleSystem badLength = hero;
    badLength.trailLength = 64; // over kMaxTrailPoints
    CHECK_FALSE(scene::validateParticleSystem(badLength).has_value());
    scene::ParticleSystem badStride = hero;
    badStride.trailStride = 0;
    CHECK_FALSE(scene::validateParticleSystem(badStride).has_value());

    scene::ParticleSystem unsorted;
    unsorted.sizeCurve.keys = {{0.5f, 1.0f}, {0.2f, 0.0f}};
    CHECK_FALSE(scene::validateParticleSystem(unsorted).has_value());
    scene::ParticleSystem tooMany;
    for (int i = 0; i <= scene::kMaxCurveKeys; ++i) {
        tooMany.opacityCurve.keys.push_back({static_cast<float>(i) * 0.1f, 1.0f});
    }
    CHECK_FALSE(scene::validateParticleSystem(tooMany).has_value());
}

TEST_CASE("a particle system's direction is the scene's until something drives it", "[particles]") {
    avgen::scene::ParticleSystem sys;
    sys.name = "stream";
    sys.direction = glm::vec3(0.5f, -3.0f, 0.0f); // not unit length: it must arrive as it was written
    avgen::params::ParameterSet ps;
    const auto p = avgen::scene::registerParticleParameters(ps, sys);
    avgen::scene::ParticleSystem live = sys;
    avgen::scene::applyParticleParameters(p, sys, live);
    CHECK(live.direction == sys.direction);
    REQUIRE(ps.find("particles/stream/direction") != nullptr);
    p.direction->setBase(glm::vec3(1.0f, 0.0f, 0.0f));
    ps.resetFinals();
    avgen::scene::applyParticleParameters(p, sys, live);
    CHECK(live.direction == glm::vec3(1.0f, 0.0f, 0.0f));
}

TEST_CASE("every parameter pointer a particle system keeps is one it registered, optional blocks included",
          "[particles][params]") {
    // The walk that unregisters a deleted particle node (forEachParticleParam in composition.cpp) is guarded by a
    // static_assert on the struct's size. This is the other half: with every optional block on, each pointer in the
    // struct is set and names a parameter of this system, so the walk has all of them to visit and none is orphaned.
    avgen::scene::ParticleSystem sys;
    sys.name = "full";
    sys.latent.sdf = "shape";
    sys.latent.tendons.curves = {{glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f)}};
    sys.latent.heat.enabled = true;
    sys.shards.enabled = true;
    sys.density.enabled = true;
    sys.shape2d = avgen::scene::ParticleShape::Flake;
    avgen::params::ParameterSet ps;
    const auto p = avgen::scene::registerParticleParameters(ps, sys);
    static_assert(sizeof(p) % sizeof(void*) == 0);
    const void* const* slots = reinterpret_cast<const void* const*>(&p);
    std::size_t set = 0;
    for (std::size_t i = 0; i < sizeof(p) / sizeof(void*); ++i) {
        set += slots[i] != nullptr ? 1U : 0U;
    }
    std::size_t registered = 0;
    for (const avgen::params::IParameter* q : ps.ordered()) {
        registered += q->path().starts_with("particles/full/") ? 1U : 0U;
    }
    CHECK(set == registered);
    CHECK(registered > 0);
    CHECK(p.latentCoherence != nullptr);
    CHECK(p.tendonSpeed != nullptr);
    CHECK(p.heatInject != nullptr);
    CHECK(p.shardFraction != nullptr);
    CHECK(p.densityWeight != nullptr);
    CHECK(p.flakeTemper != nullptr);
    CHECK(p.direction != nullptr);
}

TEST_CASE("an emitter far from the origin keeps its place through its parameters", "[particles][pass2]") {
    // The position's hard range was +-1000 m and clamped a campfire placed 1.35 km out (Art Pass 2, M1b).
    avgen::scene::ParticleSystem sys;
    sys.name = "far";
    sys.position = glm::vec3(74.0f, 2.0f, 1350.0f);
    sys.attractorPosition = glm::vec3(-2500.0f, 0.0f, 4000.0f);
    avgen::params::ParameterSet ps;
    const auto p = avgen::scene::registerParticleParameters(ps, sys);
    avgen::scene::ParticleSystem live = sys;
    avgen::scene::applyParticleParameters(p, sys, live);
    CHECK(live.position.z == Catch::Approx(1350.0f));
    CHECK(live.attractorPosition.x == Catch::Approx(-2500.0f));
    CHECK(live.attractorPosition.z == Catch::Approx(4000.0f));
}

// ---- ADR-2393: the one emitCount path, the ring's ledger, the budget warning -------------------------------------

TEST_CASE("particleEmitCount is a function of the timeline: floor(rate t) - floor(rate (t - dt)), plus the burst",
          "[scene][particles][adr2393]") {
    scene::ParticleSystem s;
    s.name = "rain";
    s.capacity = 4096;
    s.spawnRate = 100.0f;
    // the running total at t is floor(rate t), however the frames are cut (32 fps: every instant is exact in binary, so
    // t - dt is the previous frame's instant and the floors telescope)
    std::uint64_t total = 0;
    for (int k = 0; k <= 96; ++k) {
        total += scene::particleEmitCount(s, k / 32.0, k == 0 ? 0.0 : 1.0 / 32.0, 1.0);
    }
    CHECK(total == 300); // 3 s at 100 a second
    // a first tick owes no rate, and a burst is added whole whatever the step
    CHECK(scene::particleEmitCount(s, 2.0, 0.0, 1.0) == 0);
    s.burst = 7.0f;
    CHECK(scene::particleEmitCount(s, 2.0, 0.0, 1.0) == 7);
    // the quality tier's scale multiplies the rate, never the burst; the pool bounds the frame
    s.burst = 0.0f;
    CHECK(scene::particleEmitCount(s, 1.0, 0.1, 0.5) == 5);
    s.capacity = 64;
    CHECK(scene::particleEmitCount(s, 1.0, 0.1, 100.0) == 64);
    s.enabled = false;
    CHECK(scene::particleEmitCount(s, 1.0, 0.1, 1.0) == 0);
}

TEST_CASE("the spawn ledger's headroom is the slots not provably live; the rest are withheld",
          "[scene][particles][adr2393]") {
    scene::SpawnLedger ledger;
    constexpr std::uint32_t capacity = 100;
    constexpr double life = 1.0;
    CHECK(ledger.headroom(0.0, capacity, life) == 100);
    ledger.add(0.0, 60, life);
    CHECK(ledger.headroom(0.5, capacity, life) == 40);
    ledger.add(0.5, 30, life);
    CHECK(ledger.total() == 90);
    CHECK(ledger.firstSlot(capacity) == 90);
    // at 0.9 s the 60 born at 0.0 s are 0.9 s old: they may be alive, so 10 slots are free and 20 of 30 are withheld
    CHECK(ledger.headroom(0.9, capacity, life) == 10);
    ledger.withhold(0.9, 20);
    ledger.add(0.9, 10, life);
    CHECK(ledger.total() == 100);
    CHECK(ledger.withheld() == 20);
    CHECK(ledger.firstWithheldTime() == 0.9);
    // at 1.2 s the first 60 are dead by age: 60 slots free again; the ring head is slot 0
    CHECK(ledger.headroom(1.2, capacity, life) == 60);
    CHECK(ledger.firstSlot(capacity) == 0);
    // a disabled system's pool is emptied: S carries on, the whole pool is free
    ledger.forgetWindow();
    CHECK(ledger.headroom(1.3, capacity, life) == 100);
    CHECK(ledger.total() == 100);
    // fill-once: a pool filled in one frame with a lifetime longer than the film never has a free slot again
    scene::SpawnLedger once;
    once.add(0.0, 100, 1000.0);
    CHECK(once.headroom(500.0, capacity, 1000.0) == 0);
    CHECK(once.headroom(1001.0, capacity, 1000.0) == 100);
}

TEST_CASE("the ring budget warns for a system whose spawns per lifetime exceed its pool, and only then",
          "[scene][particles][adr2393]") {
    scene::ParticleSystem fits;
    fits.name = "metered";
    fits.capacity = 8192;
    fits.spawnRate = 3000.0f;
    fits.lifetimeMax = 0.5f;
    CHECK(scene::particleRingBudgetWarning(fits).empty());
    scene::ParticleSystem over = fits;
    over.name = "saturated";
    over.capacity = 256;
    const std::string warning = scene::particleRingBudgetWarning(over);
    CHECK_FALSE(warning.empty());
    CHECK(warning.find("'saturated'") != std::string::npos);
    CHECK(warning.find("256") != std::string::npos);
    // a standing burst counts: 600 a frame into 512 slots
    scene::ParticleSystem burst;
    burst.name = "flash";
    burst.capacity = 512;
    burst.spawnRate = 0.0f;
    burst.burst = 600.0f;
    CHECK_FALSE(scene::particleRingBudgetWarning(burst).empty());
}
