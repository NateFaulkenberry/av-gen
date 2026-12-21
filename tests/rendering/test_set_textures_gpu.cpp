// material.set_textures on pixels: a flat red glTF quad, drawn before and after a node's materialTextures points its
// material at a baseColor image that is green on its left half and blue on its right. The finished frame must change on
// the quad and nowhere else, the left half must read green and the right half blue, and the quad's neighbour (a second
// model with another material) must not move.

#include "assets/asset_registry.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "rendering/render_quality.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/composition.hpp"
#include "scene/scene.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kWidth = 320;
constexpr std::uint32_t kHeight = 180;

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

struct Harness {
    std::unique_ptr<gpu::Context> ctx = makeContext();
    gpu::ShaderLibrary shaders{*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)}};
    rendering::SceneRenderer renderer{*ctx, shaders};
    Harness() { REQUIRE(renderer.init().has_value()); }
    gpu::Image8 render(const scene::Scene& s) {
        FrameTime t{};
        t.renderTime = 1.0;
        renderer.resetTemporalHistory();
        auto first = renderer.renderToImage(s, t, kWidth, kHeight);
        REQUIRE(first.has_value());
        auto img = renderer.renderToImage(s, t, kWidth, kHeight);
        REQUIRE(img.has_value());
        return std::move(*img);
    }
};

struct Rect {
    float x0, y0, x1, y1;
    [[nodiscard]] bool contains(std::uint32_t x, std::uint32_t y) const {
        const float fx = static_cast<float>(x) + 0.5f;
        const float fy = static_cast<float>(y) + 0.5f;
        return fx >= x0 && fx < x1 && fy >= y0 && fy < y1;
    }
};

Rect screenRect(const scene::Camera& camera, glm::vec3 a, glm::vec3 b, float inset) {
    const glm::mat4 vp = camera.projection(static_cast<float>(kWidth) / static_cast<float>(kHeight)) * camera.view();
    const auto project = [&](const glm::vec3& p) {
        const glm::vec4 c = vp * glm::vec4(p, 1.0f);
        const glm::vec2 ndc = glm::vec2(c) / c.w;
        return glm::vec2((ndc.x * 0.5f + 0.5f) * static_cast<float>(kWidth), (0.5f - ndc.y * 0.5f) * static_cast<float>(kHeight));
    };
    const glm::vec2 pa = project(a);
    const glm::vec2 pb = project(b);
    return {std::min(pa.x, pb.x) + inset, std::min(pa.y, pb.y) + inset, std::max(pa.x, pb.x) - inset,
            std::max(pa.y, pb.y) - inset};
}

glm::vec3 meanRgb(const gpu::Image8& img, const Rect& r) {
    glm::dvec3 sum{0.0};
    std::size_t n = 0;
    for (std::uint32_t y = 0; y < img.height; ++y) {
        for (std::uint32_t x = 0; x < img.width; ++x) {
            if (r.contains(x, y)) {
                const std::uint8_t* p = img.pixel(x, y);
                sum += glm::dvec3(p[0], p[1], p[2]);
                ++n;
            }
        }
    }
    REQUIRE(n > 100);
    return glm::vec3(sum / static_cast<double>(n));
}

int pixelDelta(const gpu::Image8& a, const gpu::Image8& b, std::uint32_t x, std::uint32_t y) {
    const std::uint8_t* p = a.pixel(x, y);
    const std::uint8_t* q = b.pixel(x, y);
    return std::abs(p[0] - q[0]) + std::abs(p[1] - q[1]) + std::abs(p[2] - q[2]);
}

struct Fixture {
    fs::path dir = testsupport::processTempDir() / "set_textures_gpu";
    assets::AssetRegistry registry{dir};
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<scene::Composition> comp;
    fs::path slabGlb, plainGlb;

    explicit Fixture(bool withMaps) {
        fs::create_directories(dir / "art");
        // 8 x 4: green on the left four columns, blue on the right four (nearest sampling is not needed: halves are wide)
        std::vector<std::uint8_t> rgba;
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 8; ++x) {
                if (x < 4) {
                    rgba.insert(rgba.end(), {std::uint8_t{0}, std::uint8_t{255}, std::uint8_t{0}, std::uint8_t{255}});
                } else {
                    rgba.insert(rgba.end(), {std::uint8_t{0}, std::uint8_t{0}, std::uint8_t{255}, std::uint8_t{255}});
                }
            }
        }
        REQUIRE(assets::writePng(dir / "art/halves.png", 8, 4, rgba).has_value());

        testsupport::GlbMesh slab;
        slab.node = "slab";
        slab.material = "Slab";
        slab.color = glm::vec3(0.8f, 0.05f, 0.05f);
        slab.roughness = 0.9f;
        testsupport::appendPlane(slab, {-1.0f, -1.0f}, {1.0f, 1.0f}, 0.0f);
        // The file carries UVs only with a texture of its own (white, so the red factor still reads red): the one the maps replace.
        slab.baseColorTexture.width = 2;
        slab.baseColorTexture.height = 2;
        slab.baseColorTexture.rgba = std::vector<std::uint8_t>(16, 255);
        testsupport::GlbMesh plain = slab;
        plain.node = "plain";
        plain.material = "Plain";
        plain.color = glm::vec3(0.8f, 0.8f, 0.05f);
        slabGlb = testsupport::writeMeshesGlb("set_textures_gpu_slab", std::vector{slab});
        plainGlb = testsupport::writeMeshesGlb("set_textures_gpu_plain", std::vector{plain});
        fs::copy_file(slabGlb, dir / "slab.glb", fs::copy_options::overwrite_existing);
        fs::copy_file(plainGlb, dir / "plain.glb", fs::copy_options::overwrite_existing);
        const auto node = [&](const char* name, const char* file, float x, bool maps) {
            nlohmann::json n{{"name", name},
                             {"kind", "gltf"},
                             {"asset", file},
                             {"position", {x, 0.0, 0.0}},
                             {"rotation", {90.0, 0.0, 0.0}}};
            if (maps) {
                n["materialTextures"] = {{"Slab", {{"baseColor", {{"asset", "art/halves.png"}}}}}};
            }
            return n;
        };
        const nlohmann::json document{
            {"format", "avgen-scene"},
            {"version", 1},
            {"name", "set-textures"},
            {"camera", {{"mode", 1}, {"position", {0.0, 0.0, 6.0}}, {"target", {0.0, 0.0, 0.0}}, {"fov", 45.0}}},
            {"environment", {{"background", {0.0, 0.0, 0.0}}, {"intensity", 1.0}}},
            {"nodes", {node("slab", "slab.glb", -1.3f, withMaps), node("plain", "plain.glb", 1.3f, false)}}};
        auto loaded = scene::Composition::fromJson(document, registry);
        if (!loaded) {
            FAIL(loaded.error().message);
        }
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        for (int i = 0; i < 3; ++i) {
            params.resetFinals();
            FrameTime t{};
            t.renderTime = 1.0;
            comp->update(t);
        }
    }
    ~Fixture() {
        comp.reset();
        fs::remove(slabGlb);
        fs::remove(plainGlb);
    }
};

} // namespace

