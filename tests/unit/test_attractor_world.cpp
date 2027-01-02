// THE STRANGE ATTRACTOR (ADR-1850): the `"attractorWorld"` block, its deterministic generator and its parameters.
// Brief §9.1 (deterministic generation) and §9.2 (geometry correctness); the GPU half (the pass draws, a look change
// never re-uploads) is tests/rendering/test_attractor_world_gpu.cpp.

#include "assets/asset_registry.hpp"
#include "core/time.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/attractor_world.hpp"
#include "scene/composition.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#include <unordered_map>

using namespace avgen;
using Catch::Approx;

namespace {

scene::AttractorGen smallGen(std::uint32_t seed) {
    scene::AttractorGen g;
    g.seed = seed;
    g.resolution = 384; // small: the generator's cost is per texel, and these tests only need its shape
    g.meshSpacing = 16.0f; // a 1025^2 triangulation grid, so the engine mesh is built in a fraction of a second
    return g;
}

nlohmann::json sceneWith(const nlohmann::json& block) {
    return nlohmann::json{{"format", "avgen-scene"}, {"version", 1}, {"name", "attractor"},
                          {"camera", {{"mode", 1}, {"position", {0, 50, 300}}, {"target", {0, 0, 0}}, {"fov", 40.0}}},
                          {"attractorWorld", block}};
}

struct Comp {
    assets::AssetRegistry registry{testsupport::processTempDir()};
    std::unique_ptr<scene::Composition> comp;
    params::ParameterSet params;
    params::Modulator modulator;
    explicit Comp(const nlohmann::json& scene) {
        auto c = scene::Composition::fromJson(scene, registry);
        REQUIRE(c.has_value());
        comp = std::move(*c);
        comp->attach(params, modulator);
    }
    void frame(double t) {
        params.resetFinals();
        FrameTime ft{};
        ft.renderTime = t;
        comp->update(ft);
    }
};

} // namespace

TEST_CASE("the same seed and knobs make the same world, bit for bit", "[attractor-world][adr1850]") {
    const auto a = scene::generateAttractorWorld(smallGen(7));
    const auto b = scene::generateAttractorWorld(smallGen(7));
    REQUIRE(a->height.size() == b->height.size());
    CHECK(a->hash == b->hash);
    CHECK(a->height == b->height);
    CHECK(a->masks == b->masks);
    CHECK(a->eye == b->eye);
    CHECK(a->target == b->target);
    CHECK(a->valley == b->valley);
}

TEST_CASE("different seeds make different compositions, not moved copies", "[attractor-world][adr1850]") {
    const auto a = scene::generateAttractorWorld(smallGen(1));
    const auto b = scene::generateAttractorWorld(smallGen(2));
    CHECK(a->hash != b->hash);
    // the height fields differ over most of the square, not in a few texels
    std::size_t differ = 0;
    for (std::size_t i = 0; i < a->height.size(); ++i) {
        differ += std::abs(a->height[i] - b->height[i]) > 5.0f ? 1u : 0u;
    }
    CHECK(differ > a->height.size() / 3);
    // and the composition itself moves: the camera, the masses
    CHECK(glm::length(a->eye - b->eye) > 20.0f);
    CHECK(glm::length(a->masses[1].centre - b->masses[1].centre) > 50.0f);
}

TEST_CASE("the generated world is finite, bounded and framed", "[attractor-world][adr1850]") {
    for (std::uint32_t seed : {1u, 3u, 11u}) {
        INFO("seed " << seed);
        const auto w = scene::generateAttractorWorld(smallGen(seed));
        REQUIRE(w->res == 384);
        REQUIRE(w->height.size() == 384u * 384u);
        REQUIRE(w->masks.size() == w->height.size());
        bool finite = true;
        for (float h : w->height) {
            finite = finite && std::isfinite(h);
        }
        CHECK(finite);
        CHECK(w->minHeight > -50.0f);
        CHECK(w->maxHeight < 2000.0f);
        CHECK(w->maxHeight - w->minHeight > 200.0f); // a real landscape, not a plain
        // the camera stands above the ground it is on, and looks down a little, inside the square
        CHECK(w->eye.y > w->sample(glm::vec2(w->eye.x, w->eye.z)));
        CHECK(w->target.y < w->eye.y);
        CHECK(std::abs(w->eye.x) < w->extent * 0.5f);
        CHECK(std::abs(w->eye.z) < w->extent * 0.5f);
        CHECK(w->fovDeg > 20.0f);
        CHECK(w->fovDeg < 60.0f);
        CHECK(w->masses.size() == 3u);
        CHECK(w->valley.size() > 16u);
        CHECK_FALSE(w->branches.empty());
        CHECK(w->branches.size() <= static_cast<std::size_t>(scene::kAttractorMaxBranches));
    }
}

TEST_CASE("the block parses, round-trips and refuses what it does not know", "[attractor-world][adr1850]") {
    auto a = scene::attractorWorldFromJson(nlohmann::json::parse(
        R"({"seed": 9, "resolution": 512, "strataFold": 0.3, "camera": "flight", "look": {"sunElevation": 15.5, "sunIntensity": 0.8}})"));
    REQUIRE(a.has_value());
    CHECK(a->enabled);
    CHECK(a->camera == scene::AttractorCameraMode::Flight);
    CHECK(a->gen.seed == 9u);
    CHECK(a->gen.resolution == 512);
    CHECK(a->gen.strataFold == Approx(0.3f));
    CHECK(a->look.sunElevation == Approx(15.5f));
    auto back = scene::attractorWorldFromJson(scene::attractorWorldToJson(*a));
    REQUIRE(back.has_value());
    CHECK(back->gen.hash() == a->gen.hash());
    CHECK(back->look.sunIntensity == Approx(0.8f));

    CHECK_FALSE(scene::attractorWorldFromJson(nlohmann::json::parse(R"({"sead": 1})")).has_value());
    CHECK_FALSE(scene::attractorWorldFromJson(nlohmann::json::parse(R"({"look": {"palette": 1}})")).has_value());
    CHECK_FALSE(scene::attractorWorldFromJson(nlohmann::json::parse(R"({"mesh": false})")).has_value()); // ADR-1861
    CHECK_FALSE(scene::attractorWorldFromJson(nlohmann::json::parse(R"({"resolution": 100000})")).has_value());
    CHECK_FALSE(scene::attractorWorldFromJson(nlohmann::json::parse(R"({"erosion": 3})")).has_value());
    CHECK_FALSE(scene::attractorWorldFromJson(nlohmann::json::parse(R"({"terrainScale": "big"})")).has_value());
    CHECK_FALSE(scene::attractorWorldFromJson(nlohmann::json::parse(R"({"camera": "drone"})")).has_value());
}

