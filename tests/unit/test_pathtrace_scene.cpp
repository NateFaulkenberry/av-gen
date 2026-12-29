// AV Gen scene integration (ADR-351 Phase 5): CPU skinning and procedural scatter.
//
// Phase 5's risk is not that a feature is missing -- it is that a feature appears to work while
// putting geometry in the wrong place. A character rendered in its bind pose looks like a
// character; a scatter rendered at the origin looks like an object. Both need arms that check
// WHERE the geometry ended up, not just that some arrived.

#include "pathtrace/path_tracer.hpp"
#include "pathtrace/snapshot.hpp"
#include "scene/animation.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/procedural.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <limits>

using namespace avgen;
using Catch::Approx;

namespace {

// Axis-aligned bounds of every triangle the snapshot will actually trace.
struct Bounds {
    glm::vec3 lo{std::numeric_limits<float>::max()};
    glm::vec3 hi{std::numeric_limits<float>::lowest()};
    bool empty = true;
};

// World-space bounds of everything the snapshot will trace, INCLUDING instanced geometry, whose
// source is in object space and only reaches the world through its transforms. A bounds helper that
// ignored the transforms would report every scatter sitting at the origin.
Bounds snapshotBounds(const pathtrace::Snapshot& s) {
    Bounds b;
    for (const auto& m : s.meshes) {
        for (const auto& p : m.positions) {
            b.lo = glm::min(b.lo, p);
            b.hi = glm::max(b.hi, p);
            b.empty = false;
        }
    }
    for (const auto& o : s.instanced) {
        for (const auto& xf : o.transforms) {
            for (const auto& p : o.source.positions) {
                const glm::vec3 w = glm::vec3(xf * glm::vec4(p, 1.0f));
                b.lo = glm::min(b.lo, w);
                b.hi = glm::max(b.hi, w);
                b.empty = false;
            }
        }
    }
    return b;
}

// A one-bone rig whose single joint is translated, so "was the palette applied?" has a visible
// answer: the mesh is modelled at the origin and the joint moves it.
scene::Scene skinnedScene(glm::vec3 jointOffset, bool evaluatePalette) {
    scene::Scene s;
    scene::MeshData mesh = scene::makeCube(0.5f);
    mesh.skin.assign(mesh.vertices.size(), scene::SkinInfluence{});
    for (auto& inf : mesh.skin) {
        inf.joints[0] = 0;
        inf.weights = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
    }
    const scene::MeshId id = s.addMesh(std::move(mesh));

    scene::SkinnedRig rig;
    if (evaluatePalette) rig.palette = {glm::translate(glm::mat4(1.0f), jointOffset)};
    s.rigs.push_back(std::move(rig));

    scene::Entity& e = s.addEntity("character", id);
    e.rig = 0;
    return s;
}

} // namespace

TEST_CASE("CPU skinning puts the mesh where the joint palette says", "[unit][pathtrace][skinning]") {
    // The cube is modelled at the origin with half-extent 0.5. A joint translated by +4 in X must
    // move every vertex with it, so the bounds become [3.5, 4.5] in X.
    const pathtrace::Snapshot posed = pathtrace::buildSnapshot(skinnedScene({4.0f, 0.0f, 0.0f}, true));
    REQUIRE(posed.meshes.size() == 1);
    const Bounds b = snapshotBounds(posed);
    REQUIRE_FALSE(b.empty);
    INFO("x " << b.lo.x << ".." << b.hi.x);
    REQUIRE(b.lo.x == Approx(3.5f).margin(1e-4));
    REQUIRE(b.hi.x == Approx(4.5f).margin(1e-4));
    // The other axes are untouched by a pure X translation.
    REQUIRE(b.lo.y == Approx(-0.5f).margin(1e-4));
    REQUIRE(b.hi.z == Approx(0.5f).margin(1e-4));

    // CONTROL: the same scene with the joint at the origin must leave the cube at the origin. If
    // the palette were being ignored, BOTH arms would produce a cube at the origin and the arm
    // above would be the only one that failed -- this pins that it is the palette doing the work.
    const pathtrace::Snapshot atOrigin = pathtrace::buildSnapshot(skinnedScene({0.0f, 0.0f, 0.0f}, true));
    const Bounds o = snapshotBounds(atOrigin);
    REQUIRE(o.lo.x == Approx(-0.5f).margin(1e-4));
    REQUIRE(o.hi.x == Approx(0.5f).margin(1e-4));
}

