#include "nav/navmesh.hpp"

#include "core/build_info.hpp"
#include "core/log.hpp"
#include <fmt/format.h>
#include "pathtrace/snapshot.hpp"
#include "scene/scene.hpp"

#include <DetourAlloc.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>
#include <DetourNavMeshQuery.h>
#include <Recast.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#include <time.h>

namespace avgen::nav {

namespace {

constexpr std::uint32_t kCacheMagic = 0x4D4E5641u; // "AVNM"
constexpr std::uint32_t kCacheVersion = 1;
constexpr unsigned short kWalkFlag = 1;

// A 64-bit hash over 8-byte words: fast enough for a 130 MB soup (the cache key must cost far less than
// the build it saves), and it reads every byte.
std::uint64_t wordHash(std::uint64_t h, const void* data, std::size_t bytes) {
    const auto* p = static_cast<const unsigned char*>(data);
    std::size_t i = 0;
    for (; i + 8 <= bytes; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
    }
    for (; i < bytes; ++i) {
        h = (h ^ p[i]) * 1099511628211ull;
    }
    return h;
}

double threadMs() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_nsec) * 1e-6;
}

double msSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

struct TileResult {
    std::vector<unsigned char> data;
    int polygons = 0;
    double cpuMs = 0.0;
};

// One tile, Recast end to end (the stages of Mononen's tiled sample), into Detour tile data.
TileResult buildTile(const NavGeometry& g, const std::vector<int>& tris, const NavMeshSettings& s, int tx, int tz,
                     const glm::vec3& bmin, const glm::vec3& bmax) {
    TileResult out;
    const double cpu0 = threadMs();
    rcContext ctx(false);
    rcConfig cfg{};
    cfg.cs = s.cellSize;
    cfg.ch = s.cellHeight;
    cfg.walkableSlopeAngle = s.maxSlopeDegrees;
    cfg.walkableHeight = static_cast<int>(std::ceil(s.agentHeight / cfg.ch));
    cfg.walkableClimb = static_cast<int>(std::floor(s.agentClimb / cfg.ch));
    cfg.walkableRadius = static_cast<int>(std::ceil(s.agentRadius / cfg.cs));
    cfg.maxEdgeLen = static_cast<int>(s.maxEdgeLength / cfg.cs);
    cfg.maxSimplificationError = s.maxSimplificationError;
    cfg.minRegionArea = static_cast<int>(s.minRegionArea);
    cfg.mergeRegionArea = static_cast<int>(s.mergeRegionArea);
    cfg.maxVertsPerPoly = 6;
    cfg.tileSize = s.tileCells;
    cfg.borderSize = cfg.walkableRadius + 3;
    cfg.width = cfg.tileSize + cfg.borderSize * 2;
    cfg.height = cfg.tileSize + cfg.borderSize * 2;
    cfg.detailSampleDist = s.detailSampleDistance < 0.9f ? 0.0f : cfg.cs * s.detailSampleDistance;
    cfg.detailSampleMaxError = cfg.ch * s.detailSampleMaxError;
    const float tileWorld = static_cast<float>(cfg.tileSize) * cfg.cs;
    cfg.bmin[0] = bmin.x + static_cast<float>(tx) * tileWorld - static_cast<float>(cfg.borderSize) * cfg.cs;
    cfg.bmin[1] = bmin.y;
    cfg.bmin[2] = bmin.z + static_cast<float>(tz) * tileWorld - static_cast<float>(cfg.borderSize) * cfg.cs;
    cfg.bmax[0] = bmin.x + static_cast<float>(tx + 1) * tileWorld + static_cast<float>(cfg.borderSize) * cfg.cs;
    cfg.bmax[1] = bmax.y;
    cfg.bmax[2] = bmin.z + static_cast<float>(tz + 1) * tileWorld + static_cast<float>(cfg.borderSize) * cfg.cs;

    const float* verts = &g.vertices[0].x;
    const int nverts = static_cast<int>(g.vertices.size());
    const int ntris = static_cast<int>(tris.size() / 3);
    std::vector<unsigned char> areas(static_cast<std::size_t>(ntris), 0);

    rcHeightfield* hf = rcAllocHeightfield();
    rcCompactHeightfield* chf = nullptr;
    rcContourSet* cset = nullptr;
    rcPolyMesh* pmesh = nullptr;
    rcPolyMeshDetail* dmesh = nullptr;
    const auto done = [&]() {
        rcFreeHeightField(hf);
        rcFreeCompactHeightfield(chf);
        rcFreeContourSet(cset);
        rcFreePolyMesh(pmesh);
        rcFreePolyMeshDetail(dmesh);
        out.cpuMs = threadMs() - cpu0;
        return out;
    };
    if (hf == nullptr || !rcCreateHeightfield(&ctx, *hf, cfg.width, cfg.height, cfg.bmin, cfg.bmax, cfg.cs, cfg.ch)) {
        return done();
    }
    rcMarkWalkableTriangles(&ctx, cfg.walkableSlopeAngle, verts, nverts, tris.data(), ntris, areas.data());
    if (!rcRasterizeTriangles(&ctx, verts, nverts, tris.data(), areas.data(), ntris, *hf, cfg.walkableClimb)) {
        return done();
    }
    rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *hf);
    rcFilterLedgeSpans(&ctx, cfg.walkableHeight, cfg.walkableClimb, *hf);
    rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *hf);
    chf = rcAllocCompactHeightfield();
    if (chf == nullptr || !rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, *hf, *chf)) {
        return done();
    }
    rcFreeHeightField(hf);
    hf = nullptr;
    if (!rcErodeWalkableArea(&ctx, cfg.walkableRadius, *chf) || !rcBuildDistanceField(&ctx, *chf) ||
        !rcBuildRegions(&ctx, *chf, cfg.borderSize, cfg.minRegionArea, cfg.mergeRegionArea)) {
        return done();
    }
    cset = rcAllocContourSet();
    if (cset == nullptr || !rcBuildContours(&ctx, *chf, cfg.maxSimplificationError, cfg.maxEdgeLen, *cset) ||
        cset->nconts == 0) {
        return done();
    }
    pmesh = rcAllocPolyMesh();
    if (pmesh == nullptr || !rcBuildPolyMesh(&ctx, *cset, cfg.maxVertsPerPoly, *pmesh) || pmesh->npolys == 0) {
        return done();
    }
    dmesh = rcAllocPolyMeshDetail();
    if (dmesh == nullptr ||
        !rcBuildPolyMeshDetail(&ctx, *pmesh, *chf, cfg.detailSampleDist, cfg.detailSampleMaxError, *dmesh)) {
        return done();
    }
    for (int i = 0; i < pmesh->npolys; ++i) {
        pmesh->flags[i] = pmesh->areas[i] == RC_WALKABLE_AREA ? kWalkFlag : 0;
    }
    dtNavMeshCreateParams p{};
    p.verts = pmesh->verts;
    p.vertCount = pmesh->nverts;
    p.polys = pmesh->polys;
    p.polyAreas = pmesh->areas;
    p.polyFlags = pmesh->flags;
    p.polyCount = pmesh->npolys;
    p.nvp = pmesh->nvp;
    p.detailMeshes = dmesh->meshes;
    p.detailVerts = dmesh->verts;
    p.detailVertsCount = dmesh->nverts;
    p.detailTris = dmesh->tris;
    p.detailTriCount = dmesh->ntris;
    p.walkableHeight = s.agentHeight;
    p.walkableRadius = s.agentRadius;
    p.walkableClimb = s.agentClimb;
    p.tileX = tx;
    p.tileY = tz;
    p.tileLayer = 0;
    std::memcpy(p.bmin, pmesh->bmin, sizeof p.bmin);
    std::memcpy(p.bmax, pmesh->bmax, sizeof p.bmax);
    p.cs = cfg.cs;
    p.ch = cfg.ch;
    p.buildBvTree = true;
    unsigned char* data = nullptr;
    int size = 0;
    if (dtCreateNavMeshData(&p, &data, &size) && data != nullptr) {
        out.data.assign(data, data + size);
        out.polygons = pmesh->npolys;
        dtFree(data);
    }
    return done();
}

} // namespace