TEST_CASE("Setting a baseColor texture on a model's material changes that material's pixels, as the image says",
          "[gpu][material-textures]") {
    Harness h;
    gpu::Image8 before;
    gpu::Image8 after;
    scene::Camera camera;
    {
        Fixture f(false);
        camera = f.comp->scene().camera;
        before = h.render(f.comp->scene());
    }
    {
        Fixture f(true);
        after = h.render(f.comp->scene());
    }
    // The slab's left and right halves, and its neighbour; rotated a quarter turn about X, the quad stands facing +Z.
    const Rect left = screenRect(camera, {-2.3f, 1.0f, 0.0f}, {-1.3f, -1.0f, 0.0f}, 3.0f);
    const Rect right = screenRect(camera, {-1.3f, 1.0f, 0.0f}, {-0.3f, -1.0f, 0.0f}, 3.0f);
    const Rect plain = screenRect(camera, {0.3f, 1.0f, 0.0f}, {2.3f, -1.0f, 0.0f}, 3.0f);
    const Rect slabGrown = screenRect(camera, {-2.3f, 1.0f, 0.0f}, {-0.3f, -1.0f, 0.0f}, -3.0f);
    const glm::vec3 beforeSlab = meanRgb(before, {left.x0, left.y0, right.x1, right.y1});
    const glm::vec3 l = meanRgb(after, left);
    const glm::vec3 r = meanRgb(after, right);
    INFO("before slab " << beforeSlab.x << "," << beforeSlab.y << "," << beforeSlab.z);
    INFO("after left " << l.x << "," << l.y << "," << l.z << "  right " << r.x << "," << r.y << "," << r.z);
    CHECK(beforeSlab.x > 2.0f * beforeSlab.y); // it was red
    CHECK(beforeSlab.x > 2.0f * beforeSlab.z);
    CHECK(l.y > 2.0f * l.x); // now green on the left,
    CHECK(l.y > 2.0f * l.z);
    CHECK(r.z > 2.0f * r.x); // and blue on the right
    CHECK(r.z > 2.0f * r.y);
    // The neighbour is the same picture; every changed pixel is on the slab.
    CHECK(meanRgb(before, plain).x == meanRgb(after, plain).x);
    std::size_t outside = 0;
    std::size_t inside = 0;
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            if (pixelDelta(before, after, x, y) == 0) {
                continue;
            }
            (slabGrown.contains(x, y) ? inside : outside) += 1;
        }
    }
    INFO(inside << " changed on the slab, " << outside << " elsewhere");
    CHECK(inside > 1500);
    CHECK(outside == 0);
    CHECK(gpu::hashImage(before) != gpu::hashImage(after));
}

// ---- E3: a terrain drawn from a ground material set ---------------------------------------------------------------

namespace {

struct TerrainFixture {
    fs::path dir = testsupport::processTempDir() / "terrain_maps_gpu";
    assets::AssetRegistry registry{dir};
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<scene::Composition> comp;

