// Hybrid RT H3.1 (ADR-2252, ADR-2253): the tracer's side of a hybrid job -- the raster-owned surfaces it passes
// through, the held-out background and the coverage it counts, the raster's identifiers -- and emitters chosen by
// their power.

#include "pathtrace/denoise.hpp"
#include "pathtrace/hybrid_frame.hpp"
#include "pathtrace/path_tracer.hpp"
#include "pathtrace/snapshot.hpp"
#include "scene/material_program.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/procedural.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>

using namespace avgen;
using Catch::Approx;

namespace {

const pathtrace::Capability* row(const pathtrace::Snapshot& snap, const std::string& feature) {
    for (const auto& c : snap.capabilities.entries) {
        if (c.feature == feature) return &c;
    }
    return nullptr;
}

// An opaque wall, and in front of it one of each surface the raster draws itself in a hybrid job.
scene::Scene rasterOwnedScene() {
    scene::Scene s;
    s.environment.sky.enabled = false;
    s.environment.backgroundColor = glm::vec3(0.0f);
    scene::Entity& wall = s.addEntity("wall", s.addMesh(scene::makeQuad(5.0f)));
    wall.transform.position = glm::vec3(0.0f, 0.0f, -3.0f);
    const scene::MeshId quad = s.addMesh(scene::makeQuad(0.5f));
    scene::Entity& glass = s.addEntity("glass", quad);
    glass.material.alphaMode = scene::AlphaMode::Blend;
    glass.material.opacity = 0.3f;
    scene::Entity& water = s.addEntity("water", quad);
    water.style = scene::MeshStyle::Water;
    water.transform.position = glm::vec3(1.0f, 0.0f, 0.0f);
    scene::Entity& grid = s.addEntity("grid", quad);
    grid.style = scene::MeshStyle::Grid;
    grid.transform.position = glm::vec3(-1.0f, 0.0f, 0.0f);
    scene::Entity& lens = s.addEntity("lens", quad);
    lens.material.refraction.transmission = 1.0f;
    lens.transform.position = glm::vec3(0.0f, 1.0f, 0.0f);
    s.camera.position = glm::vec3(0.0f, 0.0f, 4.0f);
    s.camera.target = glm::vec3(0.0f);
    return s;
}

} // namespace

TEST_CASE("a hybrid snapshot passes through the surfaces the raster draws itself, and says so",
          "[unit][pathtrace][hybrid][adr2252]") {
    const scene::Scene s = rasterOwnedScene();
    const pathtrace::Snapshot traced = pathtrace::buildSnapshot(s);
    pathtrace::SnapshotOptions options;
    options.rasterOwnedPassThrough = true;
    const pathtrace::Snapshot hybrid = pathtrace::buildSnapshot(s, nullptr, 0.0, options);
    // The control: a trace keeps every surface (blend traced opaque, water as its sheet).
    CHECK(traced.meshes.size() == 5);
    REQUIRE(hybrid.meshes.size() == 1);
    CHECK(hybrid.meshes[0].entityName == "wall");
    const pathtrace::Capability* owned = row(hybrid, "raster-owned surface");
    REQUIRE(owned != nullptr);
    CHECK(owned->support == pathtrace::Support::Composited);
    CHECK(owned->count == 4);
    CHECK(row(traced, "raster-owned surface") == nullptr);
    // The trace reports blend as unsupported; the hybrid does not, because the raster draws it.
    REQUIRE(row(traced, "alpha-blended material") != nullptr);
    CHECK(row(hybrid, "alpha-blended material") == nullptr);
    CHECK(pathtrace::supportName(pathtrace::Support::Composited) == "composited");
}