TEST_CASE("an unposed rig is refused and reported, not drawn in its bind pose",
          "[unit][pathtrace][skinning]") {
    // Spec section 87: detect, report, do not silently alter. A rig frozen by `cullDistance` has an
    // empty palette, and its bind pose is not where the character is.
    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(skinnedScene({4.0f, 0.0f, 0.0f}, false));
    REQUIRE(snap.meshes.empty());

    const auto* cap = [&]() -> const pathtrace::Capability* {
        for (const auto& c : snap.capabilities.entries) {
            if (c.feature == "unposed rig") return &c;
        }
        return nullptr;
    }();
    REQUIRE(cap != nullptr);
    REQUIRE(cap->support == pathtrace::Support::Unsupported);
    REQUIRE(cap->count == 1);
    REQUIRE(cap->detail.find("cullDistance") != std::string::npos);

    // CONTROL: the posed version of the same scene reports nothing of the kind.
    const pathtrace::Snapshot ok = pathtrace::buildSnapshot(skinnedScene({4.0f, 0.0f, 0.0f}, true));
    REQUIRE_FALSE(ok.capabilities.anyUnsupported());
}

TEST_CASE("skinning transforms normals by the inverse transpose, not the matrix",
          "[unit][pathtrace][skinning]") {
    // A non-uniform joint scale is the case where the two differ. Scale x by 4: a face whose normal
    // is +X keeps it, but a face whose normal is +Y must STAY +Y -- under the plain matrix it would
    // be stretched and, after normalising, tilt.
    scene::Scene s = skinnedScene({0.0f, 0.0f, 0.0f}, true);
    s.rigs[0].palette = {glm::scale(glm::mat4(1.0f), glm::vec3(4.0f, 1.0f, 1.0f))};
    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    REQUIRE(snap.meshes.size() == 1);

    for (const auto& n : snap.meshes[0].normals) {
        REQUIRE(glm::length(n) == Approx(1.0f).margin(1e-4));
        // Every cube normal is axis-aligned and must remain so.
        const float m = std::max({std::abs(n.x), std::abs(n.y), std::abs(n.z)});
        INFO("normal " << n.x << "," << n.y << "," << n.z);
        REQUIRE(m == Approx(1.0f).margin(1e-3));
    }
    // And the geometry really was stretched, so the arm is live.
    const Bounds b = snapshotBounds(snap);
    REQUIRE(b.hi.x == Approx(2.0f).margin(1e-4));
    REQUIRE(b.hi.y == Approx(0.5f).margin(1e-4));
}

TEST_CASE("procedural scatter reaches the tracer at its instance transforms",
          "[unit][pathtrace][procedural]") {
    // A scatter that arrived but ignored its instance matrices would put every copy at the origin:
    // the right triangle count, the wrong picture. So this checks the BOUNDS, which only widen if
    // the instances landed where they were placed.
    scene::Scene s;
    scene::ProceduralGeometry proc;
    proc.source.kind = scene::PrimitiveKind::Box;
    proc.source.size = glm::vec3(0.4f);
    proc.material.baseColor = glm::vec3(0.4f, 0.7f, 0.3f);

    const int n = 12;
    for (int i = 0; i < n; ++i) {
        spatial::InstanceRecord r;
        r.position = glm::vec4(static_cast<float>(i) * 2.0f - 11.0f, 0.0f, 0.0f, 1.0f);
        r.rotation = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        r.scale = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        // The colour and emissive lanes as generation writes them with no variation (ADR-2246: the tracer multiplies
        // by them, as procedural.wgsl does -- a zero lane is a black instance in both renderers).
        r.color = glm::vec4(1.0f, 1.0f, 1.0f, static_cast<float>(i));
        r.emissive = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        proc.instances.push_back(r);
    }
    s.procedurals.push_back(std::move(proc));

    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    INFO("instanced objects " << snap.instanced.size() << " instances " << snap.instanceCount()
                              << " stored triangles " << snap.triangleCount());
    // Since Phase 8 these are Embree instances, so the geometry is stored ONCE and the count of
    // copies lives in `instanceCount`. The visible total is what the baked representation used to
    // store, and the gap between the two is the memory this bought.
    REQUIRE(snap.meshes.empty());
    REQUIRE(snap.instanced.size() == 1);
    REQUIRE(snap.instanceCount() == static_cast<std::size_t>(n));
    REQUIRE(snap.triangleCount() == 12u);                                    // a cube, once
    REQUIRE(snap.visibleTriangleCount() == 12u * static_cast<std::size_t>(n)); // seen n times

    const Bounds b = snapshotBounds(snap);
    REQUIRE_FALSE(b.empty);
    // Instances span x = -11 .. +11, each a cube of half-extent 0.2.
    REQUIRE(b.lo.x == Approx(-11.2f).margin(0.05));
    REQUIRE(b.hi.x == Approx(11.2f).margin(0.05));
    // CONTROL: had the transforms been ignored, every copy would sit at the origin and the bounds
    // would be the single cube's.
    REQUIRE(b.hi.x - b.lo.x > 20.0f);

    // And it is reported honestly as a degraded representation, not as full support.
    const auto* cap = [&]() -> const pathtrace::Capability* {
        for (const auto& c : snap.capabilities.entries) {
            if (c.feature == "procedural instance") return &c;
        }
        return nullptr;
    }();
    REQUIRE(cap != nullptr);
    REQUIRE(cap->support == pathtrace::Support::Degraded);
    REQUIRE(cap->count == n);
}