    explicit TerrainFixture(bool withMaps) {
        fs::create_directories(dir / "art");
        // a pure green tile: 8 x 8, with a darker stripe so the tiling is a picture and not a flat colour
        std::vector<std::uint8_t> rgba;
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 8; ++x) {
                const std::uint8_t g = y < 2 ? 140 : 255;
                rgba.insert(rgba.end(), {std::uint8_t{0}, g, std::uint8_t{0}, std::uint8_t{255}});
            }
        }
        REQUIRE(assets::writePng(dir / "art/green.png", 8, 8, rgba).has_value());
        nlohmann::json terrain{{"name", "ground"}, {"kind", "terrain"}, {"world", {{"name", "small"}, {"size", {20, 20}}}},
                               {"terrain", {{"chunkSize", 10.0}, {"resolution", 16}, {"lodLevels", 1}}},
                               {"position", {0.0, 0.0, 0.0}}};
        if (withMaps) {
            terrain["materialTextures"] = {{"ground", {{"baseColor", {{"asset", "art/green.png"}}}, {"tileMetres", 2.0}}}};
        }
        const nlohmann::json document{
            {"format", "avgen-scene"},
            {"version", 1},
            {"name", "terrain-maps"},
            {"camera", {{"mode", 1}, {"position", {0.0, 40.0, 0.01}}, {"target", {0.0, 0.0, 0.0}}, {"fov", 45.0}}},
            {"environment", {{"background", {0.0, 0.0, 0.0}}, {"intensity", 1.0}}},
            {"nodes", {terrain}}};
        auto loaded = scene::Composition::fromJson(document, registry);
        if (!loaded) {
            FAIL(loaded.error().message);
        }
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        for (int i = 0; i < 3; ++i) {
            params.resetFinals();
            FrameTime t{};
            t.renderTime = 1.0;
            comp->update(t);
        }
    }
};

} // namespace

TEST_CASE("A terrain's ground maps change the terrain's pixels, as the image says, and nothing outside it",
          "[gpu][material-textures][terrain-maps]") {
    Harness h;
    gpu::Image8 before;
    gpu::Image8 after;
    {
        TerrainFixture f(false);
        before = h.render(f.comp->scene());
    }
    {
        TerrainFixture f(true);
        after = h.render(f.comp->scene());
        REQUIRE(f.comp->scene().programTextures.size() == 1);
        // the program's own texture resolves to the table's key (a path lost between frames reads as white)
        for (const auto& mp : f.comp->scene().materialPrograms) {
            for (const auto& t : mp.textures) {
                CHECK(scene::materialTextureKey(t) == f.comp->scene().programTextures[0].key);
            }
        }
    }
    // The terrain covers the middle of the frame (20 m seen from 40 m through a 45 degree lens: about 60 percent of the height).
    const Rect middle{kWidth * 0.40f, kHeight * 0.30f, kWidth * 0.60f, kHeight * 0.70f};
    const Rect corner{0.0f, 0.0f, kWidth * 0.12f, kHeight * 0.12f};
    const glm::vec3 b = meanRgb(before, middle);
    const glm::vec3 a = meanRgb(after, middle);
    INFO("before " << b.x << "," << b.y << "," << b.z << "  after " << a.x << "," << a.y << "," << a.z);
    CHECK(a.y > 2.0f * a.x); // green where the image is
    CHECK(a.y > 2.0f * a.z);
    CHECK_FALSE((b.y > 2.0f * b.x && b.y > 2.0f * b.z)); // and it was not before
    CHECK(meanRgb(before, corner) == meanRgb(after, corner)); // the background does not move
    std::size_t changed = 0;
    std::size_t inCorner = 0;
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            if (pixelDelta(before, after, x, y) == 0) {
                continue;
            }
            ++changed;
            inCorner += corner.contains(x, y) ? 1 : 0;
        }
    }
    INFO(changed << " pixels changed, " << inCorner << " in the empty corner");
    CHECK(changed > 3000);
    CHECK(inCorner == 0);
    CHECK(gpu::hashImage(before) != gpu::hashImage(after));
}

// ---- ADR-3147: a height map drawn with parallax ------------------------------------------------------------------
//
// A 4 m square of ground (y = 0, u along +x, v along +z) seen from (0, 1.2, 3), its base colour red on the far half
// (v < 0.5, z < 0) and green on the near half. Every test's maps are generated here.

namespace {

void writeImage(const fs::path& file, std::uint32_t w, std::uint32_t h,
                const std::function<std::array<std::uint8_t, 3>(std::uint32_t, std::uint32_t)>& pixel) {
    std::vector<std::uint8_t> rgba;
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const auto c = pixel(x, y);
            rgba.insert(rgba.end(), {c[0], c[1], c[2], std::uint8_t{255}});
        }
    }
    REQUIRE(assets::writePng(file, w, h, rgba).has_value());
}

struct GroundFixture {
    fs::path dir = testsupport::processTempDir() / "height_maps_gpu";
    assets::AssetRegistry registry{dir};
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<scene::Composition> comp;
    fs::path glb;