TEST_CASE("the raster-owned predicates follow the raster's draw lists", "[unit][pathtrace][hybrid][adr2252]") {
    scene::Entity e;
    CHECK_FALSE(pathtrace::rasterOwnedEntity(e, false));
    e.material.alphaMode = scene::AlphaMode::Mask;
    CHECK_FALSE(pathtrace::rasterOwnedEntity(e, false)); // a mask is drawn opaque, and traced
    e.material.alphaMode = scene::AlphaMode::Blend;
    CHECK(pathtrace::rasterOwnedEntity(e, true)); // blend is blended skinned or not
    e.material.alphaMode = scene::AlphaMode::Opaque;
    e.material.refraction.transmission = 1.0f;
    CHECK(pathtrace::rasterOwnedEntity(e, false));
    CHECK_FALSE(pathtrace::rasterOwnedEntity(e, true)); // the raster draws skinned glass opaque
    scene::ProceduralGeometry p;
    p.material.alphaMode = scene::AlphaMode::Blend;
    CHECK_FALSE(pathtrace::rasterOwnedProcedural(p)); // procedural blend is drawn opaque by the raster
    p.material.refraction.transmission = 1.0f;
    CHECK(pathtrace::rasterOwnedProcedural(p));
}

TEST_CASE("a hybrid snapshot reports the raster-side features as composited, a trace as unsupported",
          "[unit][pathtrace][hybrid][adr2252]") {
    scene::Scene s = rasterOwnedScene();
    s.stars.on = true;
    s.environment.volumeDensity = 0.01f;
    pathtrace::SnapshotOptions options;
    options.rasterOwnedPassThrough = true;
    const pathtrace::Snapshot traced = pathtrace::buildSnapshot(s);
    const pathtrace::Snapshot hybrid = pathtrace::buildSnapshot(s, nullptr, 0.0, options);
    for (const char* feature : {"stars", "volumetrics"}) {
        INFO(feature);
        REQUIRE(row(traced, feature) != nullptr);
        REQUIRE(row(hybrid, feature) != nullptr);
        CHECK(row(traced, feature)->support == pathtrace::Support::Unsupported);
        CHECK(row(hybrid, feature)->support == pathtrace::Support::Composited);
    }
}

TEST_CASE("a holdout render leaves the background to the raster and counts the samples that hit",
          "[unit][pathtrace][hybrid][adr2252]") {
    // A lit card in the middle of a black sky; the sky has a colour so a held-out miss is visibly not it.
    scene::Scene s;
    s.environment.sky.enabled = false;
    s.environment.backgroundColor = glm::vec3(0.3f, 0.5f, 0.7f);
    scene::Entity& card = s.addEntity("card", s.addMesh(scene::makeQuad(0.5f)));
    card.material.unlit = true;
    card.material.baseColor = glm::vec3(0.8f, 0.2f, 0.1f);
    card.material.roughness = 0.35f;
    s.camera.position = glm::vec3(0.0f, 0.0f, 4.0f);
    s.camera.target = glm::vec3(0.0f);
    s.camera.lens.useExplicitFov = true;
    s.camera.fovYRadians = 0.4f;
    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    pathtrace::TraceSettings t;
    t.width = 24;
    t.height = 24;
    t.samplesPerPixel = 16;
    t.maxDepth = 1;
    t.captureFeatures = true;
    pathtrace::Framebuffer plain;
    pathtrace::Framebuffer held;
    {
        pathtrace::PathTracer tracer;
        REQUIRE(tracer.render(snap, t, plain).has_value());
    }
    t.holdout = true;
    {
        pathtrace::PathTracer tracer;
        REQUIRE(tracer.render(snap, t, held).has_value());
    }
    REQUIRE(held.coverage.size() == static_cast<std::size_t>(24 * 24));
    // A corner misses everything: no radiance, no coverage, no depth (the control: the plain trace sees the sky).
    CHECK(held.coverage[0] == 0.0f);
    CHECK(held.radiance[0] == glm::vec3(0.0f));
    CHECK(held.depth[0] < 0.0f);
    CHECK(plain.radiance[0].z > 0.0f);
    // The centre is the card on every sample, and exactly the plain trace's value there.
    const std::size_t centre = 12 * 24 + 12;
    CHECK(held.coverage[centre] == 16.0f);
    CHECK(held.radiance[centre] == plain.radiance[centre]);
    CHECK(held.roughness[centre] == Approx(16.0f * 0.35f));
    CHECK(held.depth[centre] == Approx(4.0f));
    // Somewhere on the card's edge a pixel is partly covered, and it has the card's depth from a sample that hit.
    bool partial = false;
    for (std::size_t i = 0; i < held.coverage.size(); ++i) {
        if (held.coverage[i] > 0.0f && held.coverage[i] < 16.0f) {
            partial = true;
            CHECK(held.depth[i] == Approx(4.0f).epsilon(0.01));
            CHECK(held.objectId[i] >= 0.0f);
        }
    }
    CHECK(partial);
    // Holdout needs the feature buffers.
    t.captureFeatures = false;
    CHECK_FALSE(t.validate().has_value());
}