TEST_CASE("a scattered scene renders, and the scatter is visible in the picture",
          "[unit][pathtrace][procedural]") {
    // End to end. Numbers above say the geometry is in the right place; this says it reaches pixels.
    scene::Scene s;
    s.environment.sky.enabled = false;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.camera.position = glm::vec3(0.0f, 3.0f, 9.0f);
    s.camera.target = glm::vec3(0.0f, 0.5f, 0.0f);
    s.camera.lens.useExplicitFov = true;
    s.camera.fovYRadians = 0.9f;

    scene::PunctualLight key;
    key.type = scene::PunctualLight::Type::Directional;
    key.direction = glm::vec3(-0.3f, -1.0f, -0.4f);
    key.color = glm::vec3(1.0f);
    key.intensity = 3.0f;
    key.temperature = 6500.0f;
    s.addLight(key);

    scene::ProceduralGeometry proc;
    proc.source.kind = scene::PrimitiveKind::Box;
    proc.source.size = glm::vec3(0.8f);
    proc.material.baseColor = glm::vec3(0.2f, 0.8f, 0.3f);
    for (int i = 0; i < 9; ++i) {
        spatial::InstanceRecord r;
        r.position = glm::vec4(static_cast<float>(i) * 1.6f - 6.4f, 0.4f, 0.0f, 1.0f);
        r.rotation = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        r.scale = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        // The colour and emissive lanes as generation writes them with no variation (ADR-2246: the tracer multiplies
        // by them, as procedural.wgsl does -- a zero lane is a black instance in both renderers).
        r.color = glm::vec4(1.0f, 1.0f, 1.0f, static_cast<float>(i));
        r.emissive = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        proc.instances.push_back(r);
    }
    s.procedurals.push_back(std::move(proc));

    pathtrace::TraceSettings t;
    t.width = 160;
    t.height = 100;
    t.samplesPerPixel = 24;
    t.maxDepth = 1;
    pathtrace::PathTracer tr;
    pathtrace::Framebuffer fb;
    REQUIRE(tr.render(pathtrace::buildSnapshot(s), t, fb).has_value());
    REQUIRE_FALSE(fb.isBlack());

    // The row through the cubes must alternate lit-green and black background: count how many
    // separate runs of lit pixels there are. Nine cubes, seen head on, must not read as one blob
    // and must not read as none.
    // Scan every row and take the one the cubes actually occupy, rather than assuming a row and
    // measuring the gap between two of them. Which scanline a 0.8 m cube lands on is a property of
    // the camera, not of the thing under test.
    int runs = 0;
    int litPixels = 0;
    std::uint32_t bestRow = 0;
    for (std::uint32_t y = 0; y < fb.height; ++y) {
        int lit = 0;
        int r = 0;
        bool inRun = false;
        for (std::uint32_t x = 0; x < fb.width; ++x) {
            const bool on = fb.pixel(x, y).y > 0.02f;
            if (on) ++lit;
            if (on && !inRun) ++r;
            inRun = on;
        }
        if (lit > litPixels) {
            litPixels = lit;
            runs = r;
            bestRow = y;
        }
    }
    const std::uint32_t row = bestRow;
    INFO("best row " << row << " runs " << runs << " lit pixels " << litPixels);
    REQUIRE(litPixels > 10);      // live arm: something is there
    REQUIRE(runs >= 5);           // and it is SEVERAL objects, not one smear at the origin
    // Green, because that is the scatter's albedo -- not the background, not white.
    // The brightest lit pixel on that row, so the colour check lands on a cube rather than a gap.
    glm::vec3 mid{0.0f};
    for (std::uint32_t x = 0; x < fb.width; ++x) {
        const glm::vec3 c = fb.pixel(x, row);
        if (c.y > mid.y) mid = c;
    }
    REQUIRE(mid.y > mid.x * 1.5f);
    REQUIRE(mid.y > mid.z * 1.5f);
}