    // `maps` is the Ground material's materialTextures set (null: none); `sun` adds a grazing key light from the far side.
    GroundFixture(const nlohmann::json& maps, bool sun) {
        fs::create_directories(dir / "art");
        writeImage(dir / "art/split.png", 64, 64, [](std::uint32_t, std::uint32_t y) {
            return y < 32 ? std::array<std::uint8_t, 3>{220, 30, 30} : std::array<std::uint8_t, 3>{30, 200, 30};
        });
        writeImage(dir / "art/grey.png", 64, 64, [](std::uint32_t, std::uint32_t) { return std::array<std::uint8_t, 3>{170, 170, 170}; });
        writeImage(dir / "art/deep.png", 4, 4, [](std::uint32_t, std::uint32_t) { return std::array<std::uint8_t, 3>{0, 0, 0}; });
        // ridges across the view: 16 bands along v, a smooth rise and a sharp drop (a sawtooth), so the far side of each
        // ridge is a groove the grazing light cannot reach
        writeImage(dir / "art/ridges.png", 64, 256, [](std::uint32_t, std::uint32_t y) {
            const auto v = static_cast<std::uint8_t>((y % 16) * 255 / 15);
            return std::array<std::uint8_t, 3>{v, v, v};
        });
        testsupport::GlbMesh ground;
        ground.node = "ground";
        ground.material = "Ground";
        ground.color = glm::vec3(1.0f);
        ground.roughness = 0.9f;
        testsupport::appendPlane(ground, {-2.0f, -2.0f}, {2.0f, 2.0f}, 0.0f);
        ground.baseColorTexture.width = 2; // white: the file carries UVs only with a texture of its own
        ground.baseColorTexture.height = 2;
        ground.baseColorTexture.rgba = std::vector<std::uint8_t>(16, 255);
        glb = testsupport::writeMeshesGlb("height_maps_gpu_ground", std::vector{ground});
        fs::copy_file(glb, dir / "ground.glb", fs::copy_options::overwrite_existing);
        nlohmann::json node{{"name", "ground"}, {"kind", "gltf"}, {"asset", "ground.glb"}, {"position", {0.0, 0.0, 0.0}}};
        if (!maps.is_null()) {
            node["materialTextures"] = {{"Ground", maps}};
        }
        nlohmann::json document{
            {"format", "avgen-scene"},
            {"version", 1},
            {"name", "height-maps"},
            {"camera", {{"mode", 1}, {"position", {0.0, 1.2, 3.0}}, {"target", {0.0, 0.0, 0.0}}, {"fov", 45.0}}},
            {"environment", {{"background", {0.0, 0.0, 0.0}}, {"intensity", 1.0}}},
            {"nodes", {node}}};
        if (sun) {
            document["lights"] = {{{"name", "sun"}, {"type", "directional"}, {"direction", {0.0, -0.3, 1.0}}, {"intensity", 4.0}}};
        }
        auto loaded = scene::Composition::fromJson(document, registry);
        if (!loaded) {
            FAIL(loaded.error().message);
        }
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        for (int i = 0; i < 3; ++i) {
            params.resetFinals();
            FrameTime t{};
            t.renderTime = 1.0;
            comp->update(t);
        }
    }
    ~GroundFixture() {
        comp.reset();
        fs::remove(glb);
    }
};

glm::vec2 projectToPixel(const scene::Camera& camera, glm::vec3 p) {
    const glm::mat4 vp = camera.projection(static_cast<float>(kWidth) / static_cast<float>(kHeight)) * camera.view();
    const glm::vec4 c = vp * glm::vec4(p, 1.0f);
    const glm::vec2 ndc = glm::vec2(c) / c.w;
    return {(ndc.x * 0.5f + 0.5f) * static_cast<float>(kWidth), (0.5f - ndc.y * 0.5f) * static_cast<float>(kHeight)};
}

// The row, down the middle column, where the picture turns from red (far, above) to green (near, below).
float redGreenBoundary(const gpu::Image8& img) {
    const std::uint32_t x = kWidth / 2;
    for (std::uint32_t y = 1; y < kHeight; ++y) {
        const std::uint8_t* above = img.pixel(x, y - 1);
        const std::uint8_t* here = img.pixel(x, y);
        if (above[0] > above[1] && here[1] > here[0]) {
            return static_cast<float>(y);
        }
    }
    return -1.0f;
}

double meanLuma(const gpu::Image8& img, const Rect& r) {
    const glm::vec3 m = meanRgb(img, r);
    return 0.2126 * m.x + 0.7152 * m.y + 0.0722 * m.z;
}

} // namespace

TEST_CASE("A height map sinks the surface by its depth in metres: a colour edge moves where the geometry says",
          "[gpu][material-textures][height-maps]") {
    Harness h;
    // Black everywhere: the whole surface sits heightDepth below the mesh, so the red-green edge at z = 0 is seen
    // through the mesh where the ray to it crosses y = 0: z0 = d * 3 / (1.2 + d) from a camera at (0, 1.2, 3).
    constexpr float kDepth = 0.2f;
    gpu::Image8 flat;
    gpu::Image8 sunk;
    scene::Camera camera;
    {
        GroundFixture f(nlohmann::json{{"baseColor", {{"asset", "art/split.png"}}}}, false);
        camera = f.comp->scene().camera;
        flat = h.render(f.comp->scene());
    }
    {
        GroundFixture f(nlohmann::json{{"baseColor", {{"asset", "art/split.png"}}},
                                       {"height", {{"asset", "art/deep.png"}}},
                                       {"heightDepth", kDepth}},
                        false);
        sunk = h.render(f.comp->scene());
    }
    const float flatRow = redGreenBoundary(flat);
    const float sunkRow = redGreenBoundary(sunk);
    const float expectedFlat = projectToPixel(camera, {0.0f, 0.0f, 0.0f}).y;
    const float z0 = kDepth * 3.0f / (1.2f + kDepth);
    const float expectedSunk = projectToPixel(camera, {0.0f, 0.0f, z0}).y;
    INFO("flat edge row " << flatRow << " (expected " << expectedFlat << "), sunk edge row " << sunkRow << " (expected "
                          << expectedSunk << ")");
    REQUIRE(flatRow > 0.0f);
    REQUIRE(sunkRow > 0.0f);
    CHECK(std::abs(flatRow - expectedFlat) <= 1.5f);
    CHECK(std::abs(sunkRow - expectedSunk) <= 2.0f);
    CHECK(sunkRow - flatRow > 8.0f); // the edge visibly moved towards the camera
    // Nothing above the ground's far edge changed (the background there is the same picture).
    const float farEdge = std::min(projectToPixel(camera, {-2.0f, 0.0f, -2.0f}).y, projectToPixel(camera, {2.0f, 0.0f, -2.0f}).y);
    std::size_t outside = 0;
    std::size_t changed = 0;
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            if (pixelDelta(flat, sunk, x, y) == 0) {
                continue;
            }
            ++changed;
            outside += static_cast<float>(y) < farEdge - 3.0f ? 1 : 0;
        }
    }
    INFO(changed << " pixels changed, " << outside << " above the ground");
    CHECK(changed > 500);
    CHECK(outside == 0);
}