std::uint64_t NavGeometry::hash() const {
    std::uint64_t h = 0x243F6A8885A308D3ull;
    h = wordHash(h, vertices.data(), vertices.size() * sizeof(glm::vec3));
    return wordHash(h, indices.data(), indices.size() * sizeof(std::uint32_t));
}

// What a cached mesh depends on beyond geometry and settings: the builder (this file's version), Recast's
// version, and the engine build (its procedural generators and loaders make the geometry). A new build
// therefore rebuilds once; a stale mesh is a silent correctness bug, a rebuild costs a second.
constexpr const char* kNavBuilderVersion = "avgen-navmesh 2; recastnavigation 1.6.0; ";

std::uint64_t navBuilderSalt() {
    const std::string all = std::string(kNavBuilderVersion) + build::revision();
    return wordHash(0x3F84D5B5B5470917ull, all.data(), all.size());
}

std::uint64_t NavMeshSettings::hash() const {
    const float f[] = {cellSize, cellHeight, agentHeight, agentRadius, agentClimb, maxSlopeDegrees, static_cast<float>(tileCells),
                       maxEdgeLength, maxSimplificationError, minRegionArea, mergeRegionArea, detailSampleDistance,
                       detailSampleMaxError};
    return wordHash(0x13198A2E03707344ull ^ kCacheVersion ^ navBuilderSalt(), f, sizeof f);
}

