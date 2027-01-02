// ADR-2219: the cluster light cap is 64, and a froxel over it keeps its highest-ranked lights.
//
// Before, a froxel's list was filled in light-buffer order and stopped at 32, so the light a crowded
// froxel lost was whichever came last in the scene file -- in Neon Dreams that is the town's key
// lights (buffer positions 80-212), and in the Lighting Lab's crowded-froxel fixture the brightest
// light in the scene. These cases hold the rule itself (`selectClusterLights`), the CPU reference
// that the GPU pass is compared against (`assignClusters`), the three things the rule must not
// change, and the four copies of the cap that must agree.

#include "rendering/light_data.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace avgen;

namespace {

namespace fs = std::filesystem;

// AVGEN_SOURCE_DIR comes from `avgen_core`, which the CPU suite links (see test_wind_one_description).
std::string readShader(const char* name) {
    std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / "shaders" / name);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// The value of `const NAME: u32 = Nu;` in a shader, or -1.
long shaderConstant(const std::string& source, const std::string& name) {
    const std::regex pattern("const " + name + R"(: u32 = ([0-9]+)u;)");
    std::smatch m;
    return std::regex_search(source, m, pattern) ? std::stol(m[1].str()) : -1;
}

// The pre-ADR-2219 pass: index order, stop at the cap. The reference for "a froxel at or under the
// cap writes exactly what it always wrote".
std::vector<std::vector<std::uint32_t>> indexOrderLists(const rendering::ClusterGrid& grid,
                                                        const std::vector<glm::vec3>& positions,
                                                        const std::vector<float>& radii, std::uint32_t cap) {
    std::vector<std::vector<std::uint32_t>> out(grid.count());
    for (std::uint32_t k = 0; k < grid.z; ++k) {
        for (std::uint32_t j = 0; j < grid.y; ++j) {
            for (std::uint32_t i = 0; i < grid.x; ++i) {
                auto& list = out[grid.indexOf(i, j, k)];
                for (std::uint32_t l = 0; l < positions.size() && list.size() < cap; ++l) {
                    if (radii[l] > 0.0f && rendering::clusterTouchesSphere(grid, i, j, k, positions[l], radii[l])) {
                        list.push_back(l);
                    }
                }
            }
        }
    }
    return out;
}

rendering::ClusterGrid smallGrid() {
    rendering::ClusterGrid grid;
    grid.x = 8;
    grid.y = 4;
    grid.z = 6;
    grid.zNear = 0.5f;
    grid.zFar = 120.0f;
    grid.tanHalfFovY = std::tan(0.45f);
    grid.aspect = 16.0f / 9.0f;
    return grid;
}

} // namespace

TEST_CASE("the cluster cap is one number in the engine and in all three shaders that read the lists",
          "[lighting][clusters][adr2219]") {
    // shaders/clusters.wgsl writes the lists, shaders/shadows.wgsl (lighting and volumetric inject)
    // and shaders/volume.wgsl (the fog march) read them with the cap as their stride. A stride that
    // disagrees with the writer reads another froxel's lights.
    CHECK(rendering::kMaxLightsPerCluster == 64);
    CHECK(shaderConstant(readShader("clusters.wgsl"), "MAX_PER_CLUSTER") == rendering::kMaxLightsPerCluster);
    CHECK(shaderConstant(readShader("shadows.wgsl"), "MAX_LIGHTS_PER_CLUSTER") == rendering::kMaxLightsPerCluster);
    CHECK(shaderConstant(readShader("volume.wgsl"), "VOLUME_MAX_PER_CLUSTER") == rendering::kMaxLightsPerCluster);
    // And the rank floor the pass divides by is the engine's.
    const std::string clusters = readShader("clusters.wgsl");
    CHECK(clusters.find("const RANK_FLOOR: f32 = 0.01;") != std::string::npos);
    CHECK(rendering::kClusterRankFloor == 0.01f);
}

TEST_CASE("a froxel over the cap keeps its best-ranked lights, ties to the lower index, in index order",
          "[lighting][clusters][adr2219]") {
    using Candidates = std::vector<std::pair<std::uint32_t, float>>;

    // At or under the cap: every candidate, in the order given. This is the byte-identity guarantee.
    const Candidates few = {{2, 0.5f}, {5, 9.0f}, {7, 1.0f}};
    CHECK(rendering::selectClusterLights(few, 3) == std::vector<std::uint32_t>{2, 5, 7});
    CHECK(rendering::selectClusterLights(few, 64) == std::vector<std::uint32_t>{2, 5, 7});

    // Over it: the best scores survive whatever their index, and come back ascending.
    const Candidates many = {{0, 1.0f}, {1, 5.0f}, {2, 2.0f}, {3, 9.0f}, {4, 0.1f}};
    CHECK(rendering::selectClusterLights(many, 2) == std::vector<std::uint32_t>{1, 3});
    CHECK(rendering::selectClusterLights(many, 3) == std::vector<std::uint32_t>{1, 2, 3});

    // Equal scores: the lower index wins, so equal lights keep the old buffer-order behaviour.
    const Candidates ties = {{0, 1.0f}, {1, 1.0f}, {2, 1.0f}, {3, 4.0f}, {4, 1.0f}};
    CHECK(rendering::selectClusterLights(ties, 3) == std::vector<std::uint32_t>{0, 1, 3});

    // Deterministic: the same candidates select the same lights, however often asked.
    for (int repeat = 0; repeat < 3; ++repeat) {
        CHECK(rendering::selectClusterLights(many, 2) == std::vector<std::uint32_t>{1, 3});
    }
}