TEST_CASE("a traced id is the raster's: a procedural's is tagged procedural", "[unit][pathtrace][hybrid][adr2252]") {
    scene::Scene s;
    s.environment.sky.enabled = false;
    scene::ProceduralGeometry g;
    g.name = "box";
    g.source.kind = scene::PrimitiveKind::Box;
    g.source.size = glm::vec3(1.0f);
    g.distribution.kind = scene::DistributionKind::Grid;
    g.distribution.gridCount = glm::ivec3(1, 1, 1);
    REQUIRE(g.rebuild({}));
    s.procedurals.push_back(g);
    s.camera.position = glm::vec3(0.0f, 0.0f, 5.0f);
    s.camera.target = glm::vec3(0.0f);
    pathtrace::TraceSettings t;
    t.width = 8;
    t.height = 8;
    t.samplesPerPixel = 1;
    t.maxDepth = 1;
    t.captureFeatures = true;
    pathtrace::PathTracer tracer;
    pathtrace::Framebuffer fb;
    REQUIRE(tracer.render(pathtrace::buildSnapshot(s), t, fb).has_value());
    const float id = fb.rawObjectId()[4 * 8 + 4];
    REQUIRE(id >= 0.0f);
    CHECK(static_cast<std::uint32_t>(id) == scene::packPickId(scene::PickSpace::Procedural, 0));
}

TEST_CASE("a Mesh-mode SDF is traced as the mesh the raster draws", "[unit][pathtrace][hybrid][adr2252]") {
    scene::Scene s;
    scene::SdfObject sdf;
    sdf.name = "blob";
    sdf.renderMode = scene::SdfRenderMode::Mesh;
    sdf.transform.position = glm::vec3(3.0f, 0.0f, 0.0f);
    sdf.mesh = scene::makeCube(1.0f);
    s.sdfs.push_back(sdf);
    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    REQUIRE(snap.meshes.size() == 1);
    CHECK(snap.meshes[0].pickSpace == scene::PickSpace::Sdf);
    CHECK(snap.meshes[0].positions[0].x > 1.5f); // under the object's transform
    REQUIRE(row(snap, "SDF object (mesh)") != nullptr);
    // The control: a Raymarch object has no mesh and is still reported unsupported.
    s.sdfs[0].renderMode = scene::SdfRenderMode::Raymarch;
    const pathtrace::Snapshot marched = pathtrace::buildSnapshot(s);
    CHECK(marched.meshes.empty());
    REQUIRE(row(marched, "SDF object (raymarch)") != nullptr);
}