TEST_CASE("a seed change regenerates the world in place; a look change never does", "[attractor-world][adr1850]") {
    Comp c(sceneWith({{"seed", 4}, {"resolution", 384}}));
    for (const char* leaf : {"seed", "terrainScale", "roughness", "ridgeStrength", "domainWarp", "terraces", "erosion",
                             "strataFold", "sunAzimuth", "sunElevation", "sunIntensity", "camera", "branchingDensity",
                             "flightSeconds"}) {
        INFO(leaf);
        CHECK(c.params.find(std::string("attractorWorld/") + leaf) != nullptr);
    }
    c.frame(0.0);
    const auto first = c.comp->scene().attractorWorld.world;
    REQUIRE(first != nullptr);
    CHECK(c.comp->scene().attractorWorld.active());
    // the generated composition places the camera
    CHECK(glm::length(c.comp->scene().camera.position - first->eye) < 1e-3f);

    // a look change: same world object, no generation
    const std::uint64_t gens = scene::attractorWorldGenerations();
    c.params.findAs<float>("attractorWorld/sunElevation")->setBase(20.0f);
    c.frame(1.0 / 30.0);
    CHECK(c.comp->scene().attractorWorld.world == first);
    CHECK(c.comp->scene().attractorWorld.live.sunElevation == Approx(20.0f));
    CHECK(scene::attractorWorldGenerations() == gens);

    // a seed change: a new world, once, and the camera follows it
    c.params.findAs<int>("attractorWorld/seed")->setBase(5);
    c.frame(2.0 / 30.0);
    const auto second = c.comp->scene().attractorWorld.world;
    REQUIRE(second != nullptr);
    CHECK(second != first);
    CHECK(second->gen.seed == 5u);
    CHECK(scene::attractorWorldGenerations() == gens + 1);
    c.frame(3.0 / 30.0);
    CHECK(c.comp->scene().attractorWorld.world == second);
    CHECK(scene::attractorWorldGenerations() == gens + 1);
    CHECK(glm::length(c.comp->scene().camera.position - second->eye) < 1e-3f);

    // the camera hands back to the scene's own
    c.params.findAs<int>("attractorWorld/camera")->setBase(0);
    c.frame(4.0 / 30.0);
    CHECK(glm::length(c.comp->scene().camera.position - glm::vec3(0, 50, 300)) < 1e-3f);

    // the scene file keeps the authored block
    const nlohmann::json saved = c.comp->toJson();
    REQUIRE(saved.contains("attractorWorld"));
    CHECK(saved["attractorWorld"]["seed"].get<int>() == 4);
}

TEST_CASE("in the live editor a seed change generates on a worker and the old world stays until it lands",
          "[attractor-world][adr1851]") {
    Comp c(sceneWith({{"seed", 21}, {"resolution", 384}}));
    c.comp->setInteractiveRebuildBudget(2.0); // what the live engine sets; offline never does
    c.frame(0.0);
    const auto first = c.comp->scene().attractorWorld.world;
    REQUIRE(first != nullptr);
    c.params.findAs<int>("attractorWorld/seed")->setBase(22);
    c.frame(1.0 / 30.0);
    // the frame that asked did not wait: the old world is still drawn (unless the worker was already done)
    const auto during = c.comp->scene().attractorWorld.world;
    CHECK((during == first || during->gen.seed == 22u));
    // A wall-clock deadline, not a count of 10 ms polls: 400 polls (about 4 s) ran out on a loaded hosted runner
    // while the worker was still generating (scheduled CI 2026-11-13). A hang still fails, at the deadline.
    std::shared_ptr<const scene::AttractorWorld> now = during;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (int i = 0; now->gen.seed != 22u && std::chrono::steady_clock::now() < deadline; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        c.frame((2.0 + i) / 30.0);
        now = c.comp->scene().attractorWorld.world;
    }
    CHECK(now->gen.seed == 22u);
    CHECK_FALSE(c.comp->attractorWorldGenerating());
    // the same world as a synchronous generation would make
    CHECK(now->height == scene::generateAttractorWorld(now->gen)->height);
}

// ---- the flythrough (ADR-1853) ------------------------------------------------------------------------------------

TEST_CASE("the flythrough is deterministic, smooth, inside the world and never touches the rock", "[attractor-world][adr1853]") {
    for (std::uint32_t seed : {1u, 2u, 5u}) {
        INFO("seed " << seed);
        scene::AttractorGen g;
        g.seed = seed;
        g.resolution = 1024;
        const auto w = scene::generateAttractorWorld(g);
        REQUIRE(w->flight.size() == static_cast<std::size_t>(g.flightSeconds * scene::AttractorWorld::kFlightRate) + 1);
        CHECK(w->flight == scene::generateAttractorWorld(g)->flight);
        float maxStep = 0.0f, maxRoll = 0.0f, minClear = 1e9f, lowest = 1e9f;
        for (std::size_t i = 0; i < w->flight.size(); ++i) {
            const glm::vec4 f = w->flight[i];
            REQUIRE(std::isfinite(f.x + f.y + f.z + f.w));
            CHECK(std::abs(f.x) < 0.75f * w->extent * 0.5f); // deep inside the square: no edge to see
            CHECK(std::abs(f.z) < 0.75f * w->extent * 0.5f);
            // clear of everything within 20 m around it
            float ground = w->sample(glm::vec2(f.x, f.z));
            for (int a = 0; a < 8; ++a) {
                const float ang = static_cast<float>(a) * 0.785398f;
                ground = std::max(ground, w->sample(glm::vec2(f.x, f.z) + 20.0f * glm::vec2(std::cos(ang), std::sin(ang))));
            }
            minClear = std::min(minClear, f.y - ground);
            lowest = std::min(lowest, f.y - w->sample(glm::vec2(f.x, f.z)));
            maxRoll = std::max(maxRoll, std::abs(f.w));
            if (i > 0) {
                const float st = glm::length(glm::vec3(f) - glm::vec3(w->flight[i - 1]));
                maxStep = std::max(maxStep, st);
            }
        }
        CHECK(minClear > 10.0f);
        CHECK(lowest < 70.0f);      // it really goes down into the gorge
        CHECK(maxStep < 120.0f / 30.0f); // under 120 m/s
        CHECK(maxRoll <= 0.2f + 1e-4f);
        // the pose: starts at the composed vista, looks ahead, and holds after the end
        const auto p0 = scene::attractorCamera(*w, scene::AttractorCameraMode::Flight, 0.0);
        CHECK(glm::length(p0.eye - w->eye) < 5.0f); // the flight opens on the vista (smoothing may settle a few metres)
        const auto pm = scene::attractorCamera(*w, scene::AttractorCameraMode::Flight, 25.0);
        CHECK(glm::length(pm.target - pm.eye) > 20.0f);
        const auto pe = scene::attractorCamera(*w, scene::AttractorCameraMode::Flight, 1000.0);
        CHECK(glm::length(pe.eye - glm::vec3(w->flight.back())) < 1e-3f);
        // the composed mode is the still vista
        const auto pc = scene::attractorCamera(*w, scene::AttractorCameraMode::Composed, 25.0);
        CHECK(pc.eye == w->eye);
    }
}

