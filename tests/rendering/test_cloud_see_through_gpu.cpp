// ADR-3446: clouds do not paint over see-through surfaces that are in front of them.
//
// Blended meshes (a waterfall's sheet) write no depth, so the cloud march was cut against whatever opaque geometry lay
// behind them, and the composite put it over the finished frame: with only sky behind, cloud far beyond the water
// covered it, and the fall ended in a hard cut along the silhouette of the rock behind. AVGEN_NO_CLOUD_SEETHROUGH=1 is
// the composite of before; run these with it set to see them fail.

#include "assets/image.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kW = 256, kH = 144;

struct Arm {
    bool was = std::getenv("AVGEN_NO_CLOUD_SEETHROUGH") != nullptr;
    Arm() { setenv("AVGEN_NO_CLOUD_SEETHROUGH", "1", 1); }
    ~Arm() {
        if (!was) unsetenv("AVGEN_NO_CLOUD_SEETHROUGH");
    }
};

scene::MeshData panel(float halfW, float halfH) {
    scene::MeshData m;
    const glm::vec3 n{0, 0, 1};
    m.vertices.push_back({{-halfW, -halfH, 0}, n, {0, 0}});
    m.vertices.push_back({{halfW, -halfH, 0}, n, {1, 0}});
    m.vertices.push_back({{halfW, halfH, 0}, n, {1, 1}});
    m.vertices.push_back({{-halfW, halfH, 0}, n, {0, 1}});
    m.indices = {0, 1, 2, 0, 2, 3};
    return m;
}

scene::Scene seaBelow(bool clouds) {
    scene::Scene s;
    s.camera.position = {0.0f, 140.0f, 0.0f};
    s.camera.target = {0.0f, -100.0f, -600.0f};
    s.camera.fovYRadians = 0.87f;
    s.camera.nearPlane = 0.5f;
    s.camera.farPlane = 60000.0f;
    s.environment.backgroundColor = glm::vec3(0.02f, 0.02f, 0.05f);
    s.environment.showSkybox = false;
    s.clouds.sea.enabled = clouds;
    s.clouds.sea.base = -300.0f;
    s.clouds.sea.top = 0.0f;
    s.clouds.sea.coverage = 1.0f;
    s.clouds.sea.density = 2.0f;
    s.clouds.extinction = 0.05f;
    s.clouds.lightIntensity = 0.0f;
    s.clouds.ambientTop = s.clouds.ambientBottom = s.clouds.hazeColor = {0.5f, 0.45f, 0.4f};
    s.clouds.temporal = 0.85f;
    return s;
}

const glm::vec3 kNear{-60.0f, 60.0f, -250.0f};    // above the sea: the cloud behind it is far beyond
const glm::vec3 kUnder{100.0f, -230.0f, -700.0f}; // deep in the sea: the cloud is well in front of it

// What the two sheets are drawn as: the see-through water, nothing, or an opaque surface of one flat colour (which the
// march is cut at, so what is left over it is exactly the cloud in front of it).
enum class Water { SeeThrough, None, Black, White };

constexpr float kFront = 0.6f, kBack = 0.5f;
constexpr float kCover = 1.0f - (1.0f - kFront) * (1.0f - kBack); // the two sheets together

void addUnlit(scene::Scene& s, const char* name, glm::vec3 at, float halfW, float halfH, glm::vec3 colour) {
    const auto mesh = s.addMesh(panel(halfW, halfH));
    auto& e = s.addEntity(name, mesh);
    e.transform.position = at;
    e.material.unlit = true;
    e.material.baseColor = colour;
    e.material.emissiveColor = {0.0f, 0.0f, 0.0f};
}

