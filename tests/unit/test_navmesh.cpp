// ADR-2221 (115): the Recast/Detour navigation mesh -- built over a procedural multi-level fixture, its
// determinism across threads, its cache, its INavSurface face, and its place in the crowd block.
// Neon Dreams' real build is timed by the hidden `[.neon]` case (local only; the cast is never in CI).
#include "crowd/crowd_desc.hpp"
#include "nav/navmesh.hpp"

#include "assets/asset_registry.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <cstring>
#include <string>
#include <unistd.h>

using namespace avgen;
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

// An axis-aligned box's six faces, outward (CCW seen from outside).
void box(nav::NavGeometry& g, glm::vec3 lo, glm::vec3 hi) {
    const glm::vec3 c[8] = {{lo.x, lo.y, lo.z}, {hi.x, lo.y, lo.z}, {hi.x, lo.y, hi.z}, {lo.x, lo.y, hi.z},
                            {lo.x, hi.y, lo.z}, {hi.x, hi.y, lo.z}, {hi.x, hi.y, hi.z}, {lo.x, hi.y, hi.z}};
    const int f[12][3] = {{4, 7, 6}, {4, 6, 5}, {0, 1, 2}, {0, 2, 3}, {0, 4, 5}, {0, 5, 1},
                          {1, 5, 6}, {1, 6, 2}, {2, 6, 7}, {2, 7, 3}, {3, 7, 4}, {3, 4, 0}};
    for (const auto& t : f) {
        const auto base = static_cast<std::uint32_t>(g.vertices.size());
        for (int k = 0; k < 3; ++k) {
            g.vertices.push_back(c[t[k]]);
        }
        g.indices.insert(g.indices.end(), {base, base + 1, base + 2});
    }
}

void quad(nav::NavGeometry& g, glm::vec3 a, glm::vec3 b, glm::vec3 c, glm::vec3 d) { // (b-a)x(c-a) points up
    const auto base = static_cast<std::uint32_t>(g.vertices.size());
    g.vertices.insert(g.vertices.end(), {a, b, c, d});
    g.indices.insert(g.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
}

// Ground 40 x 40 at y = 0; a 10 x 10 deck whose top is at y = 3 standing on four posts, so there is
// walkable ground UNDER it (2.8 m of headroom); a 12 m ramp from the ground up to its south edge.
nav::NavGeometry fixture() {
    nav::NavGeometry g;
    box(g, {-20.0f, -0.5f, -20.0f}, {20.0f, 0.0f, 20.0f});
    box(g, {0.0f, 2.8f, 0.0f}, {10.0f, 3.0f, 10.0f});
    for (const glm::vec2 p : {glm::vec2(0.0f, 0.0f), glm::vec2(9.6f, 0.0f), glm::vec2(0.0f, 9.6f), glm::vec2(9.6f, 9.6f)}) {
        box(g, {p.x, 0.0f, p.y}, {p.x + 0.4f, 2.8f, p.y + 0.4f});
    }
    quad(g, {2.0f, 0.0f, -12.0f}, {2.0f, 3.0f, 0.0f}, {6.0f, 3.0f, 0.0f}, {6.0f, 0.0f, -12.0f});
    return g;
}

struct CacheDir {
    fs::path dir;
    CacheDir() {
        dir = fs::temp_directory_path() / ("avgen-navmesh-test-" + std::to_string(::getpid()));
        fs::remove_all(dir);
        ::setenv("AVGEN_NAV_CACHE", dir.c_str(), 1);
    }
    ~CacheDir() {
        fs::remove_all(dir);
        ::unsetenv("AVGEN_NAV_CACHE");
    }
};

std::uint64_t edgeHash(const nav::NavMesh& m) {
    std::vector<glm::vec3> pts;
    std::vector<std::uint8_t> b;
    m.edges(pts, b);
    std::uint64_t h = 1469598103934665603ull;
    for (const glm::vec3& p : pts) {
        std::uint32_t w[3];
        std::memcpy(w, &p, 12);
        for (std::uint32_t x : w) {
            h = (h ^ x) * 1099511628211ull;
        }
    }
    return h;
}

} // namespace