// A measurement, not a check: the scene camera of the flythrough frame by frame, stepped as an offline render steps it,
// written to $AVGEN_CAMERA_TRACE (CSV). Hidden; run by hand.
TEST_CASE("attractor flythrough camera trace (hidden)", "[.attractor-camera-trace]") {
    const char* out = std::getenv("AVGEN_CAMERA_TRACE");
    const char* scenePath = std::getenv("AVGEN_CAMERA_TRACE_SCENE");
    REQUIRE(out != nullptr);
    REQUIRE(scenePath != nullptr);
    assets::AssetRegistry registry{testsupport::processTempDir()};
    auto c = scene::Composition::loadFile(scenePath, registry);
    REQUIRE(c.has_value());
    params::ParameterSet params;
    params::Modulator modulator;
    (*c)->attach(params, modulator);
    std::FILE* f = std::fopen(out, "w");
    REQUIRE(f != nullptr);
    std::fprintf(f, "frame,t,px,py,pz,fx,fy,fz,ux,uy,uz\n");
    for (int i = 0; i < 46 * 30 + 1; ++i) {
        params.resetFinals();
        FrameTime ft{};
        ft.renderTime = i / 30.0;
        ft.deltaTime = 1.0 / 30.0;
        ft.frameIndex = static_cast<std::uint64_t>(i);
        (*c)->update(ft);
        const scene::Camera& cam = (*c)->scene().camera;
        const glm::vec3 fw = glm::normalize(cam.target - cam.position);
        std::fprintf(f, "%d,%.6f,%.4f,%.4f,%.4f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f\n", i, i / 30.0, cam.position.x, cam.position.y,
                     cam.position.z, fw.x, fw.y, fw.z, cam.up.x, cam.up.y, cam.up.z);
    }
    std::fclose(f);
}

// ---- the engine-native terrain mesh (ADR-1857) ------------------------------------------------------------------

TEST_CASE("the terrain mesh is valid, wound up, finite, bounded, deterministic and follows the surface",
          "[attractor-world][adr1857]") {
    const auto w = scene::generateAttractorWorld(smallGen(3));
    REQUIRE(w->terrainMesh != nullptr);
    const scene::AttractorTerrainMesh& tm = *w->terrainMesh;
    CHECK(tm.triangles > 1000u);
    CHECK(tm.chunks.size() == 256u);
    std::size_t tris = 0, verts = 0, degenerate = 0, downward = 0;
    float maxErr = 0.0f;
    for (const auto& ch : tm.chunks) {
        REQUIRE(ch.positions.size() == ch.normals.size());
        REQUIRE(ch.positions.size() == ch.uvs.size());
        REQUIRE(ch.indices.size() % 3 == 0);
        verts += ch.positions.size();
        tris += ch.indices.size() / 3;
        for (std::uint32_t i : ch.indices) REQUIRE(i < ch.positions.size());
        for (std::size_t i = 0; i < ch.positions.size(); ++i) {
            const glm::vec3 p = ch.positions[i], n = ch.normals[i];
            REQUIRE(std::isfinite(p.x + p.y + p.z + n.x + n.y + n.z + ch.uvs[i].x + ch.uvs[i].y));
            CHECK(std::abs(glm::length(n) - 1.0f) < 1e-3f);
            CHECK(n.y > 0.0f); // a height field's normal points up
            CHECK(glm::all(glm::greaterThanEqual(p, ch.boundsMin - 1e-3f)));
            CHECK(glm::all(glm::lessThanEqual(p, ch.boundsMax + 1e-3f)));
            maxErr = std::max(maxErr, std::max(w->minHeight - p.y, p.y - w->maxHeight));
        }
        for (std::size_t i = 0; i + 2 < ch.indices.size(); i += 3) {
            const glm::vec3 a = ch.positions[ch.indices[i]], b = ch.positions[ch.indices[i + 1]], c = ch.positions[ch.indices[i + 2]];
            const glm::vec3 cr = glm::cross(b - a, c - a);
            if (glm::length(cr) < 1e-6f) ++degenerate;
            if (cr.y < 0.0f) ++downward; // every face is wound counter-clockwise seen from above
        }
    }
    CHECK(tris == tm.triangles);
    CHECK(verts == tm.vertices);
    CHECK(degenerate == 0u);
    CHECK(downward == 0u);
    // the vertices are samples of the rendered surface (the B-spline of the bake), which stays inside the bake's range
    CHECK(maxErr < 1.0f);
    // deterministic
    const auto again = scene::generateAttractorWorld(smallGen(3));
    CHECK(again->terrainMesh->chunks[100].positions == tm.chunks[100].positions);
    CHECK(again->terrainMesh->chunks[100].indices == tm.chunks[100].indices);
    // the river sits at the water line, over ground that dips below it
    CHECK_FALSE(tm.riverIndices.empty());
    for (const glm::vec3& p : tm.riverPositions) CHECK(p.y == Approx(-0.8f));
}

TEST_CASE("the composition draws the terrain mesh as scene entities with the block's program, the river as water",
          "[attractor-world][adr1857]") {
    Comp c(sceneWith({{"seed", 4}, {"resolution", 384}, {"meshSpacing", 16.0}, {"terrainProgram", "rock"}}));
    c.frame(0.0);
    const scene::Scene& s = c.comp->scene();
    std::size_t terrain = 0, water = 0;
    for (const auto& e : s.entities) {
        if (e.name.rfind("attractor.terrain", 0) == 0) {
            ++terrain;
            CHECK(e.material.program == "rock");
            CHECK(e.style == scene::MeshStyle::Lit);
        }
        if (e.name == "attractor.river") {
            ++water;
            CHECK(e.style == scene::MeshStyle::Water);
        }
    }
    CHECK(terrain > 100u);
    CHECK(water == 1u);
    CHECK(s.waters.size() == 1u);
    bool sun = false;
    for (const auto& l : s.lights) sun = sun || l.name == "attractor.sun";
    CHECK(sun);
}

// ---- the terrain mesh's baked occlusion and uv.y packing (ADR-1859) ---------------------------------------------