namespace {
scene::ProceduralGeometry threeBoxesAt(float x) {
    scene::ProceduralGeometry proc;
    proc.source.kind = scene::PrimitiveKind::Box;
    proc.source.size = glm::vec3(1.0f);
    for (int i = 0; i < 3; ++i) {
        spatial::InstanceRecord r;
        r.position = glm::vec4(x, 0.0f, static_cast<float>(i) * 2.0f, 1.0f);
        r.rotation = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        r.scale = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        r.color = glm::vec4(1.0f);
        r.emissive = glm::vec4(1.0f);
        proc.instances.push_back(r);
    }
    return proc;
}
} // namespace

// A sequence hides the worlds a shot is not in by clearing `visible`; the raster skips such a scatter, and the tracer
// drew it: a traced city shot had the hidden plaza's buildings standing in it.
TEST_CASE("a hidden procedural scatter is not traced", "[unit][pathtrace][procedural]") {
    scene::Scene s;
    s.procedurals.push_back(threeBoxesAt(-10.0f));
    s.procedurals.push_back(threeBoxesAt(10.0f));
    REQUIRE(pathtrace::buildSnapshot(s).instanced.size() == 2);

    s.procedurals[0].visible = false;
    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    REQUIRE(snap.instanced.size() == 1);
    CHECK(snap.instanceCount() == 3);
    CHECK(snap.instanced[0].source.entityIndex == 1); // still the scene's own index: a pick names the right object
    CHECK(snapshotBounds(snap).lo.x > 0.0f);

    // Hidden glass is not said to be left to the raster either, which draws none of it.
    s.procedurals[0].material.refraction.strength = 1.0f;
    REQUIRE(pathtrace::rasterOwnedProcedural(s.procedurals[0]));
    pathtrace::SnapshotOptions hybrid;
    hybrid.rasterOwnedPassThrough = true;
    const auto leftToRaster = [&](bool visible) {
        s.procedurals[0].visible = visible;
        const auto entries = pathtrace::buildSnapshot(s, nullptr, 0.0, hybrid).capabilities.entries;
        return std::any_of(entries.begin(), entries.end(), [](const auto& c) { return c.feature == "refractive procedural"; });
    };
    CHECK(leftToRaster(true));
    CHECK_FALSE(leftToRaster(false));
}

// ---- Embree instancing (Phase 8) -----------------------------------------------------------

TEST_CASE("procedural scatter is instanced: geometry stored once, drawn many times",
          "[unit][pathtrace][procedural][instancing]") {
    scene::Scene s;
    scene::ProceduralGeometry proc;
    proc.source.kind = scene::PrimitiveKind::Box;
    proc.source.size = glm::vec3(0.4f);
    proc.material.baseColor = glm::vec3(0.4f, 0.7f, 0.3f);
    const int n = 500;
    for (int i = 0; i < n; ++i) {
        spatial::InstanceRecord r;
        r.position = glm::vec4(static_cast<float>(i % 25) * 1.5f - 18.0f, 0.0f,
                               static_cast<float>(i / 25) * 1.5f - 15.0f, 1.0f);
        r.rotation = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        r.scale = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        // The colour and emissive lanes as generation writes them with no variation (ADR-2246: the tracer multiplies
        // by them, as procedural.wgsl does -- a zero lane is a black instance in both renderers).
        r.color = glm::vec4(1.0f, 1.0f, 1.0f, static_cast<float>(i));
        r.emissive = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        proc.instances.push_back(r);
    }
    s.procedurals.push_back(std::move(proc));

    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    REQUIRE(snap.instanced.size() == 1);
    REQUIRE(snap.instanceCount() == static_cast<std::size_t>(n));

    // The whole point: stored triangles do NOT grow with instance count.
    REQUIRE(snap.triangleCount() == 12);                 // one cube, once
    REQUIRE(snap.visibleTriangleCount() == 12u * n);     // but 500 of them are visible
    // The baked representation would have stored 6000. A 500x difference in memory is the claim.
    REQUIRE(snap.triangleCount() * 100 < snap.visibleTriangleCount());

    // And the source stays in OBJECT space, centred, rather than at any instance's position.
    float maxAbs = 0.0f;
    for (const auto& p : snap.instanced[0].source.positions) {
        maxAbs = std::max({maxAbs, std::abs(p.x), std::abs(p.y), std::abs(p.z)});
    }
    INFO("source extent " << maxAbs);
    REQUIRE(maxAbs < 1.0f);
    REQUIRE(snap.instanced[0].transforms.size() == static_cast<std::size_t>(n));
}

