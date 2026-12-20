// Imported trees in the wind, on the GPU: what the composition decides reaches the pixels.
//
//   * a model node with `motion` deforms over time, and stands still with the wind off (the control);
//   * a scatter of the model deforms, and two copies apart are out of step;
//
// With AVGEN_EFFECT_DUMP set, the frames compared are written there as PNGs for a person to look at.

#include "assets/asset_registry.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/composition.hpp"
#include "support/temp_dir.hpp"
#include "support/tree_wind_fixture.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kW = 480;
constexpr std::uint32_t kH = 320;

std::unique_ptr<gpu::Context> makeContext() {
    static bool logInit = false;
    if (!logInit) {
        log::init(log::Level::Warn);
        logInit = true;
    }
    auto ctx = gpu::Context::create(gpu::ContextDesc{});
    if (!ctx) {
        SKIP("no GPU adapter available: " << ctx.error().message);
    }
    return std::move(*ctx);
}

std::size_t differingPixels(const gpu::Image8& a, const gpu::Image8& b) {
    REQUIRE(a.rgba.size() == b.rgba.size());
    std::size_t differ = 0;
    for (std::size_t i = 0; i + 3 < a.rgba.size(); i += 4) {
        if (a.rgba[i] != b.rgba[i] || a.rgba[i + 1] != b.rgba[i + 1] || a.rgba[i + 2] != b.rgba[i + 2]) {
            ++differ;
        }
    }
    return differ;
}

// Pixels that differ inside the column range [x0, x1) and row range [y0, y1).
std::size_t differingIn(const gpu::Image8& a, const gpu::Image8& b, std::uint32_t x0, std::uint32_t x1,
                        std::uint32_t y0, std::uint32_t y1) {
    std::size_t differ = 0;
    for (std::uint32_t y = y0; y < y1; ++y) {
        for (std::uint32_t x = x0; x < x1; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * kW + x) * 4;
            if (a.rgba[i] != b.rgba[i] || a.rgba[i + 1] != b.rgba[i + 1] || a.rgba[i + 2] != b.rgba[i + 2]) {
                ++differ;
            }
        }
    }
    return differ;
}

// The horizontal centroid of the leaf-green pixels in columns [x0, x1): where that tree's foliage is.
double leafCentroid(const gpu::Image8& img, std::uint32_t x0, std::uint32_t x1) {
    double sum = 0.0;
    double n = 0.0;
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = x0; x < x1; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * kW + x) * 4;
            const int r = img.rgba[i];
            const int g = img.rgba[i + 1];
            const int b = img.rgba[i + 2];
            if (g > 40 && g > r + 20 && g > b + 20) {
                sum += x;
                n += 1.0;
            }
        }
    }
    return n > 0.0 ? sum / n : -1.0;
}

void dump(const std::string& name, const gpu::Image8& img) {
    const char* dir = std::getenv("AVGEN_EFFECT_DUMP");
    if (dir == nullptr || *dir == '\0') {
        return;
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    static_cast<void>(assets::writePng(fs::path(dir) / ("tree-wind-" + name + ".png"), kW, kH, img.rgba));
}

// A tree (or a grove) seen side on, against black, in a fresh breeze blowing along +X. Nothing else moves with time:
// no sky, no orbit.
struct Stage {
    fs::path path;
    assets::AssetRegistry registry{testsupport::processTempDir()};
    std::unique_ptr<scene::Composition> comp;
    params::ParameterSet params;
    params::Modulator modulator;

    Stage(const std::string& name, const std::string& nodes, float cameraX = 0.0f, float distance = 13.0f) {
        const std::string text = R"({
          "format": "avgen-scene", "version": 1, "name": ")" + name + R"(",
          "camera": { "mode": 1, "position": [)" + std::to_string(cameraX) + ", 3.3, " + std::to_string(distance) +
                                 R"(], "target": [)" + std::to_string(cameraX) + R"(, 3.3, 0.0], "fov": 50.0,
                      "orbitSpeed": 0.0 },
          "lights": [ { "name": "key", "type": "directional", "role": "key", "direction": [0.3, -0.7, -0.6],
                        "color": [1.0, 1.0, 1.0], "intensity": 3.0 } ],
          "environment": { "background": [0.0, 0.0, 0.0], "skybox": false },
          "wind": { "enabled": true, "direction": 0.0, "speed": 1.6, "gustAmount": 0.9, "gustScale": 26.0,
                    "gustSpeed": 7.0, "turbulence": 0.35, "regionAmount": 0.35 },
          "nodes": [ )" + nodes + R"( ]
        })";
        path = testsupport::processTempDir() / ("avgen_treewind_gpu_" + name + ".json");
        std::ofstream(path) << text;
        auto loaded = scene::Composition::loadFile(path.filename(), registry);
        if (!loaded) {
            FAIL(loaded.error().message);
        }
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        comp->setViewport(kW, kH);
    }
    ~Stage() { std::filesystem::remove(path); }

    // One frame as the engine makes one; no history carried from the frame before.
    gpu::Image8 frame(rendering::SceneRenderer& renderer, double seconds, double dt = 1.0 / 30.0) {
        params.resetFinals();
        FrameTime time{};
        time.renderTime = seconds;
        time.deltaTime = dt;
        time.frameIndex = 180;
        comp->update(time);
        renderer.resetTemporalHistory();
        auto image = renderer.renderToImage(comp->scene(), time, kW, kH);
        REQUIRE(image.has_value());
        return std::move(*image);
    }
    void windOn(bool on) {
        auto* p = params.findAs<bool>("scene/wind/enabled");
        REQUIRE(p != nullptr);
        p->setBase(on);
    }
};