TEST_CASE("A height map draws flat where it must: a depth of 0, and the Preview tier",
          "[gpu][material-textures][height-maps]") {
    Harness h;
    const nlohmann::json plain{{"baseColor", {{"asset", "art/split.png"}}}};
    nlohmann::json relief = plain;
    relief["height"] = {{"asset", "art/ridges.png"}};
    relief["heightDepth"] = 0.05;
    nlohmann::json zero = relief;
    zero["heightDepth"] = 0.0;
    std::uint64_t plainHash = 0;
    std::uint64_t reliefHash = 0;
    {
        GroundFixture f(plain, true);
        plainHash = gpu::hashImage(h.render(f.comp->scene()));
    }
    {
        GroundFixture f(relief, true);
        reliefHash = gpu::hashImage(h.render(f.comp->scene()));
    }
    CHECK(reliefHash != plainHash); // the relief is drawn
    {
        GroundFixture f(zero, true);
        CHECK(gpu::hashImage(h.render(f.comp->scene())) == plainHash); // a depth of 0 is no relief, exactly
    }
    h.renderer.setQuality(rendering::QualityTier::Preview);
    std::uint64_t previewPlain = 0;
    {
        GroundFixture f(plain, true);
        previewPlain = gpu::hashImage(h.render(f.comp->scene()));
    }
    {
        GroundFixture f(relief, true);
        CHECK(gpu::hashImage(h.render(f.comp->scene())) == previewPlain); // Preview draws it flat
    }
}

TEST_CASE("A height map shadows its own grooves from a grazing sun, and the same frame renders the same twice",
          "[gpu][material-textures][height-maps]") {
    const nlohmann::json relief{{"baseColor", {{"asset", "art/grey.png"}}},
                                {"height", {{"asset", "art/ridges.png"}}},
                                {"heightDepth", 0.05}};
    Harness h;
    gpu::Image8 shadowed;
    gpu::Image8 unshadowed;
    scene::Camera camera;
    {
        GroundFixture f(relief, true);
        camera = f.comp->scene().camera;
        shadowed = h.render(f.comp->scene());
        // a second renderer, cold, draws the identical frame: nothing is carried between frames
        Harness again;
        CHECK(gpu::hashImage(again.render(f.comp->scene())) == gpu::hashImage(shadowed));
        auto q = h.renderer.qualitySettings();
        REQUIRE(rendering::SceneRenderer::setQualityArm(q, "noparallaxshadow"));
        h.renderer.setQualitySettings(q);
        unshadowed = h.render(f.comp->scene());
    }
    const Rect middle = screenRect(camera, {-1.0f, 0.0f, -1.0f}, {1.0f, 0.0f, 1.0f}, 2.0f);
    const double lit = meanLuma(unshadowed, middle);
    const double dark = meanLuma(shadowed, middle);
    INFO("mean luma without self-shadowing " << lit << ", with " << dark);
    CHECK(lit > 20.0);
    CHECK(dark < 0.92 * lit);
}

// ---- ADR-3147: previews and the cost at 1080p (hidden: run by name) ----------------------------------------------
//
//   AVGEN_HEIGHT_PREVIEW_DIR=<folder> avgen_render_tests "[.height-preview]"
//   avgen_render_tests "[.perf][height-maps]"
//
// Every map is generated here: a cobble field (Voronoi cells, rounded, with mortar gaps) and a bark-like field of
// vertical grooves, each with a normal map derived from the same height so "before" is the same relief drawn by its
// normal map alone.