// The sea, a dark rock standing behind the lower half of the near water (a fall in front of its cliff and the sky), and
// two sheets of water, one just behind the other.
scene::Scene view(bool clouds, Water water, glm::vec3 at) {
    scene::Scene s = seaBelow(clouds);
    if (at.y > 0.0f) addUnlit(s, "rock", {-80.0f, -3.0f, -330.0f}, 150.0f, 37.0f, {0.02f, 0.03f, 0.02f});
    if (water == Water::None) return s;
    const float half = at.y < 0.0f ? 60.0f : 40.0f; // the deep one is farther, so wider
    for (const bool back : {false, true}) {
        const glm::vec3 colour = water == Water::Black   ? glm::vec3(0.0f)
                                 : water == Water::White ? glm::vec3(1.0f)
                                 : back                  ? glm::vec3(0.3f, 0.5f, 0.9f)
                                                         : glm::vec3(0.7f, 0.9f, 0.8f);
        addUnlit(s, back ? "water-back" : "water-front", at - glm::vec3(0.0f, 0.0f, back ? 1.0f : 0.0f), half, half,
                 colour);
        if (water == Water::SeeThrough) {
            auto& m = s.entities.back().material;
            m.opacity = back ? kBack : kFront;
            m.alphaMode = scene::AlphaMode::Blend;
        }
    }
    // the far sheet is drawn first
    if (water == Water::SeeThrough) std::swap(s.entities[s.entities.size() - 1], s.entities[s.entities.size() - 2]);
    return s;
}

struct Rig {
    std::unique_ptr<gpu::Context> ctx;
    std::unique_ptr<gpu::ShaderLibrary> shaders;
    Rig() {
        log::init(log::Level::Warn);
        auto c = gpu::Context::create(gpu::ContextDesc{});
        if (!c) SKIP("no GPU adapter available: " << c.error().message);
        ctx = std::move(*c);
        shaders = std::make_unique<gpu::ShaderLibrary>(*ctx, std::vector<fs::path>{fs::path(AVGEN_SHADER_SOURCE_DIR)});
    }
    std::vector<std::uint8_t> draw(const scene::Scene& s) {
        rendering::SceneRenderer r(*ctx, *shaders);
        REQUIRE(r.init().has_value());
        auto img = r.renderToImage(s, FrameTime{}, kW, kH);
        REQUIRE(img.has_value());
        std::vector<std::uint8_t> out;
        for (std::uint32_t y = 0; y < img->height; ++y) {
            for (std::uint32_t x = 0; x < img->width; ++x) {
                const auto* p = img->pixel(x, y);
                out.insert(out.end(), p, p + 4);
            }
        }
        return out;
    }
    // the linear HDR picture, with no post: what the composite writes, before any curve
    std::vector<float> light(const scene::Scene& s) {
        rendering::SceneRenderer r(*ctx, *shaders);
        REQUIRE(r.init().has_value());
        auto toggles = r.passToggles();
        toggles.post = false;
        r.setPassToggles(toggles);
        auto img = r.renderToImageFloat(s, FrameTime{}, kW, kH);
        REQUIRE(img.has_value());
        return img->rgba;
    }
};

// AVGEN_TEST_PICTURES=<folder> keeps what was compared
void keep(const std::string& name, const std::vector<std::uint8_t>& rgba) {
    if (const char* dir = std::getenv("AVGEN_TEST_PICTURES")) {
        static_cast<void>(assets::writePng(fs::path(dir) / (name + ".png"), kW, kH, rgba));
    }
}

// linear light as an 8-bit picture would hold it
double level(float v) {
    const double x = std::fmin(std::fmax(static_cast<double>(v), 0.0), 1.0);
    return 255.0 * (x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1.0 / 2.4) - 0.055);
}