TEST_CASE("an instanced hit resolves to the right copy and the right normal",
          "[unit][pathtrace][instancing]") {
    // The classic instancing bug is reading Embree's geomID as a top-level id, which makes every
    // instanced hit resolve to the first object. These arms fire a ray at each of three separated,
    // DIFFERENTLY ORIENTED copies and check both which one was hit and which way it faces.
    scene::Scene s;
    scene::ProceduralGeometry proc;
    proc.source.kind = scene::PrimitiveKind::Box;
    proc.source.size = glm::vec3(1.0f);
    proc.material.baseColor = glm::vec3(0.8f, 0.3f, 0.3f);
    // Three cubes at x = -6, 0, +6, the middle one rotated 45 degrees about Y.
    for (int i = 0; i < 3; ++i) {
        spatial::InstanceRecord r;
        r.position = glm::vec4(static_cast<float>(i - 1) * 6.0f, 0.0f, 0.0f, 1.0f);
        const glm::quat q = (i == 1) ? glm::angleAxis(0.7853981f, glm::vec3(0, 1, 0))
                                     : glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
        r.rotation = glm::vec4(q.x, q.y, q.z, q.w);
        r.scale = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        // The colour and emissive lanes as generation writes them with no variation (ADR-2246: the tracer multiplies
        // by them, as procedural.wgsl does -- a zero lane is a black instance in both renderers).
        r.color = glm::vec4(1.0f, 1.0f, 1.0f, static_cast<float>(i));
        r.emissive = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        proc.instances.push_back(r);
    }
    s.procedurals.push_back(std::move(proc));

    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    pathtrace::EmbreeScene em;
    REQUIRE(em.build(snap, 1).has_value());

    std::vector<std::uint32_t> hitInstances;
    for (int i = 0; i < 3; ++i) {
        const glm::vec3 origin{static_cast<float>(i - 1) * 6.0f, 0.0f, 20.0f};
        const auto hit = em.intersect(snap, origin, glm::vec3(0, 0, -1), 0.0f, 1e30f);
        INFO("ray " << i << " at x " << origin.x);
        REQUIRE(hit.hit);
        REQUIRE(hit.instanced);
        REQUIRE(hit.meshIndex == 0);   // one instanced object
        hitInstances.push_back(hit.instanceIndex);
        // The hit point must be near the cube that ray was aimed at, not near instance 0.
        REQUIRE(hit.position.x == Approx(origin.x).margin(1.0f));
        REQUIRE(glm::length(hit.shadingNormal) == Approx(1.0f).margin(1e-3));
        // Facing the ray.
        REQUIRE(glm::dot(hit.shadingNormal, glm::vec3(0, 0, -1)) < 0.0f);
    }
    // Three different copies, not the same one three times.
    REQUIRE(hitInstances[0] != hitInstances[1]);
    REQUIRE(hitInstances[1] != hitInstances[2]);

    // The rotated middle cube's face normal must be rotated 45 degrees, while its neighbours' are
    // axis-aligned. This is the arm that catches a normal matrix that was never applied.
    const auto mid = em.intersect(snap, glm::vec3(0, 0, 20), glm::vec3(0, 0, -1), 0.0f, 1e30f);
    const auto side = em.intersect(snap, glm::vec3(6, 0, 20), glm::vec3(0, 0, -1), 0.0f, 1e30f);
    INFO("mid normal " << mid.shadingNormal.x << "," << mid.shadingNormal.z);
    INFO("side normal " << side.shadingNormal.x << "," << side.shadingNormal.z);
    REQUIRE(std::abs(side.shadingNormal.z) > 0.99f);          // axis-aligned
    REQUIRE(std::abs(mid.shadingNormal.x) > 0.5f);            // rotated: it has real X now
    REQUIRE(std::abs(mid.shadingNormal.z) < 0.95f);
}