TEST_CASE("the terrain mesh packs a whole playa level and the baked occlusion into uv.y", "[attractor-world][adr1859]") {
    const auto w = scene::generateAttractorWorld(smallGen(3));
    REQUIRE(w->terrainMesh != nullptr);
    std::size_t n = 0, occluded = 0, open = 0, playa = 0;
    double sumUp = 0.0, sumSteep = 0.0;
    std::size_t nUp = 0, nSteep = 0;
    for (const auto& ch : w->terrainMesh->chunks) {
        for (std::size_t i = 0; i < ch.uvs.size(); ++i) {
            const float y = ch.uvs[i].y;
            const float level = std::floor(y);
            const float ao = (y - level) / scene::kAttractorOcclusionScale;
            REQUIRE(level >= 0.0f);
            REQUIRE(level <= static_cast<float>(scene::kAttractorPlayaLevels));
            REQUIRE(ao >= -1e-3f);
            REQUIRE(ao <= 1.0f + 1e-3f);
            ++n;
            if (ao < 0.7f) ++occluded;
            if (ao > 0.97f) ++open;
            if (level > 0.0f) ++playa;
            // the horizon is measured from the tangent plane: a wall is not dark merely for facing sideways
            if (ch.normals[i].y > 0.95f) { sumUp += ao; ++nUp; }
            if (ch.normals[i].y < 0.4f) { sumSteep += ao; ++nSteep; }
        }
    }
    REQUIRE(n > 1000u);
    INFO("occluded " << occluded << ", open " << open << ", playa " << playa << " of " << n);
    CHECK(occluded > 0u); // crevices exist
    CHECK(open > n / 10); // and so does open ground
    REQUIRE(nUp > 0u);
    REQUIRE(nSteep > 0u);
    INFO("mean visibility: flat " << sumUp / nUp << ", steep " << sumSteep / nSteep);
    CHECK(sumSteep / nSteep > 0.6); // not the half a sideways-facing horizon search would give
}

// ---- uv.x is the unwarped strata coordinate (ADR-1860) -----------------------------------------------------------

TEST_CASE("the terrain mesh's uv.x interpolates the strata coordinate better unwarped than warped",
          "[attractor-world][adr1860]") {
    const auto w = scene::generateAttractorWorld(smallGen(3));
    REQUIRE(w->terrainMesh != nullptr);
    const float band = w->strataSeed[0].z;
    REQUIRE(band > 0.0f);
    // attractor_world.cpp's bandWarp, line for line: what uv.x used to carry (and what the program now applies)
    const auto warp = [band](float s) {
        const float a = s / (band * 2.3f) + 0.7f, b = s / (band * 0.93f) + 1.7f;
        return s + band * (0.32f * std::sin(a) + 0.18f * std::sin(b));
    };
    const float texel = w->extent / static_cast<float>(w->res);
    const auto offsetAt = [&](glm::vec2 xz) { // bilinear over the baked strata offset (texel centres)
        const glm::vec2 u = (xz - w->origin) / texel - 0.5f;
        const glm::ivec2 i0 = glm::clamp(glm::ivec2(glm::floor(u)), glm::ivec2(0), glm::ivec2(w->res - 2));
        const glm::vec2 f = glm::clamp(u - glm::vec2(i0), 0.0f, 1.0f);
        const auto at = [&](int x, int y) { return w->strataOffset[static_cast<std::size_t>(y) * w->res + x]; };
        return glm::mix(glm::mix(at(i0.x, i0.y), at(i0.x + 1, i0.y), f.x), glm::mix(at(i0.x, i0.y + 1), at(i0.x + 1, i0.y + 1), f.x), f.y);
    };
    // At each tall triangle's centroid (several bands of drop, where the streaks were), compare what the rasteriser
    // interpolates with the true coordinate there, both before and after the warp the program applies.
    double errUnwarped = 0.0, errWarped = 0.0;
    std::size_t tall = 0;
    for (const auto& ch : w->terrainMesh->chunks) {
        for (std::size_t i = 0; i + 2 < ch.indices.size(); i += 3) {
            const std::uint32_t v[3] = {ch.indices[i], ch.indices[i + 1], ch.indices[i + 2]};
            float lo = 1e30f, hi = -1e30f, s = 0.0f, ws = 0.0f;
            glm::vec3 c(0.0f);
            for (const std::uint32_t k : v) {
                lo = std::min(lo, ch.positions[k].y);
                hi = std::max(hi, ch.positions[k].y);
                c += ch.positions[k] / 3.0f;
                s += ch.uvs[k].x * band / 3.0f;
                ws += warp(ch.uvs[k].x * band) / 3.0f;
            }
            if (hi - lo < 4.0f * band) continue;
            ++tall;
            const float truth = c.y + offsetAt(glm::vec2(c.x, c.z));
            // the program warps the interpolated value; the old mesh interpolated the warped values
            errUnwarped += std::abs(warp(s) - warp(truth)) / band;
            errWarped += std::abs(ws - warp(truth)) / band;
        }
    }
    REQUIRE(tall > 0u);
    errUnwarped /= static_cast<double>(tall);
    errWarped /= static_cast<double>(tall);
    INFO("tall triangles " << tall << ", mean band error at the centroid: unwarped " << errUnwarped << ", warped " << errWarped);
    CHECK(errUnwarped < errWarped);
}

// ---- the terrain mesh is watertight (ADR-1867) -----------------------------------------------------------------

TEST_CASE("the terrain mesh has no T-junctions: every interior edge is shared by exactly two triangles",
          "[attractor-world][adr1867]") {
    // ADR-1867. The error propagation used to read a child midpoint's error before the neighbour across that child's
    // hypotenuse had written it; a parent then split where its neighbour did not, and the mesh had hairline cracks the
    // background showed through. Count each edge (by its endpoints' positions, across chunks): a T-junction leaves an
    // interior edge used once.
    scene::AttractorGen g = smallGen(3);
    g.meshSpacing = 8.0f; // a finer grid than smallGen's, so the error field has the detail to differ between neighbours
    const auto w = scene::generateAttractorWorld(g);
    REQUIRE(w->terrainMesh != nullptr);
    std::map<std::pair<std::uint64_t, std::uint64_t>, int> uses;
    const auto key = [](const glm::vec3& p) {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(std::lround(p.x * 4.0f))) << 32) |
               static_cast<std::uint32_t>(std::lround(p.z * 4.0f));
    };
    float lo = 1e30f, hi = -1e30f;
    for (const auto& ch : w->terrainMesh->chunks) {
        for (const glm::vec3& p : ch.positions) {
            lo = std::min({lo, p.x, p.z});
            hi = std::max({hi, p.x, p.z});
        }
    }
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::pair<glm::vec3, glm::vec3>> ends;
    for (const auto& ch : w->terrainMesh->chunks) {
        for (std::size_t i = 0; i + 2 < ch.indices.size(); i += 3) {
            for (int e = 0; e < 3; ++e) {
                const glm::vec3 a = ch.positions[ch.indices[i + e]], b = ch.positions[ch.indices[i + (e + 1) % 3]];
                std::uint64_t ka = key(a), kb = key(b);
                if (ka > kb) std::swap(ka, kb);
                const std::pair<std::uint64_t, std::uint64_t> edge{ka, kb};
                ++uses[edge];
                ends[edge] = {a, b};
            }
        }
    }
    std::size_t open = 0;
    for (const auto& [edge, n] : uses) {
        const auto& [a, b] = ends[edge];
        const bool border = (std::abs(a.x - lo) < 0.5f && std::abs(b.x - lo) < 0.5f) ||
                            (std::abs(a.x - hi) < 0.5f && std::abs(b.x - hi) < 0.5f) ||
                            (std::abs(a.z - lo) < 0.5f && std::abs(b.z - lo) < 0.5f) ||
                            (std::abs(a.z - hi) < 0.5f && std::abs(b.z - hi) < 0.5f);
        if (!border && n != 2) {
            if (open < 6) {
                UNSCOPED_INFO("open edge (" << a.x << ", " << a.z << ") - (" << b.x << ", " << b.z << ") used " << n);
            }
            ++open;
        }
    }
    INFO("edges " << uses.size() << ", interior edges not shared by exactly two triangles: " << open);
    REQUIRE(uses.size() > 10000u);
    CHECK(open == 0u);
}