// the water's inner pixels: where the opaque sheet's black and white show in full without clouds, 3 pixels in
std::vector<std::size_t> inside(const std::vector<float>& black, const std::vector<float>& white) {
    const auto on = [&](int x, int y) {
        const std::size_t i = (static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4;
        return white[i + 1] - black[i + 1] > 0.5f;
    };
    std::vector<std::size_t> out;
    for (int y = 3; y < static_cast<int>(kH) - 3; ++y) {
        for (int x = 3; x < static_cast<int>(kW) - 3; ++x) {
            if (on(x, y) && on(x - 3, y) && on(x + 3, y) && on(x, y - 3) && on(x, y + 3)) {
                out.push_back((static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4);
            }
        }
    }
    return out;
}

struct Apart {
    double mean = 0.0, max = 0.0;
};

Apart against(const std::vector<float>& got, const std::vector<float>& want, const std::vector<std::size_t>& at) {
    Apart e;
    for (const std::size_t i : at) {
        for (std::size_t k = 0; k < 3; ++k) {
            const double d = std::abs(level(got[i + k]) - level(want[i + k]));
            e.mean += d;
            e.max = std::max(e.max, d);
        }
    }
    e.mean /= 3.0 * static_cast<double>(at.size());
    return e;
}

} // namespace

// The reference needs no assumption about where the cloud is. Over an opaque black sheet the picture is the cloud in
// front of the water (C), over a white one C + T, T being what that cloud lets through. With `off` the engine's own
// water over the rock and sky without clouds, `offBare` the same without the water, and `bare` the clouds without the
// water, water of cover a is
//   T (off - (1 - a) offBare) + a C + (1 - a) bare
// (its own light through the cloud in front, and what it does not cover: the clouds as they are without it).
TEST_CASE("see-through water over cloud and rock is what its two references say it is",
          "[gpu][renderer][clouds][seethrough][adr3446]") {
    Rig rig;
    for (const bool under : {false, true}) {
        const glm::vec3 at = under ? kUnder : kNear;
        const auto ours = rig.light(view(true, Water::SeeThrough, at));
        std::vector<float> before;
        {
            const Arm arm;
            before = rig.light(view(true, Water::SeeThrough, at));
        }
        const auto bare = rig.light(view(true, Water::None, at));
        const auto black = rig.light(view(true, Water::Black, at));
        const auto white = rig.light(view(true, Water::White, at));
        const auto off = rig.light(view(false, Water::SeeThrough, at));
        const auto offBare = rig.light(view(false, Water::None, at));
        const auto offBlack = rig.light(view(false, Water::Black, at));
        const auto offWhite = rig.light(view(false, Water::White, at));
        const auto pixels = inside(offBlack, offWhite);
        REQUIRE(pixels.size() > 100);
        std::vector<float> want = ours;
        std::size_t overRock = 0;
        double through = 0.0;
        for (const std::size_t i : pixels) {
            overRock += offBare[i + 2] < 0.035f ? 1u : 0u; // the sky is bluer than the rock
            for (std::size_t k = 0; k < 3; ++k) {
                const float unit = offWhite[i + k] - offBlack[i + k];
                const float t = std::fmin(std::fmax((white[i + k] - black[i + k]) / unit, 0.0f), 1.0f);
                const float c = black[i + k] - t * offBlack[i + k];
                want[i + k] = t * (off[i + k] - (1.0f - kCover) * offBare[i + k]) + kCover * c +
                              (1.0f - kCover) * bare[i + k];
                through += t;
            }
        }
        through /= 3.0 * static_cast<double>(pixels.size());
        const std::string where = under ? "under" : "above";
        const std::pair<const char*, const std::vector<float>*> kept[] = {
            {"before", &before}, {"after", &ours}, {"reference", &want}};
        for (const auto& [name, img] : kept) {
            std::vector<std::uint8_t> rgba(img->size(), 255);
            for (std::size_t i = 0; i < img->size(); ++i) {
                if (i % 4 != 3) rgba[i] = static_cast<std::uint8_t>(level((*img)[i]) + 0.5);
            }
            keep("seethrough-" + where + "-" + name, rgba);
        }
        const Apart now = against(ours, want, pixels);
        const Apart old = against(before, want, pixels);
        std::printf("see-through %s the sea: %zu pixels (%zu over rock), cloud in front lets %.2f through; levels from "
                    "the reference: now mean %.2f max %.2f, before mean %.2f max %.2f\n",
                    where.c_str(), pixels.size(), overRock, through, now.mean, now.max, old.mean, old.max);
        if (under) {
            CHECK(through < 0.2); // the cloud really is in front
        } else {
            CHECK(through > 0.98);      // and here really is not
            CHECK(overRock > 100);      // the water is over the rock
            CHECK(pixels.size() - overRock > 100); // and over the cloud
            CHECK(old.max > 20.0);      // the fault is in this view
        }
        CHECK(now.mean < 0.5);
        // under the sea the picture is the old composite's, which is right there (it guards against putting the water
        // back over cloud that is in front of it); its largest error is the half-size upsample's, at 2.7
        CHECK(now.max <= (under ? 3.0 : 2.0));
    }
    CHECK(rig.ctx->errorCount() == 0);
}

TEST_CASE("a scene without clouds or without see-through surfaces is drawn as before, bit for bit",
          "[gpu][renderer][clouds][seethrough][adr3446]") {
    Rig rig;
    for (const scene::Scene& s : {view(false, Water::SeeThrough, kNear), view(true, Water::None, kNear),
                                  view(true, Water::White, kNear)}) {
        const auto now = rig.draw(s);
        const Arm arm;
        CHECK((rig.draw(s) == now)); // doubled: no printing of a picture
    }
    CHECK(rig.ctx->errorCount() == 0);
}