namespace {

namespace hp {

float hash(int x, int y, int seed) {
    std::uint32_t h = static_cast<std::uint32_t>(x) * 374761393u + static_cast<std::uint32_t>(y) * 668265263u +
                      static_cast<std::uint32_t>(seed) * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return static_cast<float>((h ^ (h >> 16)) & 0xffffffu) / 16777215.0f;
}

float valueNoise(float x, float y, int seed) {
    const int xi = static_cast<int>(std::floor(x));
    const int yi = static_cast<int>(std::floor(y));
    const float fx = x - static_cast<float>(xi);
    const float fy = y - static_cast<float>(yi);
    const float sx = fx * fx * (3.0f - 2.0f * fx);
    const float sy = fy * fy * (3.0f - 2.0f * fy);
    const float a = hash(xi, yi, seed), b = hash(xi + 1, yi, seed), c = hash(xi, yi + 1, seed), d = hash(xi + 1, yi + 1, seed);
    return (a + (b - a) * sx) + ((c + (d - c) * sx) - (a + (b - a) * sx)) * sy;
}

struct Field {
    std::uint32_t size = 0;
    std::vector<float> height; // 0..1, white high
    std::vector<glm::vec3> albedo;
};

// Cells per side `cells`, tileable (the cell lattice wraps).
Field cobbles(std::uint32_t size, int cells) {
    Field f;
    f.size = size;
    f.height.resize(static_cast<std::size_t>(size) * size);
    f.albedo.resize(f.height.size());
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            const float px = (static_cast<float>(x) + 0.5f) / static_cast<float>(size) * static_cast<float>(cells);
            const float py = (static_cast<float>(y) + 0.5f) / static_cast<float>(size) * static_cast<float>(cells);
            float f1 = 1e9f, f2 = 1e9f;
            int idx = 0;
            for (int j = -1; j <= 1; ++j) {
                for (int i = -1; i <= 1; ++i) {
                    const int cx = static_cast<int>(std::floor(px)) + i;
                    const int cy = static_cast<int>(std::floor(py)) + j;
                    const int wx = ((cx % cells) + cells) % cells;
                    const int wy = ((cy % cells) + cells) % cells;
                    const float sx = static_cast<float>(cx) + 0.2f + 0.6f * hash(wx, wy, 1);
                    const float sy = static_cast<float>(cy) + 0.2f + 0.6f * hash(wx, wy, 2);
                    const float d = std::hypot(px - sx, py - sy);
                    if (d < f1) {
                        f2 = f1;
                        f1 = d;
                        idx = wy * cells + wx;
                    } else if (d < f2) {
                        f2 = d;
                    }
                }
            }
            const float edge = f2 - f1; // 0 on a border
            const float dome = std::clamp(edge / 0.28f, 0.0f, 1.0f);
            const float rounded = std::sqrt(dome * (2.0f - dome));
            const float grain = valueNoise(px * 9.0f, py * 9.0f, 7) * 0.08f;
            const std::size_t k = static_cast<std::size_t>(y) * size + x;
            f.height[k] = std::clamp(rounded * (0.88f + 0.12f * hash(idx, 0, 3)) - grain, 0.0f, 1.0f);
            const float tone = 0.38f + 0.22f * hash(idx, 0, 4) + 0.1f * valueNoise(px * 5.0f, py * 5.0f, 9);
            const glm::vec3 stone = glm::vec3(tone * 1.02f, tone * 0.98f, tone * 0.92f);
            const glm::vec3 mortar = glm::vec3(0.16f, 0.15f, 0.13f);
            f.albedo[k] = glm::mix(mortar, stone, std::clamp(dome * 3.0f, 0.0f, 1.0f));
        }
    }
    return f;
}

// Bark-like: deep vertical furrows, wavering, with cross-cracks; tileable in x by construction of the waves.
Field bark(std::uint32_t size) {
    Field f;
    f.size = size;
    f.height.resize(static_cast<std::size_t>(size) * size);
    f.albedo.resize(f.height.size());
    constexpr float kPi = 3.14159265f;
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(size);
            const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(size);
            const float warp = 0.035f * std::sin(v * 2.0f * kPi * 3.0f + 1.3f) + 0.02f * std::sin(v * 2.0f * kPi * 7.0f);
            const float ridge = 0.5f + 0.5f * std::cos((u + warp) * 2.0f * kPi * 7.0f);
            const float plates = std::pow(ridge, 0.35f);
            const float crack = std::clamp(std::abs(std::sin(v * 2.0f * kPi * 11.0f + 6.0f * u)) * 6.0f, 0.0f, 1.0f);
            const float h = plates * (0.75f + 0.25f * crack) * (0.85f + 0.15f * valueNoise(u * 40.0f, v * 12.0f, 5));
            const std::size_t k = static_cast<std::size_t>(y) * size + x;
            f.height[k] = std::clamp(h, 0.0f, 1.0f);
            const float tone = 0.12f + 0.22f * f.height[k];
            f.albedo[k] = glm::vec3(tone * 1.15f, tone * 0.95f, tone * 0.75f);
        }
    }
    return f;
}

scene::TextureData image(const std::string& name, std::uint32_t size, scene::TextureFormat format,
                         const std::function<glm::vec3(std::size_t)>& value) {
    scene::TextureData t;
    t.name = name;
    t.width = size;
    t.height = size;
    t.format = format;
    t.data.resize(static_cast<std::size_t>(size) * size * 4);
    for (std::size_t k = 0; k < static_cast<std::size_t>(size) * size; ++k) {
        const glm::vec3 c = glm::clamp(value(k), glm::vec3(0.0f), glm::vec3(1.0f));
        t.data[k * 4 + 0] = static_cast<std::uint8_t>(std::lround(c.x * 255.0f));
        t.data[k * 4 + 1] = static_cast<std::uint8_t>(std::lround(c.y * 255.0f));
        t.data[k * 4 + 2] = static_cast<std::uint8_t>(std::lround(c.z * 255.0f));
        t.data[k * 4 + 3] = 255;
    }
    return t;
}

float srgbEncode(float c) { return c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f; }

// The material: colour, a normal map from the height (tile `tileMetres` metres across, `depth` deep), and the height map.
scene::Material material(scene::Scene& s, const Field& f, float tileMetres, float depth, bool withHeight) {
    const std::uint32_t n = f.size;
    const auto at = [&](int x, int y) {
        const int wx = ((x % static_cast<int>(n)) + static_cast<int>(n)) % static_cast<int>(n);
        const int wy = ((y % static_cast<int>(n)) + static_cast<int>(n)) % static_cast<int>(n);
        return f.height[static_cast<std::size_t>(wy) * n + static_cast<std::size_t>(wx)];
    };
    const float texel = tileMetres / static_cast<float>(n);
    scene::Material m;
    m.baseColor = glm::vec3(1.0f);
    m.roughness = 0.85f;
    m.baseColorTexture.texture = s.addTexture(image("base", n, scene::TextureFormat::Rgba8Srgb, [&](std::size_t k) {
        return glm::vec3(srgbEncode(f.albedo[k].x), srgbEncode(f.albedo[k].y), srgbEncode(f.albedo[k].z));
    }));
    m.normalTexture.texture = s.addTexture(image("normal", n, scene::TextureFormat::Rgba8Unorm, [&](std::size_t k) {
        const int x = static_cast<int>(k % n);
        const int y = static_cast<int>(k / n);
        const float dhdu = (at(x + 1, y) - at(x - 1, y)) * depth / (2.0f * texel);
        const float dhdv = (at(x, y + 1) - at(x, y - 1)) * depth / (2.0f * texel);
        const glm::vec3 nrm = glm::normalize(glm::vec3(-dhdu, -dhdv, 1.0f));
        return nrm * 0.5f + 0.5f;
    }));
    if (withHeight) {
        m.heightTexture.texture = s.addTexture(image("height", n, scene::TextureFormat::Rgba8Unorm, [&](std::size_t k) {
            return glm::vec3(f.height[k]);
        }));
        m.heightDepth = depth;
    }
    return m;
}