NavGeometry gatherNavGeometry(const scene::Scene& scene, float boundsHalfSize) {
    NavGeometry g;
    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(scene);
    const auto keep = [&](const glm::vec3& a, const glm::vec3& b, const glm::vec3& c) {
        if (boundsHalfSize <= 0.0f) {
            return true;
        }
        const glm::vec3 m = (a + b + c) / 3.0f;
        return std::fabs(m.x) <= boundsHalfSize && std::fabs(m.z) <= boundsHalfSize;
    };
    const auto append = [&](const std::vector<glm::vec3>& positions, const std::vector<std::uint32_t>& indices,
                            const glm::mat4* transform) {
        for (std::size_t t = 0; t + 2 < indices.size(); t += 3) {
            glm::vec3 v[3];
            for (int k = 0; k < 3; ++k) {
                const glm::vec3& p = positions[indices[t + static_cast<std::size_t>(k)]];
                v[k] = transform != nullptr ? glm::vec3(*transform * glm::vec4(p, 1.0f)) : p;
            }
            if (!keep(v[0], v[1], v[2])) {
                continue;
            }
            const auto base = static_cast<std::uint32_t>(g.vertices.size());
            g.vertices.insert(g.vertices.end(), {v[0], v[1], v[2]});
            g.indices.insert(g.indices.end(), {base, base + 1, base + 2});
        }
    };
    for (const pathtrace::TriangleMesh& m : snap.meshes) {
        if (m.deforming) {
            continue; // a skinned body: the crowd does not walk on its own members
        }
        append(m.positions, m.indices, nullptr);
    }
    for (const pathtrace::InstancedObject& o : snap.instanced) {
        for (const glm::mat4& xf : o.transforms) {
            append(o.source.positions, o.source.indices, &xf);
        }
    }
    return g;
}

NavMesh::NavMesh() = default;

NavMesh::~NavMesh() {
    dtFreeNavMeshQuery(query_);
    dtFreeNavMesh(mesh_);
}

std::filesystem::path NavMesh::cacheDirectory() {
    if (const char* env = std::getenv("AVGEN_NAV_CACHE"); env != nullptr && *env != '\0') {
        return env;
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        return std::filesystem::path(home) / "Library" / "Caches" / "avgen" / "navmesh";
    }
    return std::filesystem::temp_directory_path() / "avgen-navmesh";
}