TEST_CASE("the attractor's water block takes every water key and refuses unknown ones", "[attractor-world][adr1868]") {
    // ADR-1868. It used to read fifteen keys and drop the rest in silence: `foam` 0 in the scene file did nothing,
    // and the river drew the engine's default 0.55 foam line along every bank.
    auto a = scene::attractorWorldFromJson(nlohmann::json::parse(
        R"({"water": {"foam": 0.0, "reflectionRays": 3, "sparkle": 0.2, "skyMirror": 0.4, "shallowColor": [0, 0, 1]}})"));
    REQUIRE(a.has_value());
    CHECK(a->water.foam == Approx(0.0f));
    CHECK(a->water.reflectionRays == Approx(3.0f));
    CHECK(a->water.sparkle == Approx(0.2f));
    CHECK(a->water.skyMirror == Approx(0.4f));
    CHECK(a->water.shallowColor == glm::vec3(0, 0, 1));
    CHECK_FALSE(scene::attractorWorldFromJson(nlohmann::json::parse(R"({"water": {"fome": 0}})")).has_value());
    CHECK_FALSE(scene::attractorWorldFromJson(nlohmann::json::parse(R"({"water": {"foam": "none"}})")).has_value());
}

TEST_CASE("the water block round-trips through a save, every key", "[attractor-world][adr1869]") {
    // ADR-1869. The save wrote no water at all; an app save of the canyon dropped its river's look (and its foam 0).
    auto a = scene::attractorWorldFromJson(nlohmann::json::parse(
        R"({"water": {"foam": 0.0, "reflectionRays": 3, "ssrDistance": 1200, "skyMirror": 0.2, "roughness": 0.03,
                      "shallowColor": [0.04, 0.04, 0.1], "reflectionTint": [1, 0.9, 0.8]}})"));
    REQUIRE(a.has_value());
    const nlohmann::json saved = scene::attractorWorldToJson(*a);
    REQUIRE(saved.contains("water"));
    auto b = scene::attractorWorldFromJson(saved);
    REQUIRE(b.has_value());
    CHECK(scene::attractorWorldToJson(*b)["water"] == saved["water"]);
    CHECK(b->water.foam == 0.0f);
    CHECK(b->water.reflectionRays == 3.0f);
    CHECK(b->water.ssrDistance == 1200.0f);
    CHECK(b->water.shallowColor == a->water.shallowColor);
    CHECK(b->water.reflectionTint == a->water.reflectionTint);
}

TEST_CASE("the canyon scene survives an app-style save with its water intact", "[attractor-world][adr1869]") {
    const std::filesystem::path path = std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "attractor" /
                                       "strange-attractor-flythrough.scene.json";
    std::ifstream in(path);
    REQUIRE(in.good());
    const nlohmann::json file = nlohmann::json::parse(in);
    const nlohmann::json& authored = file.at("attractorWorld").at("water");
    // an app-style save: load the scene file into a Composition and write it back out
    assets::AssetRegistry registry{testsupport::processTempDir()};
    nlohmann::json small = file;
    small["attractorWorld"]["resolution"] = 384; // the generator's cost is per texel; the save does not care
    small["attractorWorld"]["meshSpacing"] = 16.0;
    small.erase("portal"); // ADR-1879: the portal names a sibling scene file, which an in-memory composition cannot load
    small.erase("portals"); // ADR-1895: and so do the later legs
    auto comp = scene::Composition::fromJson(small, registry);
    REQUIRE(comp.has_value());
    const nlohmann::json whole = (*comp)->toJson();
    REQUIRE(whole.contains("attractorWorld"));
    REQUIRE(whole["attractorWorld"].contains("water"));
    const nlohmann::json saved = whole["attractorWorld"]["water"];
    for (auto it = authored.begin(); it != authored.end(); ++it) {
        INFO(it.key());
        REQUIRE(saved.contains(it.key()));
        if (it->is_array()) {
            for (std::size_t i = 0; i < it->size(); ++i) CHECK(saved[it.key()][i].get<float>() == Approx((*it)[i].get<float>()));
        } else {
            CHECK(saved[it.key()].get<float>() == Approx(it->get<float>()));
        }
    }
    CHECK(saved["foam"].get<float>() == 0.0f);
}


// ---- ADR-1881: the approach to a portal in the rock -------------------------------------------------------------