TEST_CASE("emitters are chosen by power, and the three strategies still agree", "[unit][pathtrace][mis][adr2253]") {
    // A floor lit by one bright and one dim emitter of equal area, and a third whose program keeps it dark.
    scene::Scene s;
    s.environment.sky.enabled = false;
    s.environment.backgroundColor = glm::vec3(0.0f);
    scene::Entity& floor = s.addEntity("floor", s.addMesh(scene::makePlane(8.0f, 1)));
    floor.material.baseColor = glm::vec3(0.6f);
    floor.material.roughness = 0.8f;
    const scene::MeshId panel = s.addMesh(scene::makeQuad(0.5f));
    const auto lamp = [&](const char* name, float x, float intensity) -> scene::Entity& {
        scene::Entity& e = s.addEntity(name, panel);
        e.transform.position = glm::vec3(x, 2.0f, 0.0f);
        e.transform.rotation = glm::angleAxis(1.5707963f, glm::vec3(1.0f, 0.0f, 0.0f)); // facing down
        e.material.baseColor = glm::vec3(0.0f);
        e.material.emissiveColor = glm::vec3(1.0f);
        e.material.emissiveIntensity = intensity;
        e.material.doubleSided = true;
        return e;
    };
    lamp("bright", -1.5f, 40.0f);
    lamp("dim", 1.5f, 0.4f);
    scene::MaterialProgram off;
    off.name = "off";
    scene::MaterialOp zero;
    zero.kind = scene::MaterialOpKind::Constant;
    zero.constant = glm::vec4(0.0f);
    zero.dst = 0;
    off.ops = {zero};
    off.emissionRegister = 0;
    s.materialPrograms.push_back(off);
    lamp("dark", 0.0f, 1.0f).material.program = "off";
    s.camera.position = glm::vec3(0.0f, 1.5f, 6.0f);
    s.camera.target = glm::vec3(0.0f);
    s.camera.lens.useExplicitFov = true;
    s.camera.fovYRadians = 0.8f;

    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    pathtrace::SnapshotOptions areaOnly;
    areaOnly.emitterPowerWeighting = false;
    const pathtrace::Snapshot control = pathtrace::buildSnapshot(s, nullptr, 0.0, areaOnly);
    REQUIRE(snap.emitterGroups.size() == 3);
    const auto weightOf = [](const pathtrace::Snapshot& sn, std::uint32_t mesh) {
        return sn.emitterGroups[static_cast<std::size_t>(sn.meshEmitterGroup[mesh])].weight;
    };
    // Meshes 1, 2, 3: bright, dim, dark. Equal areas: the control weighs them equally.
    CHECK(weightOf(control, 1) == Approx(weightOf(control, 2)));
    CHECK(weightOf(snap, 1) / weightOf(snap, 2) == Approx(100.0f).epsilon(1e-3));
    // The dark one keeps the floor: 1% of the mean lit power per unit area, never zero.
    CHECK(weightOf(snap, 3) > 0.0f);
    CHECK(weightOf(snap, 3) < 0.02f * weightOf(snap, 1));

    pathtrace::TraceSettings t;
    t.width = 48;
    t.height = 32;
    t.samplesPerPixel = 128;
    t.maxDepth = 1;
    t.russianRouletteDepth = 0;
    const auto meanWith = [&](const pathtrace::Snapshot& sn, pathtrace::TraceSettings::Strategy strategy) {
        pathtrace::TraceSettings arm = t;
        arm.strategy = strategy;
        pathtrace::PathTracer tracer;
        pathtrace::Framebuffer fb;
        REQUIRE(tracer.render(sn, arm, fb).has_value());
        return fb.meanLuminance();
    };
    const double mis = meanWith(snap, pathtrace::TraceSettings::Strategy::Mis);
    const double light = meanWith(snap, pathtrace::TraceSettings::Strategy::LightOnly);
    const double bsdf = meanWith(snap, pathtrace::TraceSettings::Strategy::BsdfOnly);
    const double area = meanWith(control, pathtrace::TraceSettings::Strategy::Mis);
    INFO("mis " << mis << " light " << light << " bsdf " << bsdf << " area-weighted mis " << area);
    REQUIRE(mis > 1e-3);
    CHECK(light == Approx(mis).epsilon(0.04));
    CHECK(bsdf == Approx(mis).epsilon(0.04));
    CHECK(area == Approx(mis).epsilon(0.03)); // the same image, chosen differently
}