std::string gltfNode(const std::string& name, const fs::path& glb, const std::string& extra, float x = 0.0f) {
    return R"({ "name": ")" + name + R"(", "kind": "gltf", "asset": ")" + glb.filename().string() +
           R"(", "position": [)" + std::to_string(x) + R"(, 0, 0], )" + extra + " }";
}

struct Gpu {
    std::unique_ptr<gpu::Context> ctx = makeContext();
    gpu::ShaderLibrary shaders{*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)}};
    rendering::SceneRenderer renderer{*ctx, shaders};
    Gpu() { REQUIRE(renderer.init().has_value()); }
};

} // namespace

TEST_CASE("an imported tree model with motion sways, and stands still with the wind off", "[gpu][wind][tree-wind]") {
    Gpu g;
    const auto glb = testsupport::writeWindTreeGlb("treewind_gpu_model");
    Stage s("model", gltfNode("oak", glb, R"("motion": { "preset": "tree", "tipAmplitude": 0.06 })"));
    const gpu::Image8 a = s.frame(g.renderer, 2.0);
    const gpu::Image8 b = s.frame(g.renderer, 2.9);
    dump("model-2.0", a);
    dump("model-2.9", b);
    const std::size_t moved = differingPixels(a, b);
    // The foot of the trunk is anchored: the bottom tenth of the picture's tree does not move.
    const std::size_t foot = differingIn(a, b, 0, kW, kH * 86 / 100, kH);
    INFO("pixels the sway moved between 2.0 s and 2.9 s: " << moved << ", at the trunk's foot: " << foot);
    CHECK(moved > 400);
    CHECK(foot < moved / 50);
    // The controls, at one second (two different seconds differ along edges whatever moves: the frame's sampling is
    // keyed on the second). The wind bends the tree away from the windless picture; a tree catching none of it is
    // exactly the windless picture, so the difference is the sway and nothing else.
    s.windOn(false);
    const gpu::Image8 still = s.frame(g.renderer, 2.9);
    const std::size_t bent = differingPixels(b, still);
    INFO("pixels the wind bends the tree by at 2.9 s: " << bent);
    CHECK(bent > 200);
    s.windOn(true);
    auto* catches = s.params.findAs<float>("nodes/oak/sway/windSensitivity");
    REQUIRE(catches != nullptr);
    catches->setBase(0.0f);
    CHECK(differingPixels(s.frame(g.renderer, 2.9), still) == 0);
    CHECK(g.ctx->errorCount() == 0);
}

TEST_CASE("a scatter of an imported tree sways, and two copies apart are out of step", "[gpu][wind][tree-wind]") {
    Gpu g;
    const auto glb = testsupport::writeWindTreeGlb("treewind_gpu_scatter");
    const std::string node = R"({ "name": "grove", "kind": "procedural", "procedural": {
        "source": { "kind": "mesh", "asset": ")" + glb.filename().string() + R"(" },
        "distribution": { "kind": "points", "points": [[-7, 0, 0, 0, 0, 0, 1, 1, 1, 1], [7, 0, 0, 0, 0, 0, 1, 1, 1, 1]] },
        "motion": { "preset": "tree", "tipAmplitude": 0.06 } } })";
    Stage s("scatter", node, 0.0f, 22.0f);
    std::vector<double> left;
    std::vector<double> right;
    gpu::Image8 first;
    std::size_t moved = 0;
    for (int k = 0; k < 8; ++k) {
        const gpu::Image8 img = s.frame(g.renderer, 2.0 + 0.45 * k);
        if (k == 0) {
            first = img;
            dump("scatter-first", img);
        } else {
            moved = std::max(moved, differingPixels(first, img));
        }
        left.push_back(leafCentroid(img, 0, kW / 2));
        right.push_back(leafCentroid(img, kW / 2, kW));
    }
    INFO("pixels moved: " << moved);
    CHECK(moved > 400);
    // Each copy's foliage travels; the two do not travel together.
    double spreadL = 0.0;
    double spreadR = 0.0;
    double disagree = 0.0;
    for (std::size_t k = 0; k < left.size(); ++k) {
        REQUIRE(left[k] > 0.0);
        REQUIRE(right[k] > 0.0);
        const double dl = left[k] - left[0];
        const double dr = right[k] - right[0];
        spreadL = std::max(spreadL, std::abs(dl));
        spreadR = std::max(spreadR, std::abs(dr));
        disagree = std::max(disagree, std::abs(dl - dr));
    }
    INFO("left canopy travel " << spreadL << " px, right " << spreadR << " px, largest disagreement " << disagree);
    CHECK(spreadL > 0.3);
    CHECK(spreadR > 0.3);
    CHECK(disagree > 0.2);
    CHECK(g.ctx->errorCount() == 0);
}