TEST_CASE("the flight's approach leaves the gorge for the site, slows to its speed, and leaves the river run alone",
          "[attractor-world][adr1881]") {
    const scene::AttractorGen plain = smallGen(5);
    const auto w0 = scene::generateAttractorWorld(plain);
    REQUIRE(w0->flight.size() > 30u * 30u);
    // depart where the plain flight is at 25 s, toward a point 150 m off to its side at the same height
    const glm::vec3 at25 = glm::vec3(w0->flight[25 * 30]);
    std::vector<float> arc(w0->gorgeLine.size(), 0.0f);
    std::size_t nearest = 0;
    for (std::size_t i = 1; i < arc.size(); ++i) arc[i] = arc[i - 1] + glm::length(w0->gorgeLine[i] - w0->gorgeLine[i - 1]);
    for (std::size_t i = 0; i < arc.size(); ++i) {
        if (glm::length(w0->gorgeLine[i] - glm::vec2(at25.x, at25.z)) <
            glm::length(w0->gorgeLine[nearest] - glm::vec2(at25.x, at25.z))) {
            nearest = i;
        }
    }
    scene::AttractorGen g = plain;
    g.approach.enabled = true;
    g.approach.departArc = arc[nearest];
    g.approach.site = at25 + glm::vec3(150.0f, 0.0f, 60.0f);
    g.approach.speed = 22.0f;
    g.approach.slowFrom = 20.0f;
    g.approach.slowFor = 4.0f;
    REQUIRE(g.validate().has_value());
    CHECK(g.hash() != plain.hash());
    const auto w1 = scene::generateAttractorWorld(g);
    REQUIRE(w1->flight.size() == w0->flight.size());
    // the river run before the slowing (less the smoothing's reach) is the plain flight, exactly
    for (std::size_t i = 0; i < 16u * 30u; ++i) {
        INFO("sample " << i);
        CHECK(glm::length(glm::vec3(w1->flight[i]) - glm::vec3(w0->flight[i])) < 1e-3f);
    }
    // it reaches the site, and is flying at the approach speed when it does
    float closest = 1e9f;
    std::size_t at = 0;
    for (std::size_t i = 0; i < w1->flight.size(); ++i) {
        const float d = glm::length(glm::vec3(w1->flight[i]) - g.approach.site);
        if (d < closest) {
            closest = d;
            at = i;
        }
    }
    INFO("closest " << closest << " m at sample " << at);
    CHECK(closest < 6.0f);
    REQUIRE(at + 1 < w1->flight.size());
    const float speed = glm::length(glm::vec3(w1->flight[at + 1]) - glm::vec3(w1->flight[at])) * scene::AttractorWorld::kFlightRate;
    CHECK(speed == Approx(22.0f).margin(3.0f));

    // the block round-trips, and refuses a malformed approach
    nlohmann::json block = {{"seed", 5}, {"resolution", 384}, {"meshSpacing", 16.0}, {"camera", "flight"},
                            {"approach", {{"site", {1.0, 2.0, 3.0}}, {"departArc", 100.0}, {"speed", 20.0}}}};
    auto a = scene::attractorWorldFromJson(block);
    REQUIRE(a.has_value());
    CHECK(a->gen.approach.enabled);
    CHECK(a->gen.approach.site == glm::vec3(1.0f, 2.0f, 3.0f));
    auto back = scene::attractorWorldFromJson(scene::attractorWorldToJson(*a));
    REQUIRE(back.has_value());
    CHECK(back->gen.approach.departArc == Approx(100.0f));
    CHECK(back->gen.hash() == a->gen.hash());
    block["approach"]["sight"] = 1;
    CHECK_FALSE(scene::attractorWorldFromJson(block).has_value());
    block["approach"].erase("sight");
    block["approach"]["speed"] = 0.0;
    CHECK_FALSE(scene::attractorWorldFromJson(block).has_value());
}

TEST_CASE("the canyon mesh is unchanged by the shared RTIN mesher's extraction",
          "[attractor-world][adr1930]") {
    // ADR-1930 moved the RTIN core into scene/terrain_rtin. The move is behaviour-neutral: these hashes were taken from
    // the mesh the in-file implementation built, bit for bit (positions, normals, uvs, indices, chunk order), with and
    // without the portal approach's forced splits.
    const auto meshHash = [](const scene::AttractorTerrainMesh& m) {
        std::uint64_t h = 1469598103934665603ull;
        const auto mix = [&h](const void* data, std::size_t bytes) {
            const auto* p = static_cast<const unsigned char*>(data);
            for (std::size_t i = 0; i < bytes; ++i) h = (h ^ p[i]) * 1099511628211ull;
        };
        for (const auto& ch : m.chunks) {
            mix(ch.positions.data(), ch.positions.size() * sizeof(glm::vec3));
            mix(ch.normals.data(), ch.normals.size() * sizeof(glm::vec3));
            mix(ch.uvs.data(), ch.uvs.size() * sizeof(glm::vec2));
            mix(ch.indices.data(), ch.indices.size() * sizeof(std::uint32_t));
        }
        mix(m.riverPositions.data(), m.riverPositions.size() * sizeof(glm::vec3));
        mix(m.riverIndices.data(), m.riverIndices.size() * sizeof(std::uint32_t));
        return h;
    };
    scene::AttractorGen g = smallGen(3);
    g.meshSpacing = 8.0f;
    const auto plain = scene::generateAttractorWorld(g);
    REQUIRE(plain->terrainMesh != nullptr);
    g.approach.enabled = true;
    g.approach.site = glm::vec3(plain->eye.x * 0.5f, 40.0f, plain->eye.z * 0.5f);
    g.approach.departArc = 200.0f;
    const auto portal = scene::generateAttractorWorld(g);
    REQUIRE(portal->terrainMesh != nullptr);
    const std::uint64_t plainHash = meshHash(*plain->terrainMesh);
    const std::uint64_t portalHash = meshHash(*portal->terrainMesh);
    UNSCOPED_INFO("plain " << plainHash << " triangles " << plain->terrainMesh->triangles);
    UNSCOPED_INFO("portal " << portalHash << " triangles " << portal->terrainMesh->triangles);
    CHECK(plainHash == 792846551093013842ull);
    CHECK(portalHash == 6720694971324766995ull);
}


TEST_CASE("a world scale scales the whole generated world, and only when asked", "[attractor-world][pass2][adr1893]") {
    scene::AttractorGen g;
    g.resolution = 256;
    g.meshSpacing = 16.0f;
    g.meshMinError = 4.0f;
    auto unit = scene::generateAttractorWorld(g);
    scene::AttractorGen h = g;
    h.worldScale = 0.4f;
    CHECK(h.hash() != g.hash());
    scene::AttractorGen same = g;
    same.worldScale = 1.0f;
    CHECK(same.hash() == g.hash()); // absent and 1 are the same world (Pass 1's hash)
    auto small = scene::generateAttractorWorld(h);
    REQUIRE(small->terrainMesh);
    REQUIRE(unit->terrainMesh);
    CHECK(small->extent == Approx(0.4f * unit->extent));
    CHECK(small->gen.worldScale == Approx(0.4f)); // the world keeps the gen it was asked for (the hash check)
    for (const glm::vec2 q : {glm::vec2(100.0f, 200.0f), glm::vec2(-1500.0f, 3300.0f), glm::vec2(2400.0f, -700.0f)}) {
        CHECK(small->sample(0.4f * q) == Approx(0.4f * unit->sample(q)).margin(1e-3));
    }
    REQUIRE(small->flight.size() == unit->flight.size());
    for (std::size_t i = 0; i < unit->flight.size(); i += 97) {
        CHECK(glm::length(glm::vec3(small->flight[i]) - 0.4f * glm::vec3(unit->flight[i])) < 1e-2f);
        CHECK(small->flight[i].w == Approx(unit->flight[i].w)); // the bank is an angle
    }
    CHECK(glm::length(small->eye - 0.4f * unit->eye) < 1e-2f);
    REQUIRE(small->terrainMesh->chunks.size() == unit->terrainMesh->chunks.size());
    const auto& a = unit->terrainMesh->chunks.front();
    const auto& b = small->terrainMesh->chunks.front();
    REQUIRE(a.positions.size() == b.positions.size());
    CHECK(glm::length(b.positions[a.positions.size() / 2] - 0.4f * a.positions[a.positions.size() / 2]) < 1e-3f);
    CHECK(b.uvs[0] == a.uvs[0]); // the strata coordinate is in bands: scale-free
    // the JSON key round-trips, and is written only when it is not 1
    nlohmann::json j = {{"seed", 1}, {"worldScale", 0.4}};
    auto block = scene::attractorWorldFromJson(j);
    REQUIRE(block.has_value());
    CHECK(block->gen.worldScale == Approx(0.4f));
    CHECK(scene::attractorWorldToJson(*block).value("worldScale", 1.0) == Approx(0.4));
    block->gen.worldScale = 1.0f;
    CHECK_FALSE(scene::attractorWorldToJson(*block).contains("worldScale"));
    j["worldScale"] = 5.0;
    CHECK_FALSE(scene::attractorWorldFromJson(j).has_value());
}