bool NavMesh::initDetour(const glm::vec3& origin, float tileWorld, int maxTiles) {
    dtFreeNavMeshQuery(query_);
    dtFreeNavMesh(mesh_);
    query_ = nullptr;
    mesh_ = dtAllocNavMesh();
    if (mesh_ == nullptr) {
        return false;
    }
    dtNavMeshParams params{};
    params.orig[0] = origin.x;
    params.orig[1] = origin.y;
    params.orig[2] = origin.z;
    params.tileWidth = tileWorld;
    params.tileHeight = tileWorld;
    // 32-bit refs: 22 bits for tile + polygon (10 are the salt). The tile bits cover the tiles actually built;
    // the rest is the per-tile polygon budget, refused loudly below rather than truncated.
    int tileBits = 0;
    while ((1 << tileBits) < std::max(1, maxTiles)) {
        ++tileBits;
    }
    params.maxTiles = 1 << tileBits;
    params.maxPolys = 1 << std::max(4, 22 - tileBits);
    if (dtStatusFailed(mesh_->init(&params))) {
        return false;
    }
    query_ = dtAllocNavMeshQuery();
    return query_ != nullptr && !dtStatusFailed(query_->init(mesh_, 4096));
}

bool NavMesh::build(const NavGeometry& geometry, const NavMeshSettings& settings, bool useCache) {
    settings_ = settings;
    stats_ = {};
    tileData_.clear();
    stats_.triangles = geometry.triangles();
    const auto h0 = std::chrono::steady_clock::now();
    stats_.key = wordHash(geometry.hash(), &settings, 0) ^ settings.hash();
    stats_.hashMs = msSince(h0);
    const std::filesystem::path file = cacheDirectory() / (fmt::format("{:016x}.navmesh", stats_.key));
    stats_.cacheFile = file.string();
    if (useCache && std::filesystem::exists(file)) {
        const auto c0 = std::chrono::steady_clock::now();
        if (loadCache(file)) {
            stats_.cacheLoadMs = msSince(c0);
            stats_.fromCache = true;
            return true;
        }
        log::warn("navmesh: cache file '{}' is unreadable; rebuilding", file.string());
    }
    if (geometry.vertices.empty()) {
        return initDetour(glm::vec3(0.0f), static_cast<float>(settings.tileCells) * settings.cellSize, 1);
    }
    const auto b0 = std::chrono::steady_clock::now();
    glm::vec3 bmin(1e30f), bmax(-1e30f);
    for (const glm::vec3& v : geometry.vertices) {
        bmin = glm::min(bmin, v);
        bmax = glm::max(bmax, v);
    }
    bmin.y -= 1.0f;
    bmax.y += settings.agentHeight + 1.0f;
    const float tileWorld = static_cast<float>(settings.tileCells) * settings.cellSize;
    const int tw = std::max(1, static_cast<int>(std::ceil((bmax.x - bmin.x) / tileWorld)));
    const int th = std::max(1, static_cast<int>(std::ceil((bmax.z - bmin.z) / tileWorld)));
    stats_.tilesX = tw;
    stats_.tilesZ = th;
    // Bin triangles to tiles, with each tile's border.
    const float border = (std::ceil(settings.agentRadius / settings.cellSize) + 3.0f) * settings.cellSize;
    std::vector<std::vector<int>> bins(static_cast<std::size_t>(tw) * static_cast<std::size_t>(th));
    for (std::size_t t = 0; t + 2 < geometry.indices.size(); t += 3) {
        const glm::vec3& a = geometry.vertices[geometry.indices[t]];
        const glm::vec3& b = geometry.vertices[geometry.indices[t + 1]];
        const glm::vec3& c = geometry.vertices[geometry.indices[t + 2]];
        const glm::vec3 lo = glm::min(a, glm::min(b, c)) - glm::vec3(border);
        const glm::vec3 hi = glm::max(a, glm::max(b, c)) + glm::vec3(border);
        const int x0 = std::clamp(static_cast<int>((lo.x - bmin.x) / tileWorld), 0, tw - 1);
        const int x1 = std::clamp(static_cast<int>((hi.x - bmin.x) / tileWorld), 0, tw - 1);
        const int z0 = std::clamp(static_cast<int>((lo.z - bmin.z) / tileWorld), 0, th - 1);
        const int z1 = std::clamp(static_cast<int>((hi.z - bmin.z) / tileWorld), 0, th - 1);
        for (int z = z0; z <= z1; ++z) {
            for (int x = x0; x <= x1; ++x) {
                auto& bin = bins[static_cast<std::size_t>(x + z * tw)];
                bin.insert(bin.end(), {static_cast<int>(geometry.indices[t]), static_cast<int>(geometry.indices[t + 1]),
                                       static_cast<int>(geometry.indices[t + 2])});
            }
        }
    }
    std::vector<int> work;
    for (int i = 0; i < tw * th; ++i) {
        if (!bins[static_cast<std::size_t>(i)].empty()) {
            work.push_back(i);
        }
    }
    std::vector<TileResult> results(work.size());
    std::atomic<std::size_t> next{0};
    const auto worker = [&]() {
        for (;;) {
            const std::size_t k = next.fetch_add(1);
            if (k >= work.size()) {
                return;
            }
            const int ti = work[k];
            results[k] = buildTile(geometry, bins[static_cast<std::size_t>(ti)], settings, ti % tw, ti / tw, bmin, bmax);
        }
    };
    const int threads = std::max(1, settings.threads);
    std::vector<std::thread> pool;
    for (int i = 1; i < threads; ++i) {
        pool.emplace_back(worker);
    }
    worker();
    for (std::thread& t : pool) {
        t.join();
    }
    // Added in tile order, whatever order the threads finished in.
    int nonEmpty = 0;
    std::vector<double> tileMs;
    for (const TileResult& r : results) {
        tileMs.push_back(r.cpuMs);
        stats_.tileCpuMs += r.cpuMs;
        nonEmpty += r.data.empty() ? 0 : 1;
    }
    if (!initDetour(bmin, tileWorld, std::max(1, nonEmpty))) {
        return false;
    }
    for (TileResult& r : results) {
        if (r.data.empty()) {
            continue;
        }
        auto* copy = static_cast<unsigned char*>(dtAlloc(r.data.size(), DT_ALLOC_PERM));
        std::memcpy(copy, r.data.data(), r.data.size());
        if (dtStatusFailed(mesh_->addTile(copy, static_cast<int>(r.data.size()), DT_TILE_FREE_DATA, 0, nullptr))) {
            dtFree(copy);
            log::warn("navmesh: a tile of {} polygons was refused (over the per-tile budget?); its ground is missing "
                      "from the mesh -- use smaller tiles (crowd.surface.tileCells)", r.polygons);
            continue;
        }
        stats_.polygons += static_cast<std::size_t>(r.polygons);
        stats_.dataBytes += r.data.size();
        ++stats_.tilesBuilt;
        tileData_.push_back(std::move(r.data));
    }
    std::sort(tileMs.begin(), tileMs.end());
    if (!tileMs.empty()) {
        stats_.tileMedianMs = tileMs[tileMs.size() / 2];
        stats_.tileP95Ms = tileMs[static_cast<std::size_t>(static_cast<double>(tileMs.size()) * 0.95)];
        stats_.tileMaxMs = tileMs.back();
    }
    stats_.buildMs = msSince(b0);
    // The header the cache needs: where the mesh starts and how big a tile is.
    cacheOrigin_ = bmin;
    cacheTileWorld_ = tileWorld;
    if (useCache) {
        saveCache(file);
    }
    return true;
}

