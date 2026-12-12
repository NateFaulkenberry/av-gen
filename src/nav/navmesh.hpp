#pragma once

// ADR-2221 (115): the navigation mesh for authored, multi-level geometry -- Recast builds it, Detour
// answers it. The second `INavSurface` backend (ADR-2220); heightfield worlds keep `NavGrid`.
//
// **Input.** A world-space triangle soup. `gatherNavGeometry` takes it from the path tracer's CPU
// snapshot of the flattened scene (`pathtrace::buildSnapshot`, read-only), which is the one place the
// engine already turns entities and instanced procedurals into world triangles -- a second extractor
// would be a second description of the same scene. Skinned (deforming) meshes are left out: a crowd
// does not walk on its own members.
//
// **Build.** Tiled (`tileCells` x `tileCells` cells), so it is bounded per tile and parallel, and the
// tiles are independent, so any thread count gives the same tiles. Watershed regions, contours, convex
// polygons, the detail mesh, Detour tile data. 32-bit polygon references; the tile bits are sized to the
// tiles actually built (ADR-2221: DT_POLYREF64 is misaligned under UBSan).
//
// **Cache.** Keyed by a hash of the geometry and the settings; a hit loads the tiles from disk and
// builds nothing. `AVGEN_NAV_CACHE` overrides the directory (default `~/Library/Caches/avgen/navmesh`).
//
// **Determinism.** The build is a pure function of (geometry, settings); Detour's queries are pure
// functions of (mesh, request). Same binary, same answers (ADR-091 / ADR-2225's rule).
#include "nav/nav_surface.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

class dtNavMesh;
class dtNavMeshQuery;

namespace avgen::scene {
struct Scene;
}

namespace avgen::nav {

struct NavGeometry {
    std::vector<glm::vec3> vertices;     // world space
    std::vector<std::uint32_t> indices;  // three per triangle
    [[nodiscard]] std::size_t triangles() const { return indices.size() / 3; }
    [[nodiscard]] std::uint64_t hash() const;
};

// The flattened scene's static triangles (meshes and instanced procedurals; no skinned meshes), within
// `bounds` (XZ half-size about the origin; 0 = everything).
[[nodiscard]] NavGeometry gatherNavGeometry(const scene::Scene& scene, float boundsHalfSize = 0.0f);

struct NavMeshSettings {
    float cellSize = 0.3f;      // XZ voxel, metres
    float cellHeight = 0.2f;    // Y voxel
    float agentHeight = 2.0f;
    float agentRadius = 0.45f;
    float agentClimb = 0.5f;    // a step
    float maxSlopeDegrees = 45.0f;
    int tileCells = 128;        // a tile's side in cells
    float maxEdgeLength = 12.0f;
    float maxSimplificationError = 1.3f;
    float minRegionArea = 8.0f;  // cells^2: regions smaller are dropped (sills, sign tops)
    float mergeRegionArea = 20.0f;
    float detailSampleDistance = 6.0f;
    float detailSampleMaxError = 1.0f;
    int threads = 8; // not in the hash: any thread count builds the same mesh
    // Every field above but `threads`, the builder and Recast versions and the engine build revision.
    [[nodiscard]] std::uint64_t hash() const;
};

struct NavMeshStats {
    std::size_t triangles = 0;
    int tilesX = 0, tilesZ = 0;
    std::size_t tilesBuilt = 0;   // non-empty tiles with polygons
    std::size_t polygons = 0;
    std::size_t dataBytes = 0;    // Detour tile data
    double gatherMs = 0.0;        // geometry from the scene (the caller's, when it passes the time in)
    double buildMs = 0.0;         // wall clock of the tile build (0 on a cache hit)
    double tileCpuMs = 0.0;       // summed thread CPU over tiles
    double tileMedianMs = 0.0, tileP95Ms = 0.0, tileMaxMs = 0.0;
    double cacheLoadMs = 0.0;     // wall clock of a cache hit (0 on a build)
    double hashMs = 0.0;
    bool fromCache = false;
    std::uint64_t key = 0;
    std::string cacheFile;
};

// A built navigation mesh and its query object. Move-only; frees Detour's memory on destruction.
class NavMesh {
public:
    NavMesh();
    ~NavMesh();
    NavMesh(const NavMesh&) = delete;
    NavMesh& operator=(const NavMesh&) = delete;