// A square `side` metres across in the XY plane facing +Z, `tiles` texture repeats across, tessellated `cells` per side.
scene::MeshData square(float side, float tiles, std::uint32_t cells) {
    scene::MeshData mesh;
    mesh.name = "square";
    for (std::uint32_t r = 0; r <= cells; ++r) {
        for (std::uint32_t c = 0; c <= cells; ++c) {
            const float u = static_cast<float>(c) / static_cast<float>(cells);
            const float v = static_cast<float>(r) / static_cast<float>(cells);
            scene::Vertex vert{};
            vert.position = {(u - 0.5f) * side, (v - 0.5f) * side, 0.0f};
            vert.normal = {0.0f, 0.0f, 1.0f};
            vert.uv = {u * tiles, v * tiles};
            mesh.vertices.push_back(vert);
        }
    }
    const std::uint32_t stride = cells + 1;
    for (std::uint32_t r = 0; r < cells; ++r) {
        for (std::uint32_t c = 0; c < cells; ++c) {
            const std::uint32_t i0 = r * stride + c;
            mesh.indices.insert(mesh.indices.end(), {i0, i0 + 1, i0 + stride, i0 + 1, i0 + stride + 1, i0 + stride});
        }
    }
    return mesh;
}

// The surface seen at a grazing angle, lit by a sun `elevationDeg` above it from the far left.
scene::Scene grazingScene(const Field& f, float tileMetres, float depth, bool withHeight, float elevationDeg,
                          glm::vec3 eye, glm::vec3 target, float side = 3.0f) {
    scene::Scene s;
    const auto mesh = s.addMesh(square(side, side / tileMetres, 8));
    scene::Entity& e = s.addEntity("surface", mesh);
    e.material = material(s, f, tileMetres, depth, withHeight);
    s.camera.position = eye;
    s.camera.target = target;
    s.camera.fovYRadians = glm::radians(50.0f);
    s.camera.lens.useExplicitFov = true;
    const float el = glm::radians(elevationDeg);
    const glm::vec3 toLight = glm::normalize(glm::vec3(-0.55f * std::cos(el), 0.83f * std::cos(el), std::sin(el)));
    scene::PunctualLight& sun = s.lights.emplace_back();
    sun.type = scene::PunctualLight::Type::Directional;
    sun.direction = -toLight;
    sun.intensity = 4.0f;
    sun.color = glm::vec3(1.0f, 0.95f, 0.85f);
    return s;
}

void savePng(const fs::path& file, const gpu::Image8& img) {
    REQUIRE(assets::writePng(file, img.width, img.height, img.rgba).has_value());
}

// Side by side, left to right, rows top to bottom.
gpu::Image8 grid(const std::vector<std::vector<gpu::Image8>>& rows) {
    gpu::Image8 out;
    out.width = 0;
    for (const auto& im : rows.front()) {
        out.width += im.width;
    }
    for (const auto& row : rows) {
        out.height += row.front().height;
    }
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height * 4, 0);
    std::uint32_t oy = 0;
    for (const auto& row : rows) {
        std::uint32_t ox = 0;
        for (const auto& im : row) {
            for (std::uint32_t y = 0; y < im.height; ++y) {
                std::memcpy(out.rgba.data() + ((static_cast<std::size_t>(oy + y) * out.width + ox) * 4), im.pixel(0, y),
                            static_cast<std::size_t>(im.width) * 4);
            }
            ox += im.width;
        }
        oy += row.front().height;
    }
    return out;
}

FrameTime previewFrame(std::uint64_t i) {
    FrameTime t;
    t.frameIndex = i;
    t.renderTime = static_cast<double>(i) / 60.0;
    t.deltaTime = 1.0 / 60.0;
    return t;
}

gpu::Image8 renderAt(rendering::SceneRenderer& r, const scene::Scene& s, std::uint32_t w, std::uint32_t h) {
    r.resetTemporalHistory();
    gpu::Image8 img;
    for (int i = 0; i < 3; ++i) {
        auto got = r.renderToImage(s, previewFrame(static_cast<std::uint64_t>(i)), w, h);
        REQUIRE(got.has_value());
        img = std::move(*got);
    }
    return img;
}

} // namespace hp

} // namespace