void NavMesh::saveCache(const std::filesystem::path& file) const {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    const std::filesystem::path tmp = file.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary);
        if (!out) {
            return;
        }
        const auto put = [&](const void* p, std::size_t n) { out.write(static_cast<const char*>(p), static_cast<std::streamsize>(n)); };
        put(&kCacheMagic, 4);
        put(&kCacheVersion, 4);
        put(&stats_.key, 8);
        put(&cacheOrigin_, sizeof cacheOrigin_);
        put(&cacheTileWorld_, 4);
        const std::uint64_t meta[] = {stats_.triangles, static_cast<std::uint64_t>(stats_.tilesX),
                                      static_cast<std::uint64_t>(stats_.tilesZ), tileData_.size()};
        put(meta, sizeof meta);
        for (const auto& t : tileData_) {
            const std::uint64_t n = t.size();
            put(&n, 8);
            put(t.data(), t.size());
        }
    }
    std::filesystem::rename(tmp, file, ec); // atomic: a reader never sees half a file
}

bool NavMesh::loadCache(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return false;
    }
    const auto get = [&](void* p, std::size_t n) { return static_cast<bool>(in.read(static_cast<char*>(p), static_cast<std::streamsize>(n))); };
    std::uint32_t magic = 0, version = 0;
    std::uint64_t key = 0;
    if (!get(&magic, 4) || !get(&version, 4) || !get(&key, 8) || magic != kCacheMagic || version != kCacheVersion ||
        key != stats_.key) {
        return false;
    }
    glm::vec3 origin;
    float tileWorld = 0.0f;
    std::uint64_t meta[4] = {};
    if (!get(&origin, sizeof origin) || !get(&tileWorld, 4) || !get(meta, sizeof meta)) {
        return false;
    }
    stats_.tilesX = static_cast<int>(meta[1]);
    stats_.tilesZ = static_cast<int>(meta[2]);
    if (!initDetour(origin, tileWorld, std::max<int>(1, static_cast<int>(meta[3])))) {
        return false;
    }
    cacheOrigin_ = origin;
    cacheTileWorld_ = tileWorld;
    for (std::uint64_t i = 0; i < meta[3]; ++i) {
        std::uint64_t n = 0;
        if (!get(&n, 8) || n == 0 || n > (std::uint64_t{1} << 30)) {
            return false;
        }
        auto* data = static_cast<unsigned char*>(dtAlloc(static_cast<std::size_t>(n), DT_ALLOC_PERM));
        if (!get(data, static_cast<std::size_t>(n)) ||
            dtStatusFailed(mesh_->addTile(data, static_cast<int>(n), DT_TILE_FREE_DATA, 0, nullptr))) {
            dtFree(data);
            return false;
        }
        const auto* header = reinterpret_cast<const dtMeshHeader*>(data);
        stats_.polygons += static_cast<std::size_t>(header->polyCount);
        stats_.dataBytes += static_cast<std::size_t>(n);
        ++stats_.tilesBuilt;
        tileData_.emplace_back(data, data + n);
    }
    return true;
}