    // Builds (or loads from the cache) from `geometry`. False only when Detour could not be initialised;
    // an empty mesh (no walkable ground) is a valid result with 0 polygons.
    bool build(const NavGeometry& geometry, const NavMeshSettings& settings, bool useCache = true);

    [[nodiscard]] bool valid() const { return mesh_ != nullptr && query_ != nullptr && stats_.polygons > 0; }
    [[nodiscard]] const NavMeshStats& stats() const { return stats_; }
    [[nodiscard]] const NavMeshSettings& settings() const { return settings_; }
    [[nodiscard]] const dtNavMesh* detour() const { return mesh_; }
    [[nodiscard]] const dtNavMeshQuery* query() const { return query_; }

    // A path between two 3-D points (the height chooses the layer). Straight-pulled corners after `from`.
    struct Path3 {
        NavStatus status = NavStatus::NoSurface;
        std::vector<glm::vec3> points;
        float length = 0.0f;
    };
    [[nodiscard]] Path3 findPath(glm::vec3 from, glm::vec3 to, float tolerance) const;
    // The surface nearest `p` within `reach` metres (XZ) and `climb` metres (Y); false when none.
    [[nodiscard]] bool nearest(glm::vec3 p, float reach, float climb, glm::vec3& out) const;
    // Every polygon edge as a world segment, boundary edges flagged, for the debug layer.
    void edges(std::vector<glm::vec3>& points, std::vector<std::uint8_t>& boundary) const;

    static std::filesystem::path cacheDirectory();

    // ADR-2221: the cheap path to a cached mesh. A caller that can name its geometry without gathering it
    // (the composition: a hash of its nodes and loaded mesh data) records which geometry key that
    // signature produced; next time it loads the mesh by that key and never gathers. A sidecar file per
    // signature, beside the meshes.
    [[nodiscard]] static bool readSignature(std::uint64_t signature, std::uint64_t& key);
    static void writeSignature(std::uint64_t signature, std::uint64_t key);
    // Loads the cached mesh whose key is `key`; false when there is none (the caller then gathers and builds).
    bool loadByKey(std::uint64_t key, const NavMeshSettings& settings);

private:
    bool initDetour(const glm::vec3& origin, float tileWorld, int maxTiles);
    bool loadCache(const std::filesystem::path& file);
    void saveCache(const std::filesystem::path& file) const;

    NavMeshSettings settings_;
    NavMeshStats stats_;
    dtNavMesh* mesh_ = nullptr;
    dtNavMeshQuery* query_ = nullptr;
    std::vector<std::vector<unsigned char>> tileData_; // what was added, kept for the cache writer
    glm::vec3 cacheOrigin_{0.0f};
    float cacheTileWorld_ = 0.0f;
};

// `NavMesh` as an `INavSurface`. A 2-D question is asked at the layer nearest `layerHint` (the agent's
// own height, kept by the caller); `ground` reads its `y` argument as that hint.
class NavMeshSurface final : public INavSurface {
public:
    explicit NavMeshSurface(std::shared_ptr<const NavMesh> mesh) : mesh_(std::move(mesh)) {}
    [[nodiscard]] NavBackend backend() const override { return NavBackend::NavMesh; }
    [[nodiscard]] bool valid() const override { return mesh_ != nullptr && mesh_->valid(); }
    [[nodiscard]] NavPath findPath(glm::vec2 from, glm::vec2 to, float tolerance, float fromY = kNoLayer, float toY = kNoLayer) const override;
    [[nodiscard]] bool ground(glm::vec2 p, float& y) const override;
    void staticObstacles(glm::vec2 p, float range, std::vector<NavDisc>& discs,
                         std::vector<NavSegment>& segments, float layerY = kNoLayer) const override;
    [[nodiscard]] bool lineClear(glm::vec2 a, glm::vec2 b, float radius, float layerY = kNoLayer) const override;
    [[nodiscard]] std::uint64_t contentKey() const override { return mesh_ != nullptr ? mesh_->stats().key : 0; }
    void setLayerHint(float y) { layerHint_ = y; }
    [[nodiscard]] const NavMesh& mesh() const { return *mesh_; }

private:
    std::shared_ptr<const NavMesh> mesh_;
    float layerHint_ = 1e6f; // no hint: the highest surface
};

} // namespace avgen::nav
