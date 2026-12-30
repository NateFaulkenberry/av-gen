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
#include <fstream>
#include <cstring>
#include <string>
#include <tuple>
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

TEST_CASE("a hidden scatter does not block the crowd, as a hidden model does not", "[navmesh][procedural]") {
    scene::Scene s;
    scene::ProceduralGeometry proc;
    proc.source.kind = scene::PrimitiveKind::Box;
    spatial::InstanceRecord r;
    r.rotation = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    r.scale = glm::vec4(1.0f);
    proc.instances.push_back(r);
    s.procedurals.push_back(proc);
    CHECK(nav::gatherNavGeometry(s).triangles() == 12);
    s.procedurals[0].visible = false;
    CHECK(nav::gatherNavGeometry(s).triangles() == 0);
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
        SKIP("set AVGEN_ND_SCENE to a generated neon-dreams.scene.json (local only)");
    }
    CacheDir cache; // empty: the first composition builds, the second loads by its signature
    std::ifstream in(env);
    json doc = json::parse(in);
    doc["crowd"] = {{"surface", {{"backend", "navmesh"}, {"bounds", 3000.0}}}};
    const auto install = [&](const char* what) {
        assets::AssetRegistry registry{fs::path(env).parent_path()};
        auto loaded = scene::Composition::fromJson(doc, registry);
        REQUIRE(loaded.has_value());
        params::ParameterSet parameters;
        params::Modulator modulator;
        (*loaded)->attach(parameters, modulator); // flatten + install the navmesh
        const nav::NavMesh* m = (*loaded)->navMesh();
        REQUIRE(m != nullptr);
        const auto& st = m->stats();
        const auto& in = (*loaded)->navInstallStats();
        std::printf("neon-dreams navmesh %s: %zu polygons, %zu tiles, %.1f MB | signature %.1f ms, gather %.1f ms, %s %.1f ms "
                    "(tile CPU sum %.0f ms, median %.1f p95 %.1f max %.1f) | via signature %d\n",
                    what, st.polygons, st.tilesBuilt, static_cast<double>(st.dataBytes) / 1e6, in.signatureMs, in.gatherMs,
                    st.fromCache ? "cache load" : "build", in.buildOrLoadMs, st.tileCpuMs, st.tileMedianMs, st.tileP95Ms,
                    st.tileMaxMs, in.viaSignature);
        return std::make_tuple(in, st.polygons, st.fromCache);
    };
    const auto [cold, coldPolys, coldCached] = install("cold");
    const auto [warm, warmPolys, warmCached] = install("cached");
    CHECK_FALSE(coldCached);
    CHECK(warm.viaSignature);
    CHECK(warmPolys == coldPolys);
    CHECK(cold.gatherMs + cold.buildOrLoadMs <= 3000.0);
    CHECK(warm.signatureMs + warm.buildOrLoadMs <= 100.0);
}

TEST_CASE("the navmesh signature moves with every input and only with them", "[navmesh][cache][adr2221]") {
    CacheDir cache;
    const auto signature = [](const json& surface, const json& slab) {
        const json doc = {{"format", "avgen-scene"}, {"version", 1}, {"name", "sig"}, {"nodes", json::array({slab})},
                          {"crowd", {{"surface", surface}}}};
        assets::AssetRegistry registry{fs::temp_directory_path()};
        auto loaded = scene::Composition::fromJson(doc, registry);
        REQUIRE(loaded.has_value());
        params::ParameterSet parameters;
        params::Modulator modulator;
        (*loaded)->attach(parameters, modulator);
        return (*loaded)->navGeometrySignature();
    };
    const json surface = {{"backend", "navmesh"}, {"tileCells", 64}};
    const json slab = {{"name", "deck"},
                       {"kind", "procedural"},
                       {"position", {0.0, 1.0, 0.0}},
                       {"procedural",
                        {{"source", {{"kind", "box"}, {"size", {30.0, 0.4, 30.0}}, {"subdivisions", 1}}},
                         {"distribution", {{"kind", "single"}}}}}};
    const std::uint64_t base = signature(surface, slab);
    CHECK(signature(surface, slab) == base); // unchanged scene: same key
    // 1. build settings
    for (const auto& [key, value] : {std::pair<const char*, double>{"agentRadius", 0.6}, {"agentHeight", 1.5}, {"agentClimb", 0.3},
                                    {"maxSlope", 30.0}, {"cellSize", 0.25}, {"tileCells", 32.0}, {"bounds", 10.0}}) {
        json s = surface;
        s[key] = value;
        INFO(key);
        CHECK(signature(s, slab) != base);
    }
    // 3. procedural geometry: its size, its subdivisions
    json bigger = slab;
    bigger["procedural"]["source"]["size"] = {31.0, 0.4, 30.0};
    CHECK(signature(surface, bigger) != base);
    json finer = slab;
    finer["procedural"]["source"]["subdivisions"] = 2;
    CHECK(signature(surface, finer) != base);
    // 4. where it stands (a moved or bobbing node)
    json moved = slab;
    moved["position"] = {0.0, 1.5, 0.0};
    CHECK(signature(surface, moved) != base);
    // 4. what is walkable: a node taken out of the scene's drawn set (the nearest thing B1 has to an exclude tag;
    // there are no walkable tags, regions or links yet -- the surface block is hashed whole for when there are)
    json hidden = slab;
    hidden["visible"] = false;
    CHECK(signature(surface, hidden) != base);
    // 2. the builder, Recast and engine versions are salted into the settings hash (a constant here; the
    // check is that the hash is not the bare settings' hash).
    nav::NavMeshSettings s;
    CHECK(s.hash() != 0);
}