TEST_CASE("a navmesh walks two levels: the ground, a deck over it, and the ramp between", "[navmesh][adr2221]") {
    CacheDir cache;
    nav::NavMesh m;
    nav::NavMeshSettings s;
    s.tileCells = 64;
    REQUIRE(m.build(fixture(), s, false));
    REQUIRE(m.valid());
    CHECK(m.stats().polygons > 0);
    glm::vec3 on;
    REQUIRE(m.nearest({5.0f, 3.2f, 5.0f}, 1.0f, 1.0f, on));
    CHECK(std::fabs(on.y - 3.0f) < 0.3f); // on the deck
    REQUIRE(m.nearest({5.0f, 0.2f, 5.0f}, 1.0f, 1.0f, on));
    CHECK(std::fabs(on.y - 0.0f) < 0.3f); // and under it, the same XZ: two layers
    const nav::NavMesh::Path3 p = m.findPath({-15.0f, 0.0f, -15.0f}, {5.0f, 3.0f, 5.0f}, 0.3f);
    REQUIRE(p.status == nav::NavStatus::Ok);
    REQUIRE_FALSE(p.points.empty());
    CHECK(std::fabs(p.points.back().y - 3.0f) < 0.3f);
    bool climbed = false; // some corner on the ramp, between the levels
    for (const glm::vec3& q : p.points) {
        climbed = climbed || (q.y > 0.3f && q.y < 2.7f);
    }
    CHECK(climbed);
    CHECK(p.length > glm::length(glm::vec3(20.0f, 3.0f, 20.0f)));
}

TEST_CASE("a navmesh build gives the same tiles on 1 and 8 threads", "[navmesh][determinism][adr2221]") {
    nav::NavMeshSettings s;
    s.tileCells = 32; // several tiles
    s.threads = 1;
    nav::NavMesh a;
    REQUIRE(a.build(fixture(), s, false));
    s.threads = 8;
    nav::NavMesh b;
    REQUIRE(b.build(fixture(), s, false));
    CHECK(a.stats().tilesBuilt > 4);
    CHECK(a.stats().polygons == b.stats().polygons);
    CHECK(edgeHash(a) == edgeHash(b));
}

TEST_CASE("a navmesh is cached by geometry and settings", "[navmesh][cache][adr2221]") {
    CacheDir cache;
    nav::NavMeshSettings s;
    s.tileCells = 32;
    nav::NavMesh first;
    REQUIRE(first.build(fixture(), s));
    CHECK_FALSE(first.stats().fromCache);
    CHECK(fs::exists(first.stats().cacheFile));
    nav::NavMesh second;
    REQUIRE(second.build(fixture(), s));
    CHECK(second.stats().fromCache);
    CHECK(second.stats().polygons == first.stats().polygons);
    CHECK(edgeHash(second) == edgeHash(first));
    s.agentRadius = 0.6f; // a different key: built, not loaded
    nav::NavMesh third;
    REQUIRE(third.build(fixture(), s));
    CHECK_FALSE(third.stats().fromCache);
}

TEST_CASE("the navmesh surface answers the crowd's questions on the layer it is asked about", "[navmesh][surface][adr2221]") {
    auto m = std::make_shared<nav::NavMesh>();
    nav::NavMeshSettings s;
    s.tileCells = 64;
    REQUIRE(m->build(fixture(), s, false));
    nav::NavMeshSurface surface(m);
    REQUIRE(surface.valid());
    CHECK(surface.backend() == nav::NavBackend::NavMesh);
    float y = 0.2f; // the hint: the ground layer
    REQUIRE(surface.ground({5.0f, 5.0f}, y));
    CHECK(std::fabs(y) < 0.3f);
    y = 3.1f; // the deck
    REQUIRE(surface.ground({5.0f, 5.0f}, y));
    CHECK(std::fabs(y - 3.0f) < 0.3f);
    surface.setLayerHint(0.0f);
    const nav::NavPath p = surface.findPath({-15.0f, -15.0f}, {15.0f, 15.0f}, 0.3f);
    CHECK(p.status == nav::NavStatus::Ok);
    CHECK_FALSE(surface.lineClear({-15.0f, 0.0f}, {-15.0f, 30.0f}, 0.3f)); // off the edge of the world
    CHECK(surface.lineClear({-15.0f, -15.0f}, {-15.0f, 10.0f}, 0.3f));
    std::vector<nav::NavDisc> discs;
    std::vector<nav::NavSegment> walls;
    surface.staticObstacles({0.0f, -18.5f}, 3.0f, discs, walls); // near the world's edge: its boundary is a wall
    CHECK_FALSE(walls.empty());
    CHECK(surface.contentKey() == m->stats().key);
}