TEST_CASE("a look can quiet the contour lines without touching their route", "[attractor-world][pass2][adr1894]") {
    auto block = scene::attractorWorldFromJson(nlohmann::json{{"seed", 1}});
    REQUIRE(block.has_value());
    CHECK(block->look.contourGain == Approx(1.0f)); // by default the lines are as the route drives them
    params::ParameterSet ps;
    const auto p = scene::registerAttractorWorldParameters(ps, *block, "attractorWorld/");
    params::IParameter* gain = ps.find("attractorWorld/contourGain");
    REQUIRE(gain != nullptr);
    gain->setFinalComponent(0, 0.25f);
    scene::AttractorWorldBlock live = *block;
    scene::applyAttractorWorldParameters(p, *block, live);
    CHECK(live.live.contourGain == Approx(0.25f));
    auto withGain = scene::attractorWorldFromJson(nlohmann::json{{"seed", 1}, {"look", {{"contourGain", 0.5}}}});
    REQUIRE(withGain.has_value());
    CHECK(withGain->look.contourGain == Approx(0.5f));
}

TEST_CASE("a pad eases the canyon's ground to a level within its radius, and only there", "[attractor-world][pass2][adr1897]") {
    scene::AttractorGen g;
    g.resolution = 256;
    g.meshSpacing = 16.0f;
    g.meshMinError = 4.0f;
    g.worldScale = 0.4f;
    auto bare = scene::generateAttractorWorld(g);
    REQUIRE(bare->res > 0);
    const float texel = bare->extent / static_cast<float>(bare->res); // world units
    const glm::vec2 c = bare->origin + glm::vec2(0.5f * bare->extent); // the middle of the field (world units)
    const float radius = 12.0f * texel;
    const float level = bare->sample(c) + 7.5f;
    scene::AttractorGen p = g;
    p.pads.push_back({c.x, c.y, radius, level});
    CHECK(p.hash() != g.hash());
    auto padded = scene::generateAttractorWorld(p);
    // flat within two-thirds of the radius
    for (const glm::vec2 d : {glm::vec2(0.0f), glm::vec2(0.3f, 0.2f), glm::vec2(-0.45f, 0.1f), glm::vec2(0.1f, -0.5f)}) {
        CHECK(padded->sample(c + d * radius) == Approx(level).margin(0.05f));
    }
    // untouched beyond it
    for (const glm::vec2 d : {glm::vec2(1.3f, 0.0f), glm::vec2(0.0f, -1.4f), glm::vec2(-1.2f, 0.9f)}) {
        CHECK(padded->sample(c + d * radius) == Approx(bare->sample(c + d * radius)).margin(1e-3f));
    }
    // the flight is planned before the pads: the authored flythrough does not move
    REQUIRE(padded->flight.size() == bare->flight.size());
    CHECK(glm::length(glm::vec3(padded->flight[padded->flight.size() / 2]) - glm::vec3(bare->flight[bare->flight.size() / 2])) < 1e-4f);
    // the block round-trips the pads
    scene::AttractorWorldBlock block;
    block.enabled = true;
    block.gen = p;
    const nlohmann::json j = scene::attractorWorldToJson(block);
    REQUIRE(j.contains("pads"));
    auto back = scene::attractorWorldFromJson(j);
    REQUIRE(back.has_value());
    REQUIRE(back->gen.pads.size() == 1);
    CHECK(back->gen.pads[0].radius == Approx(radius));
    CHECK(back->gen.pads[0].level == Approx(level));
    CHECK(back->gen.hash() == p.hash());
}

TEST_CASE("a look's warmth turns the canyon's key from the warm sun to a cold moon", "[attractor-world][pass2][adr1900]") {
    scene::AttractorLook warm;
    const glm::vec3 sun = scene::attractorSunColor(warm);
    CHECK(sun.r == Approx(1.0f));
    CHECK(sun.b == Approx(0.62f)); // the default is the sun it always was
    scene::AttractorLook cold = warm;
    cold.sunWarmth = 0.0f;
    const glm::vec3 moon = scene::attractorSunColor(cold);
    CHECK(moon.b > moon.r);        // blue over red
    nlohmann::json j = nlohmann::json::parse(R"({"enabled": true, "look": {"sunWarmth": 0.25}})");
    auto block = scene::attractorWorldFromJson(j);
    REQUIRE(block.has_value());
    CHECK(block->look.sunWarmth == Approx(0.25f));
    CHECK(scene::attractorWorldToJson(*block).at("look").value("sunWarmth", 1.0) == Approx(0.25));
    scene::AttractorWorldBlock plain;
    plain.enabled = true;
    CHECK_FALSE(scene::attractorWorldToJson(plain).at("look").contains("sunWarmth")); // saved only when set
}

TEST_CASE("a look sets the key light's shadow bias, contact march and casting", "[attractor-world][pass2][adr1907]") {
    const scene::AttractorLook day;
    CHECK(day.sunShadowBias < 0.0f); // the block's own bias
    CHECK(day.sunContact == 1.0f);   // as the key always was
    CHECK(day.sunCasts == 1.0f);
    nlohmann::json j = nlohmann::json::parse(
        R"({"enabled": true, "sunShadowBias": 3.2, "look": {"sunShadowBias": 0.2, "sunContact": 0, "sunCasts": 1}})");
    auto block = scene::attractorWorldFromJson(j);
    REQUIRE(block.has_value());
    CHECK(block->sunShadowBias == Approx(3.2f));
    CHECK(block->look.sunShadowBias == Approx(0.2f));
    CHECK(block->look.sunContact == 0.0f);
    const nlohmann::json back = scene::attractorWorldToJson(*block).at("look");
    CHECK(back.value("sunShadowBias", -1.0) == Approx(0.2));
    CHECK(back.value("sunContact", 1.0) == 0.0);
    CHECK_FALSE(back.contains("sunCasts")); // the default is not written
    scene::AttractorWorldBlock plain;
    plain.enabled = true;
    const nlohmann::json plainLook = scene::attractorWorldToJson(plain).at("look");
    CHECK_FALSE(plainLook.contains("sunShadowBias"));
    CHECK_FALSE(plainLook.contains("sunContact"));
}