TEST_CASE("a holdout trace becomes a traced frame: the surface where most samples hit, the sky elsewhere",
          "[unit][pathtrace][hybrid][adr2256]") {
    pathtrace::Framebuffer fb;
    fb.resize(3, 1);
    fb.sampleCount = 8;
    fb.normal.assign(3, glm::vec3(0.0f));
    fb.emission.assign(3, glm::vec3(0.0f));
    fb.depth.assign(3, -1.0f);
    fb.objectId.assign(3, -1.0f);
    fb.coverage.assign(3, 0.0f);
    fb.roughness.assign(3, 0.0f);
    // pixel 0: fully covered; pixel 1: 5 of 8 samples hit; pixel 2: 3 of 8 (the sky wins)
    const float hits[3] = {8.0f, 5.0f, 3.0f};
    for (std::size_t i = 0; i < 3; ++i) {
        fb.coverage[i] = hits[i];
        fb.radiance[i] = glm::vec3(2.0f, 1.0f, 0.5f) * hits[i]; // a miss contributes nothing
        fb.emission[i] = glm::vec3(0.25f) * hits[i];
        fb.normal[i] = glm::vec3(0.0f, 0.0f, 3.0f);
        fb.roughness[i] = 0.5f * hits[i];
        fb.depth[i] = 7.0f;
        fb.objectId[i] = static_cast<float>(scene::packPickId(scene::PickSpace::Procedural, 41));
    }
    const rendering::TracedFrame f = pathtrace::tracedFrameFrom(fb);
    REQUIRE(f.valid());
    for (const std::size_t i : {0u, 1u}) {
        INFO("pixel " << i);
        CHECK(f.radianceDepth[i] == glm::vec4(2.0f, 1.0f, 0.5f, 7.0f)); // the surface's mean, not blended with sky
        CHECK(f.normalRoughness[i] == glm::vec4(0.0f, 0.0f, 1.0f, 0.5f));
        CHECK(f.emission[i].x == Approx(0.25f));
        CHECK(f.ids[i] == rendering::packTracedIds(static_cast<float>(scene::packPickId(scene::PickSpace::Procedural, 41)),
                                                   42.0f));
    }
    CHECK(f.radianceDepth[2].w <= 0.0f);
    // A frame that is not a holdout trace is all misses, never a guess.
    pathtrace::Framebuffer plain;
    plain.resize(2, 2);
    plain.sampleCount = 4;
    const rendering::TracedFrame none = pathtrace::tracedFrameFrom(plain);
    REQUIRE(none.valid());
    for (const glm::vec4& rd : none.radianceDepth) CHECK(rd.w <= 0.0f);
}

TEST_CASE("the raster's fallback hemisphere is reported, not silently missing from the trace",
          "[unit][pathtrace][coverage][adr2258]") {
    scene::Scene s = rasterOwnedScene(); // no map, no analytic sky
    REQUIRE(s.environment.fallbackAmbient);
    const pathtrace::Snapshot on = pathtrace::buildSnapshot(s);
    REQUIRE(row(on, "fallback ambient") != nullptr);
    CHECK(row(on, "fallback ambient")->support == pathtrace::Support::Unsupported);
    s.environment.fallbackAmbient = false; // the control: a scene that asks for none has nothing to report
    CHECK(row(pathtrace::buildSnapshot(s), "fallback ambient") == nullptr);
    s.environment.fallbackAmbient = true;
    s.environment.sky.enabled = true; // with an IBL the raster has no fallback either
    CHECK(row(pathtrace::buildSnapshot(s), "fallback ambient") == nullptr);
}