bool NavMesh::readSignature(std::uint64_t signature, std::uint64_t& key) {
    std::ifstream in(cacheDirectory() / fmt::format("{:016x}.signature", signature));
    std::string text;
    if (!(in >> text) || text.size() != 16) {
        return false;
    }
    key = std::stoull(text, nullptr, 16);
    return true;
}

void NavMesh::writeSignature(std::uint64_t signature, std::uint64_t key) {
    std::error_code ec;
    std::filesystem::create_directories(cacheDirectory(), ec);
    const std::filesystem::path file = cacheDirectory() / fmt::format("{:016x}.signature", signature);
    const std::filesystem::path tmp = file.string() + ".tmp";
    {
        std::ofstream out(tmp);
        out << fmt::format("{:016x}\n", key);
    }
    std::filesystem::rename(tmp, file, ec);
}

bool NavMesh::loadByKey(std::uint64_t key, const NavMeshSettings& settings) {
    settings_ = settings;
    stats_ = {};
    tileData_.clear();
    stats_.key = key;
    const std::filesystem::path file = cacheDirectory() / fmt::format("{:016x}.navmesh", key);
    stats_.cacheFile = file.string();
    if (!std::filesystem::exists(file)) {
        return false;
    }
    const auto c0 = std::chrono::steady_clock::now();
    if (!loadCache(file)) {
        return false;
    }
    stats_.cacheLoadMs = msSince(c0);
    stats_.fromCache = true;
    return true;
}

bool NavMesh::nearest(glm::vec3 p, float reach, float climb, glm::vec3& out) const {
    if (query_ == nullptr) {
        return false;
    }
    dtQueryFilter filter;
    const float ext[3] = {reach, climb, reach};
    dtPolyRef ref = 0;
    float pt[3];
    if (dtStatusFailed(query_->findNearestPoly(&p.x, ext, &filter, &ref, pt)) || ref == 0) {
        return false;
    }
    out = glm::vec3(pt[0], pt[1], pt[2]);
    return true;
}