TEST_CASE("the crowd block's surface round-trips and builds a navmesh in the composition", "[navmesh][crowd][adr2221]") {
    CacheDir cache;
    const json crowd = {{"surface", {{"backend", "navmesh"}, {"cellSize", 0.3}, {"tileCells", 64}}}};
    auto d = crowd::crowdFromJson(crowd);
    REQUIRE(d.has_value());
    CHECK(d->surface.backend == "navmesh");
    CHECK(crowd::crowdToJson(*crowd::crowdFromJson(crowd::crowdToJson(*d))) == crowd::crowdToJson(*d));
    CHECK_FALSE(crowd::crowdFromJson(json{{"surface", {{"backend", "voxels"}}}}).has_value());
    const json slab = {{"name", "deck"},
                       {"kind", "procedural"},
                       {"position", {0.0, 1.0, 0.0}},
                       {"procedural",
                        {{"source", {{"kind", "box"}, {"size", {30.0, 0.4, 30.0}}, {"subdivisions", 1}}},
                         {"distribution", {{"kind", "single"}}}}}};
    const json doc = {{"format", "avgen-scene"}, {"version", 1}, {"name", "navmesh"}, {"nodes", json::array({slab})},
                      {"crowd", crowd}};
    assets::AssetRegistry registry{fs::temp_directory_path()};
    auto loaded = scene::Composition::fromJson(doc, registry);
    REQUIRE(loaded.has_value());
    params::ParameterSet parameters;
    params::Modulator modulator;
    (*loaded)->attach(parameters, modulator); // the flatten the navmesh is gathered from
    const nav::NavMesh* m = (*loaded)->navMesh();
    REQUIRE(m != nullptr);
    CHECK(m->stats().polygons > 0);
    CHECK_FALSE((*loaded)->navDebugPoints().empty());
    glm::vec3 on;
    REQUIRE(m->nearest({0.0f, 1.3f, 0.0f}, 1.0f, 1.0f, on));
    CHECK(std::fabs(on.y - 1.2f) < 0.3f); // the slab's top
}

TEST_CASE("Neon Dreams' navmesh: cold build and cache load", "[.neon][navmesh][perf][adr2221]") {
    const char* env = std::getenv("AVGEN_ND_SCENE");
    if (env == nullptr || !fs::exists(env)) {
        SKIP("set AVGEN_ND_SCENE to a generated neon-dreams.scene.json with no crowd block (local only)");
    }
    CacheDir cache;
    assets::AssetRegistry registry{fs::path(env).parent_path()};
    auto loaded = scene::Composition::loadFile(env, registry);
    REQUIRE(loaded.has_value());
    params::ParameterSet parameters;
    params::Modulator modulator;
    (*loaded)->attach(parameters, modulator); // the flatten
    const scene::Scene& sc = (*loaded)->scene();
    REQUIRE_FALSE(sc.procedurals.empty());
    // A scene whose crowd block asks for a navmesh builds (and caches) it during the flatten above, and the
    // "cold" build below would then be a cache load. Time the plain scene.
    REQUIRE((*loaded)->navMesh() == nullptr);
    const auto t0 = std::chrono::steady_clock::now();
    const nav::NavGeometry g = nav::gatherNavGeometry(sc, 3000.0f);
    const double gatherMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    nav::NavMeshSettings s; // the defaults: 0.3 m cells, 128-cell tiles, 8 threads
    nav::NavMesh cold;
    REQUIRE(cold.build(g, s));
    nav::NavMesh warm;
    REQUIRE(warm.build(g, s));
    const auto& c = cold.stats();
    const auto& w = warm.stats();
    std::printf("neon-dreams navmesh: %zu triangles; gather %.0f ms; key hash %.0f ms | cold build %.0f ms wall, tile CPU sum "
                "%.0f ms, tile median %.1f p95 %.1f max %.1f ms; %zu tiles of %dx%d, %zu polygons, %.1f MB | cache load %.0f ms "
                "(+hash %.0f ms), %zu polygons\n",
                c.triangles, gatherMs, c.hashMs, c.buildMs, c.tileCpuMs, c.tileMedianMs, c.tileP95Ms, c.tileMaxMs,
                c.tilesBuilt, c.tilesX, c.tilesZ, c.polygons, static_cast<double>(c.dataBytes) / 1e6, w.cacheLoadMs,
                w.hashMs, w.polygons);
    CHECK(w.fromCache);
    CHECK(w.polygons == c.polygons);
    CHECK(c.buildMs <= 3000.0);
    CHECK(w.cacheLoadMs + w.hashMs <= 100.0);
}