TEST_CASE("Height map previews: before and after close-ups, and a grazing-light strip", "[.height-preview]") {
    const char* out = std::getenv("AVGEN_HEIGHT_PREVIEW_DIR");
    if (out == nullptr) {
        SKIP("set AVGEN_HEIGHT_PREVIEW_DIR");
    }
    const fs::path dir(out);
    fs::create_directories(dir);
    Harness h;
    h.renderer.setQuality(rendering::QualityTier::Offline);
    const hp::Field stones = hp::cobbles(1024, 5);
    const hp::Field barkField = hp::bark(1024);
    // close-ups at 1280 x 720: the cobbles from a low eye, and bark as a wall seen along its length
    const glm::vec3 floorEye{0.0f, -1.25f, 0.42f};
    const glm::vec3 floorTarget{0.0f, 0.35f, 0.0f};
    const glm::vec3 wallEye{-0.55f, -1.1f, 0.55f};
    const glm::vec3 wallTarget{0.15f, 0.3f, 0.0f};
    for (const bool after : {false, true}) {
        const std::string tag = after ? "after" : "before";
        hp::savePng(dir / ("02-cobbles-" + tag + ".png"),
                    hp::renderAt(h.renderer, hp::grazingScene(stones, 1.0f, 0.045f, after, 22.0f, floorEye, floorTarget), 1280, 720));
        hp::savePng(dir / ("03-bark-" + tag + ".png"),
                    hp::renderAt(h.renderer, hp::grazingScene(barkField, 0.6f, 0.03f, after, 18.0f, wallEye, wallTarget), 1280, 720));
    }
    // the strip: sun at 5, 15, 30 and 60 degrees; top row the normal map alone, bottom row with the height map
    std::vector<std::vector<gpu::Image8>> rows(2);
    for (int row = 0; row < 2; ++row) {
        for (const float el : {5.0f, 15.0f, 30.0f, 60.0f}) {
            rows[static_cast<std::size_t>(row)].push_back(
                hp::renderAt(h.renderer, hp::grazingScene(stones, 1.0f, 0.045f, row == 1, el, floorEye, floorTarget), 480, 270));
        }
    }
    hp::savePng(dir / "04-grazing-light-strip.png", hp::grid(rows));
    // the ladder: Realtime, High, Offline (and Preview, drawn flat)
    std::vector<std::vector<gpu::Image8>> ladder(1);
    for (const auto tier : {rendering::QualityTier::Preview, rendering::QualityTier::Realtime, rendering::QualityTier::High,
                            rendering::QualityTier::Offline}) {
        h.renderer.setQuality(tier);
        ladder[0].push_back(hp::renderAt(h.renderer, hp::grazingScene(stones, 1.0f, 0.045f, true, 22.0f, floorEye, floorTarget), 480, 270));
    }
    hp::savePng(dir / "05-quality-ladder.png", hp::grid(ladder));
}

TEST_CASE("Height map cost at 1080p: the scene pass with and without the march, per tier", "[.perf][height-maps]") {
    constexpr std::uint32_t kW = 1920;
    constexpr std::uint32_t kH = 1080;
    constexpr int kWarm = 15;
    constexpr int kMeasure = 40;
    const hp::Field stones = hp::cobbles(2048, 5);
    // A grazing view that the surface fills edge to edge (the worst case: every pixel marches, most at a flat angle).
    const glm::vec3 eye{0.0f, -1.3f, 0.5f};
    const glm::vec3 target{0.0f, 0.4f, 0.0f};
    const auto median = [](std::vector<double> v) {
        std::sort(v.begin(), v.end());
        return v.empty() ? -1.0 : v[v.size() / 2];
    };
    struct Arm {
        const char* name;
        rendering::QualityTier tier;
        bool height;
        bool shadow;
    };
    const Arm arms[] = {
        {"normal map only (realtime)", rendering::QualityTier::Realtime, false, true},
        {"realtime 12 + 6 shadow", rendering::QualityTier::Realtime, true, true},
        {"realtime 12, no shadow", rendering::QualityTier::Realtime, true, false},
        {"normal map only (high)", rendering::QualityTier::High, false, true},
        {"high 24 + 12 shadow", rendering::QualityTier::High, true, true},
        {"normal map only (offline)", rendering::QualityTier::Offline, false, true},
        {"offline 48 + 24 shadow", rendering::QualityTier::Offline, true, true},
    };
    // Three rounds, the arms in turn within each, and the least of each arm's three medians: the GPU's clocks and the
    // other passes drift over a run, and an arm measured once, at one end of it, carries that drift as its cost.
    Harness h;
    std::vector<double> best(std::size(arms), 1e9);
    for (int round = 0; round < 3; ++round) {
        for (std::size_t a = 0; a < std::size(arms); ++a) {
            const Arm& arm = arms[a];
            const scene::Scene s = hp::grazingScene(stones, 1.0f, 0.045f, arm.height, 22.0f, eye, target, 12.0f);
            h.renderer.setQuality(arm.tier);
            if (!arm.shadow) {
                auto q = h.renderer.qualitySettings();
                REQUIRE(rendering::SceneRenderer::setQualityArm(q, "noparallaxshadow"));
                h.renderer.setQualitySettings(q);
            }
            std::vector<double> scene;
            for (int i = 0; i < kWarm + kMeasure; ++i) {
                REQUIRE(h.renderer.renderToImage(s, hp::previewFrame(static_cast<std::uint64_t>(i)), kW, kH).has_value());
                if (i >= kWarm && h.renderer.timeline().msFor("scene") >= 0.0) {
                    scene.push_back(h.renderer.timeline().msFor("scene"));
                }
            }
            CHECK(!scene.empty());
            best[a] = std::min(best[a], median(scene));
        }
    }
    for (std::size_t a = 0; a < std::size(arms); ++a) {
        std::printf("[height-maps cost] %-30s scene pass %.3f ms (least of three medians of %d frames)\n", arms[a].name,
                    best[a], kMeasure);
    }
}