TEST_CASE("instanced and non-instanced geometry share one scene and shade the same",
          "[unit][pathtrace][instancing]") {
    // A scatter and an ordinary entity in the same frame must both appear, with their own
    // materials. If the top-level id table were wrong, one would take the other's material.
    scene::Scene s;
    s.environment.sky.enabled = false;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.camera.position = glm::vec3(0.0f, 4.0f, 12.0f);
    s.camera.target = glm::vec3(0.0f, 0.5f, 0.0f);
    s.camera.lens.useExplicitFov = true;
    s.camera.fovYRadians = 0.9f;

    scene::PunctualLight key;
    key.type = scene::PunctualLight::Type::Directional;
    key.direction = glm::vec3(-0.2f, -1.0f, -0.3f);
    key.intensity = 3.0f;
    key.temperature = 6500.0f;
    s.addLight(key);

    // An ordinary entity: a BLUE sphere on the left.
    const scene::MeshId ballId = s.addMesh(scene::makeIcosphere(1.2f, 2));
    scene::Entity& ball = s.addEntity("ball", ballId);
    ball.transform.position = glm::vec3(-3.5f, 1.2f, 0.0f);
    ball.material.baseColor = glm::vec3(0.1f, 0.2f, 0.9f);

    // Instanced scatter: GREEN cubes on the right.
    scene::ProceduralGeometry proc;
    proc.source.kind = scene::PrimitiveKind::Box;
    proc.source.size = glm::vec3(1.2f);
    proc.material.baseColor = glm::vec3(0.15f, 0.85f, 0.2f);
    for (int i = 0; i < 4; ++i) {
        spatial::InstanceRecord r;
        r.position = glm::vec4(2.0f + static_cast<float>(i) * 1.6f, 0.6f, 0.0f, 1.0f);
        r.rotation = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        r.scale = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        // The colour and emissive lanes as generation writes them with no variation (ADR-2246: the tracer multiplies
        // by them, as procedural.wgsl does -- a zero lane is a black instance in both renderers).
        r.color = glm::vec4(1.0f, 1.0f, 1.0f, static_cast<float>(i));
        r.emissive = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
        proc.instances.push_back(r);
    }
    s.procedurals.push_back(std::move(proc));

    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    REQUIRE(snap.meshes.size() == 1);
    REQUIRE(snap.instanced.size() == 1);

    pathtrace::TraceSettings t;
    t.width = 160;
    t.height = 100;
    t.samplesPerPixel = 16;
    t.maxDepth = 1;
    pathtrace::PathTracer tr;
    pathtrace::Framebuffer fb;
    REQUIRE(tr.render(snap, t, fb).has_value());
    REQUIRE_FALSE(fb.isBlack());

    // Scan for the bluest and greenest pixels and check they are on opposite sides of the frame.
    std::uint32_t bluestX = 0;
    std::uint32_t greenestX = 0;
    float bestBlue = 0.0f;
    float bestGreen = 0.0f;
    for (std::uint32_t y = 0; y < fb.height; ++y) {
        for (std::uint32_t x = 0; x < fb.width; ++x) {
            const glm::vec3 c = fb.pixel(x, y);
            if (c.z > c.x && c.z > c.y && c.z > bestBlue) { bestBlue = c.z; bluestX = x; }
            if (c.y > c.x && c.y > c.z && c.y > bestGreen) { bestGreen = c.y; greenestX = x; }
        }
    }
    INFO("bluest at x " << bluestX << " greenest at x " << greenestX);
    REQUIRE(bestBlue > 0.0f);
    REQUIRE(bestGreen > 0.0f);
    REQUIRE(bluestX < fb.width / 2);    // the entity, on the left
    REQUIRE(greenestX > fb.width / 2);  // the scatter, on the right
}