TEST_CASE("a denoised holdout trace changes colour only, and only where the trace owns the pixel",
          "[unit][pathtrace][hybrid][denoise][adr2259]") {
    // A lit card in a held-out sky, traced at few samples so there is noise to remove.
    scene::Scene s;
    s.environment.sky.enabled = false;
    s.environment.backgroundColor = glm::vec3(0.3f, 0.5f, 0.7f);
    scene::Entity& card = s.addEntity("card", s.addMesh(scene::makeQuad(0.6f)));
    card.material.baseColor = glm::vec3(0.8f, 0.4f, 0.2f);
    card.material.roughness = 0.7f;
    scene::PunctualLight key;
    key.name = "key";
    key.type = scene::PunctualLight::Type::Sphere;
    key.position = glm::vec3(1.0f, 1.0f, 2.0f);
    key.radius = 0.3f;
    key.intensity = 20.0f;
    key.enabled = true;
    s.lights.push_back(key);
    s.camera.position = glm::vec3(0.0f, 0.0f, 3.0f);
    s.camera.target = glm::vec3(0.0f);
    s.camera.lens.useExplicitFov = true;
    s.camera.fovYRadians = 0.6f;
    pathtrace::TraceSettings t;
    t.width = 48;
    t.height = 32;
    t.samplesPerPixel = 4;
    t.maxDepth = 2;
    t.captureFeatures = true;
    t.holdout = true;
    pathtrace::PathTracer tracer;
    pathtrace::Framebuffer fb;
    REQUIRE(tracer.render(pathtrace::buildSnapshot(s), t, fb).has_value());
    if (!pathtrace::denoiseAvailable()) {
        // The control in a build without OIDN: a refusal, never the image passed through.
        CHECK_FALSE(pathtrace::denoiseHoldout(fb).has_value());
        return;
    }
    const pathtrace::Framebuffer before = fb;
    REQUIRE(pathtrace::denoiseHoldout(fb).has_value());
    CHECK(fb.depth == before.depth);
    CHECK(fb.objectId == before.objectId);
    CHECK(fb.coverage == before.coverage);
    CHECK(fb.emission == before.emission);
    const rendering::TracedFrame a = pathtrace::tracedFrameFrom(before);
    const rendering::TracedFrame b = pathtrace::tracedFrameFrom(fb);
    std::size_t surface = 0;
    std::size_t changed = 0;
    for (std::size_t i = 0; i < a.pixels(); ++i) {
        CHECK(a.radianceDepth[i].w == b.radianceDepth[i].w); // depth, and which pixels are the trace's
        if (a.radianceDepth[i].w <= 0.0f) {
            CHECK(b.radianceDepth[i] == a.radianceDepth[i]); // the raster's pixels are never touched
            continue;
        }
        ++surface;
        changed += glm::vec3(b.radianceDepth[i]) != glm::vec3(a.radianceDepth[i]) ? 1 : 0;
    }
    REQUIRE(surface > 100);
    CHECK(changed > surface / 2); // the live arm: the filter did act on the surface
    // and it keeps the energy: the denoised surface's mean radiance within 5% of a converged (256 spp) holdout trace
    // of the same pixels. Not of the 4 spp input: a 4 spp mean carries the fireflies the filter is there to remove.
    pathtrace::TraceSettings refSettings = t;
    refSettings.samplesPerPixel = 256;
    pathtrace::PathTracer refTracer;
    pathtrace::Framebuffer refFb;
    REQUIRE(refTracer.render(pathtrace::buildSnapshot(s), refSettings, refFb).has_value());
    const rendering::TracedFrame ref = pathtrace::tracedFrameFrom(refFb);
    double mr = 0.0;
    double mb = 0.0;
    for (std::size_t i = 0; i < a.pixels(); ++i) {
        if (a.radianceDepth[i].w <= 0.0f || ref.radianceDepth[i].w <= 0.0f) continue;
        mr += ref.radianceDepth[i].x + ref.radianceDepth[i].y + ref.radianceDepth[i].z;
        mb += b.radianceDepth[i].x + b.radianceDepth[i].y + b.radianceDepth[i].z;
    }
    CHECK(mb == Approx(mr).epsilon(0.05));
}