NavMesh::Path3 NavMesh::findPath(glm::vec3 from, glm::vec3 to, float tolerance) const {
    Path3 out;
    if (query_ == nullptr) {
        return out;
    }
    dtQueryFilter filter;
    const float ext[3] = {2.0f, 4.0f, 2.0f};
    dtPolyRef startRef = 0, endRef = 0;
    float start[3], end[3];
    if (dtStatusFailed(query_->findNearestPoly(&from.x, ext, &filter, &startRef, start)) || startRef == 0) {
        out.status = NavStatus::NoStart;
        return out;
    }
    const float goalExt[3] = {std::max(2.0f, tolerance), 4.0f, std::max(2.0f, tolerance)};
    if (dtStatusFailed(query_->findNearestPoly(&to.x, goalExt, &filter, &endRef, end)) || endRef == 0) {
        out.status = NavStatus::NoGoal;
        return out;
    }
    constexpr int kMaxPolys = 2048;
    std::vector<dtPolyRef> polys(kMaxPolys);
    int npolys = 0;
    const dtStatus st = query_->findPath(startRef, endRef, start, end, &filter, polys.data(), &npolys, kMaxPolys);
    if (dtStatusFailed(st) || npolys == 0) {
        out.status = NavStatus::Unreachable;
        return out;
    }
    float last[3] = {end[0], end[1], end[2]};
    if (polys[static_cast<std::size_t>(npolys - 1)] != endRef) {
        // A partial corridor: it ends at the reachable point nearest the goal. Within tolerance it arrives.
        bool overPoly = false;
        query_->closestPointOnPoly(polys[static_cast<std::size_t>(npolys - 1)], end, last, &overPoly);
        if (glm::length(glm::vec3(last[0], last[1], last[2]) - glm::vec3(end[0], end[1], end[2])) > tolerance) {
            out.status = (st & DT_OUT_OF_NODES) != 0 ? NavStatus::Exhausted : NavStatus::Unreachable;
            return out;
        }
    }
    constexpr int kMaxStraight = 256;
    std::vector<float> straight(kMaxStraight * 3);
    int nstraight = 0;
    query_->findStraightPath(start, last, polys.data(), npolys, straight.data(), nullptr, nullptr, &nstraight, kMaxStraight, 0);
    glm::vec3 prev(start[0], start[1], start[2]);
    for (int i = 1; i < nstraight; ++i) {
        const glm::vec3 q(straight[static_cast<std::size_t>(i * 3)], straight[static_cast<std::size_t>(i * 3 + 1)],
                          straight[static_cast<std::size_t>(i * 3 + 2)]);
        out.length += glm::length(q - prev);
        out.points.push_back(q);
        prev = q;
    }
    out.status = out.points.empty() ? NavStatus::AlreadyThere : NavStatus::Ok;
    return out;
}

void NavMesh::edges(std::vector<glm::vec3>& points, std::vector<std::uint8_t>& boundary) const {
    if (mesh_ == nullptr) {
        return;
    }
    const dtNavMesh& m = *mesh_;
    for (int i = 0; i < m.getMaxTiles(); ++i) {
        const dtMeshTile* tile = m.getTile(i);
        if (tile == nullptr || tile->header == nullptr) {
            continue;
        }
        for (int p = 0; p < tile->header->polyCount; ++p) {
            const dtPoly& poly = tile->polys[p];
            if (poly.getType() != DT_POLYTYPE_GROUND) {
                continue;
            }
            for (int j = 0; j < poly.vertCount; ++j) {
                const float* a = &tile->verts[poly.verts[j] * 3];
                const float* b = &tile->verts[poly.verts[(j + 1) % poly.vertCount] * 3];
                points.emplace_back(a[0], a[1], a[2]);
                points.emplace_back(b[0], b[1], b[2]);
                boundary.push_back(poly.neis[j] == 0 ? 1 : 0);
            }
        }
    }
}