TEST_CASE("the brightest light, last in the buffer, survives every froxel the crowd fills",
          "[lighting][clusters][adr2219]") {
    // The crowded-froxel fixture's failure in miniature: a rack of 80 dim lights packed into one
    // ball, and the scene's key light last in the buffer, above them. Under buffer order the key is
    // what every crowded froxel loses; ranked, it is what every froxel keeps.
    const rendering::ClusterGrid grid = smallGrid();
    std::vector<glm::vec3> positions;
    std::vector<float> radii;
    std::vector<float> peaks;
    for (int n = 0; n < 80; ++n) {
        const auto f = static_cast<float>(n);
        positions.emplace_back(std::sin(f * 2.4f) * 1.5f, std::cos(f * 1.7f) * 1.5f, -12.0f + std::sin(f) * 1.5f);
        radii.push_back(6.0f);
        peaks.push_back(2.0f);
    }
    positions.emplace_back(0.0f, 3.0f, -12.0f);
    radii.push_back(30.0f);
    peaks.push_back(900.0f);
    const std::uint32_t key = 80;

    const auto ranked = rendering::assignClusters(grid, positions, radii, peaks);
    const auto old = indexOrderLists(grid, positions, radii, 32);
    const auto occupancy = rendering::clusterOccupancy(grid, positions, radii);
    REQUIRE(occupancy.max > rendering::kMaxLightsPerCluster); // the cap really bites

    std::uint32_t keyTouched = 0;
    std::uint32_t keyKept = 0;
    std::uint32_t keyLostBefore = 0;
    for (std::uint32_t c = 0; c < grid.count(); ++c) {
        const auto& list = ranked[c];
        CHECK(list.size() <= rendering::kMaxLightsPerCluster);
        CHECK(std::is_sorted(list.begin(), list.end()));
        std::uint32_t i = c % grid.x;
        std::uint32_t j = (c / grid.x) % grid.y;
        std::uint32_t k = c / (grid.x * grid.y);
        if (rendering::clusterTouchesSphere(grid, i, j, k, positions[key], radii[key])) {
            ++keyTouched;
            keyKept += std::find(list.begin(), list.end(), key) != list.end() ? 1u : 0u;
            keyLostBefore += std::find(old[c].begin(), old[c].end(), key) == old[c].end() ? 1u : 0u;
        }
    }
    INFO("key touches " << keyTouched << " froxels; buffer order at 32 lost it in " << keyLostBefore);
    CHECK(keyTouched > 0);
    CHECK(keyLostBefore > 0);        // the failure was real
    CHECK(keyKept == keyTouched);    // and is gone

    // The per-light report reads the same selection.
    const auto report = rendering::lightAssignments(grid, positions, radii, rendering::kMaxLightsPerCluster, peaks);
    CHECK(report[key].crowdedOut == 0);
    CHECK(report[key].admitted == keyTouched);
}

TEST_CASE("a grid no froxel of which reaches the cap is built exactly as before",
          "[lighting][clusters][adr2219]") {
    // The condition the md5 regression set depends on: where the cap is not exceeded, ranking
    // changes nothing -- same lights, same order -- whatever the peaks say.
    const rendering::ClusterGrid grid = smallGrid();
    std::vector<glm::vec3> positions;
    std::vector<float> radii;
    std::vector<float> peaks;
    for (int n = 0; n < 30; ++n) {
        const auto f = static_cast<float>(n);
        positions.emplace_back(std::sin(f) * 20.0f, std::cos(f * 0.7f) * 8.0f, -5.0f - f * 3.0f);
        radii.push_back(10.0f + f);
        peaks.push_back(1.0f + 97.0f * std::fmod(f * 0.37f, 1.0f)); // anything at all
    }
    REQUIRE(rendering::clusterOccupancy(grid, positions, radii).overflowed == 0);
    CHECK(rendering::assignClusters(grid, positions, radii, peaks) ==
          indexOrderLists(grid, positions, radii, rendering::kMaxLightsPerCluster));
    // And with no peaks at all (every light weighing 1), the same.
    CHECK(rendering::assignClusters(grid, positions, radii) ==
          indexOrderLists(grid, positions, radii, rendering::kMaxLightsPerCluster));
}