TEST_CASE("the flythrough's gaze is authored: a shorter look-ahead keeps the aim on the travel", "[attractor-world][pass2][adr1909]") {
    scene::AttractorGen lead;
    lead.resolution = 256;
    lead.meshSpacing = 16.0f;
    lead.meshMinError = 4.0f;
    scene::AttractorGen follow = lead;
    follow.flightLookAhead = 0.4f;
    follow.flightLookDown = 0.02f;
    CHECK(follow.validate().has_value());
    CHECK(follow.hash() != lead.hash());
    scene::AttractorGen same = lead;
    same.flightLookAhead = 2.5f; // the defaults hash as they always did
    CHECK(same.hash() == lead.hash());
    // the worst angle between the aim and the direction of travel
    const auto worst = [](const scene::AttractorWorld& w) {
        float out = 0.0f;
        for (std::size_t i = 1; i + 1 < w.flight.size(); ++i) {
            const glm::vec3 v = glm::vec3(w.flight[i + 1]) - glm::vec3(w.flight[i - 1]);
            if (glm::length(v) < 1e-3f) continue;
            const float c = glm::dot(glm::normalize(v), glm::normalize(glm::vec3(w.flightAim[i])));
            out = std::max(out, glm::degrees(std::acos(std::clamp(c, -1.0f, 1.0f))));
        }
        return out;
    };
    const auto a = scene::generateAttractorWorld(lead);
    const auto b = scene::generateAttractorWorld(follow);
    REQUIRE(a->flight.size() == b->flight.size());
    INFO("worst aim-to-travel angle: look-ahead 2.5 s " << worst(*a) << ", 0.4 s " << worst(*b));
    CHECK(worst(*b) < worst(*a));
    // round trip, and absent when default
    nlohmann::json j = nlohmann::json::parse(R"({"enabled": true, "flightLookAhead": 0.6, "flightLookDown": 0.03})");
    auto block = scene::attractorWorldFromJson(j);
    REQUIRE(block.has_value());
    CHECK(block->gen.flightLookAhead == Approx(0.6f));
    const nlohmann::json back = scene::attractorWorldToJson(*block);
    CHECK(back.value("flightLookDown", 0.0) == Approx(0.03));
    scene::AttractorWorldBlock plain;
    plain.enabled = true;
    CHECK_FALSE(scene::attractorWorldToJson(plain).contains("flightLookAhead"));
}

TEST_CASE("the flythrough's path smoothing is authored: a longer window turns the gorge's bends into one curve",
          "[attractor-world][pass3][adr1911]") {
    scene::AttractorGen bends;
    bends.resolution = 256;
    bends.meshSpacing = 16.0f;
    bends.meshMinError = 4.0f;
    scene::AttractorGen curve = bends;
    curve.flightSmooth = 4.0f;
    CHECK(curve.validate().has_value());
    CHECK(curve.hash() != bends.hash());
    scene::AttractorGen bad = bends;
    bad.flightSmooth = 0.0f;
    CHECK_FALSE(bad.validate().has_value());
    // the path's total horizontal turning (degrees), a measure of how much it snakes
    const auto turning = [](const scene::AttractorWorld& w) {
        float out = 0.0f;
        for (std::size_t i = 2; i < w.flight.size(); ++i) {
            const glm::vec2 a(w.flight[i - 1].x - w.flight[i - 2].x, w.flight[i - 1].z - w.flight[i - 2].z);
            const glm::vec2 b(w.flight[i].x - w.flight[i - 1].x, w.flight[i].z - w.flight[i - 1].z);
            if (glm::length(a) < 1e-3f || glm::length(b) < 1e-3f) continue;
            out += glm::degrees(std::abs(std::atan2(a.x * b.y - a.y * b.x, glm::dot(a, b))));
        }
        return out;
    };
    const auto a = scene::generateAttractorWorld(bends);
    const auto b = scene::generateAttractorWorld(curve);
    INFO("total turning: smooth 0.6 s " << turning(*a) << ", 4 s " << turning(*b));
    CHECK(turning(*b) < turning(*a));
    nlohmann::json j = nlohmann::json::parse(R"({"enabled": true, "flightSmooth": 4.0})");
    auto block = scene::attractorWorldFromJson(j);
    REQUIRE(block.has_value());
    CHECK(block->gen.flightSmooth == Approx(4.0f));
    CHECK(scene::attractorWorldToJson(*block).value("flightSmooth", 0.0) == Approx(4.0));
    scene::AttractorWorldBlock plain;
    plain.enabled = true;
    CHECK_FALSE(scene::attractorWorldToJson(plain).contains("flightSmooth"));
}

TEST_CASE("the Mars style: mesas over an open floor, no gorge, wind forms, and only when asked", "[attractor-world][pass2][adr1902]") {
    scene::AttractorGen canyon;
    canyon.resolution = 256;
    canyon.meshSpacing = 16.0f;
    canyon.meshMinError = 4.0f;
    scene::AttractorGen mars = canyon;
    mars.mars = true;
    mars.mesaCover = 0.45f;
    mars.dunes = 8.0f;
    mars.yardangs = 10.0f;
    CHECK(mars.validate().has_value());
    CHECK(mars.hash() != canyon.hash());
    auto m = scene::generateAttractorWorld(mars);
    REQUIRE(m->terrainMesh);
    // no gorge: nothing is cut down to the river's -2 m floor, so there is no river sheet
    CHECK(m->minHeight > 0.0f);
    CHECK(m->terrainMesh->riverIndices.empty());
    // mesas stand over an open floor: the floor is most of the land, the tops are cliffs above it
    int floor = 0, high = 0, n = 0;
    for (std::size_t i = 0; i < m->height.size(); i += 7) {
        const float h = m->height[i];
        ++n;
        if (h < m->minHeight + 30.0f) ++floor;
        if (h > m->minHeight + 150.0f) ++high;
    }
    CHECK(floor > n / 3);
    CHECK(high > n / 50);
    // round-trips, and a bad value is refused
    scene::AttractorWorldBlock block;
    block.enabled = true;
    block.gen = mars;
    auto back = scene::attractorWorldFromJson(scene::attractorWorldToJson(block));
    REQUIRE(back.has_value());
    CHECK(back->gen.mars);
    CHECK(back->gen.hash() == mars.hash());
    scene::AttractorGen bad = mars;
    bad.mesaCover = 1.5f;
    CHECK_FALSE(bad.validate().has_value());
    CHECK_FALSE(scene::attractorWorldToJson(scene::AttractorWorldBlock{}).contains("mars"));
}