// ---- the INavSurface face --------------------------------------------------------------------------

NavPath NavMeshSurface::findPath(glm::vec2 from, glm::vec2 to, float tolerance, float fromY, float toY) const {
    NavPath out;
    if (!valid()) {
        return out;
    }
    float y0 = fromY < 1e5f ? fromY : layerHint_, y1 = toY < 1e5f ? toY : layerHint_;
    (void)ground(from, y0); // a point off the mesh keeps the hint; findPath then answers NoStart/NoGoal
    (void)ground(to, y1);
    const NavMesh::Path3 p = mesh_->findPath(glm::vec3(from.x, y0, from.y), glm::vec3(to.x, y1, to.y), tolerance);
    out.status = p.status;
    out.length = p.length;
    for (const glm::vec3& q : p.points) {
        out.points.emplace_back(q.x, q.z);
    }
    out.goal = out.points.empty() ? from : out.points.back();
    return out;
}

bool NavMeshSurface::ground(glm::vec2 p, float& y) const {
    if (!valid()) {
        return false;
    }
    const float hint = y > 1e5f ? 0.0f : y;
    const float climb = y > 1e5f ? 1e4f : 3.0f;
    glm::vec3 at;
    if (!mesh_->nearest(glm::vec3(p.x, hint, p.y), 0.75f, climb, at)) {
        return false;
    }
    y = at.y;
    return true;
}

void NavMeshSurface::staticObstacles(glm::vec2 p, float range, std::vector<NavDisc>& discs,
                                     std::vector<NavSegment>& segments, float layerY) const {
    (void)discs;
    const float hint = layerY < 1e5f ? layerY : layerHint_;
    if (!valid()) {
        return;
    }
    const dtNavMeshQuery* q = mesh_->query();
    dtQueryFilter filter;
    const float c[3] = {p.x, hint > 1e5f ? 0.0f : hint, p.y};
    const float ext[3] = {range, hint > 1e5f ? 1e4f : 3.0f, range};
    constexpr int kMax = 64;
    dtPolyRef polys[kMax];
    int n = 0;
    if (dtStatusFailed(q->queryPolygons(c, ext, &filter, polys, &n, kMax))) {
        return;
    }
    std::sort(polys, polys + n); // a fixed order
    float seg[6 * 32];
    dtPolyRef refs[32];
    for (int i = 0; i < n; ++i) {
        int ns = 0;
        if (dtStatusFailed(q->getPolyWallSegments(polys[i], &filter, seg, refs, &ns, 32))) {
            continue;
        }
        for (int k = 0; k < ns; ++k) {
            if (refs[k] != 0) {
                continue; // a portal to a neighbour, not a wall
            }
            segments.push_back(NavSegment{glm::vec2(seg[k * 6], seg[k * 6 + 2]), glm::vec2(seg[k * 6 + 3], seg[k * 6 + 5])});
        }
    }
}

bool NavMeshSurface::lineClear(glm::vec2 a, glm::vec2 b, float radius, float layerY) const {
    (void)radius; // the mesh is already eroded by the agent radius it was built for
    if (!valid()) {
        return false;
    }
    float y = layerY < 1e5f ? layerY : layerHint_;
    if (!ground(a, y)) {
        return false;
    }
    const dtNavMeshQuery* q = mesh_->query();
    dtQueryFilter filter;
    const float s[3] = {a.x, y, a.y};
    const float ext[3] = {0.5f, 2.0f, 0.5f};
    dtPolyRef ref = 0;
    float pt[3];
    if (dtStatusFailed(q->findNearestPoly(s, ext, &filter, &ref, pt)) || ref == 0) {
        return false;
    }
    const float e[3] = {b.x, y, b.y};
    float t = 0.0f, normal[3];
    dtPolyRef path[64];
    int np = 0;
    if (dtStatusFailed(q->raycast(ref, pt, e, &filter, &t, normal, path, &np, 64))) {
        return false;
    }
    return t >= 1.0f;
}

} // namespace avgen::nav