TEST_CASE("a light's peak is the shader's brightest channel times the emitter area",
          "[lighting][clusters][adr2219]") {
    scene::PunctualLight point;
    point.type = scene::PunctualLight::Type::Point;
    point.color = glm::vec3(1.0f, 0.5f, 0.25f);
    point.intensity = 10.0f;
    const float peak = rendering::lightPeak(point);
    CHECK(peak > 0.0f);
    // Linear in intensity, as the shader's radiance is.
    scene::PunctualLight doubled = point;
    doubled.intensity = 20.0f;
    CHECK(std::abs(rendering::lightPeak(doubled) - 2.0f * peak) <= 1e-5f * peak);

    scene::PunctualLight sun;
    sun.type = scene::PunctualLight::Type::Directional;
    sun.intensity = 10.0f;
    CHECK(rendering::lightPeak(sun) == 0.0f);

    scene::PunctualLight broken = point;
    broken.intensity = std::nanf("");
    CHECK(rendering::lightPeak(broken) == 0.0f);
}

TEST_CASE("the crowded-froxel fixture is exactly what its build.py writes, key light last",
          "[lighting][clusters][adr2219][lab]") {
    const fs::path dir = fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "labs" / "lighting" / "crowded";
    const std::string cmd = "python3 \"" + (dir / "build.py").string() + "\" --check >/dev/null 2>&1";
    CHECK(std::system(cmd.c_str()) == 0);
    // The fixture's point is the key spot being last in the buffer: a reordering that put it first
    // would make the lab pass under the old buffer-order rule too.
    const std::string scene = [&] {
        std::ifstream in(dir / "crowded-froxels.scene.json");
        std::stringstream b;
        b << in.rdbuf();
        return b.str();
    }();
    const auto key = scene.find("\"name\": \"key\"");
    REQUIRE(key != std::string::npos);
    CHECK(scene.find("\"name\": \"lantern-", key) == std::string::npos);
    CHECK(scene.find("\"name\": \"stall-", key) == std::string::npos);
}

TEST_CASE("rank order writes the same lights best first, so a first-N budget keeps the brightest",
          "[lighting][clusters][adr2515]") {
    using Candidates = std::vector<std::pair<std::uint32_t, float>>;
    using rendering::ClusterOrder;

    // Under the cap: every candidate, best first (score descending, the lower index on a tie). Index order is
    // unchanged and is still the default.
    const Candidates few = {{2, 0.5f}, {5, 9.0f}, {7, 1.0f}, {9, 1.0f}};
    CHECK(rendering::selectClusterLights(few, 64, ClusterOrder::Rank) == std::vector<std::uint32_t>{5, 7, 9, 2});
    CHECK(rendering::selectClusterLights(few, 64) == std::vector<std::uint32_t>{2, 5, 7, 9});
    CHECK(rendering::selectClusterLights(few, 64, ClusterOrder::Index) == rendering::selectClusterLights(few, 64));

    // Over it: the same survivors as index order (ADR-2219's set), written best first.
    const Candidates many = {{0, 1.0f}, {1, 5.0f}, {2, 2.0f}, {3, 9.0f}, {4, 0.1f}};
    CHECK(rendering::selectClusterLights(many, 3, ClusterOrder::Rank) == std::vector<std::uint32_t>{3, 1, 2});
    auto set = rendering::selectClusterLights(many, 3, ClusterOrder::Rank);
    std::sort(set.begin(), set.end());
    CHECK(set == rendering::selectClusterLights(many, 3));

    // The first N of a rank-ordered list are the N best, which is what the ReducedLights tier's budget reads.
    const auto firstTwo = rendering::selectClusterLights(many, 64, ClusterOrder::Rank);
    CHECK(std::vector<std::uint32_t>(firstTwo.begin(), firstTwo.begin() + 2) == std::vector<std::uint32_t>{3, 1});

    // A whole grid: each froxel holds the index-order set, permuted best first; with the cap biting and without.
    const rendering::ClusterGrid grid = smallGrid();
    std::vector<glm::vec3> positions;
    std::vector<float> radii;
    std::vector<float> peaks;
    for (int n = 0; n < 90; ++n) {
        const auto f = static_cast<float>(n);
        positions.emplace_back(std::sin(f * 2.4f) * 6.0f, std::cos(f * 1.7f) * 3.0f, -10.0f - std::fmod(f * 0.61f, 1.0f) * 20.0f);
        radii.push_back(8.0f + std::fmod(f * 0.37f, 1.0f) * 10.0f);
        peaks.push_back(1.0f + 97.0f * std::fmod(f * 0.53f, 1.0f));
    }
    REQUIRE(rendering::clusterOccupancy(grid, positions, radii).overflowed > 0);
    const auto byIndex = rendering::assignClusters(grid, positions, radii, peaks);
    const auto byRank = rendering::assignClusters(grid, positions, radii, peaks, ClusterOrder::Rank);
    REQUIRE(byRank.size() == byIndex.size());
    std::size_t reordered = 0;
    for (std::size_t c = 0; c < byRank.size(); ++c) {
        auto sorted = byRank[c];
        std::sort(sorted.begin(), sorted.end());
        CHECK(sorted == byIndex[c]);
        reordered += byRank[c] != byIndex[c] ? 1u : 0u;
    }
    CHECK(reordered > 0);
}
