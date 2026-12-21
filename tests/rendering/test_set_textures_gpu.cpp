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
#include "support/height_png.hpp"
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

// ---- ADR-3150: height maps on a terrain's ground and rock -----------------------------------------------------------
//
// A flat 40 m terrain (no noise layers, no features), its ground and rock drawn from generated maps. Every map is
// generated here. antiTiling 0 throughout, so a tile is the image read plainly and a half of it lands where the
// arithmetic says.

namespace {

void writeGrey(const fs::path& file, std::uint32_t w, std::uint32_t h, const std::function<std::uint8_t(std::uint32_t, std::uint32_t)>& v) {
    writeImage(file, w, h, [&](std::uint32_t x, std::uint32_t y) {
        const std::uint8_t g = v(x, y);
        return std::array<std::uint8_t, 3>{g, g, g};
    });
}

struct ReliefFixture {
    fs::path dir = testsupport::processTempDir() / "terrain_relief_gpu";
    assets::AssetRegistry registry{dir};
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<scene::Composition> comp;

    // `maps` is the terrain's materialTextures; `camera` the scene's camera block; `sun` adds a grazing key light.
    ReliefFixture(const nlohmann::json& maps, const nlohmann::json& camera, bool sun = false) {
        fs::create_directories(dir / "art");
        writeImage(dir / "art/green.png", 8, 8, [](std::uint32_t, std::uint32_t) { return std::array<std::uint8_t, 3>{30, 170, 40}; });
        writeImage(dir / "art/red.png", 8, 8, [](std::uint32_t, std::uint32_t) { return std::array<std::uint8_t, 3>{210, 40, 30}; });
        writeImage(dir / "art/grey.png", 8, 8, [](std::uint32_t, std::uint32_t) { return std::array<std::uint8_t, 3>{170, 170, 170}; });
        // near half (rows < 32: v in [0, 0.5), z in [0, half a tile)) green, far half red; at a 40 m tile the only edge
        // in view is z = 0 (the tile's seams are the terrain's edges)
        writeImage(dir / "art/split.png", 64, 64, [](std::uint32_t, std::uint32_t y) {
            return y < 32 ? std::array<std::uint8_t, 3>{30, 200, 30} : std::array<std::uint8_t, 3>{220, 30, 30};
        });
        writeGrey(dir / "art/mid.png", 8, 8, [](std::uint32_t, std::uint32_t) { return std::uint8_t{128}; });
        writeGrey(dir / "art/black.png", 8, 8, [](std::uint32_t, std::uint32_t) { return std::uint8_t{0}; });
        // white on the image's left half (u in [0, 0.5): x > 0 for a 40 m tile centred on the origin), black on its right
        writeGrey(dir / "art/halves.png", 8, 8, [](std::uint32_t x, std::uint32_t) { return x < 4 ? std::uint8_t{255} : std::uint8_t{0}; });
        // ridges across the view: every 16 rows a smooth rise towards +z and a sharp drop, so the sun (from -z) meets each
        // ridge's wall and the hollow beyond it lies in its shadow
        writeGrey(dir / "art/ridges.png", 64, 256, [](std::uint32_t, std::uint32_t y) { return static_cast<std::uint8_t>((y % 16) * 255 / 15); });
        // the same at the colour map's size, so the composite keeps the colour's own texels (a larger height map would
        // resample the colour to its size)
        writeGrey(dir / "art/ridges64.png", 64, 64, [](std::uint32_t, std::uint32_t y) { return static_cast<std::uint8_t>((y % 16) * 255 / 15); });
        const nlohmann::json world{{"name", "flat"}, {"size", {40, 40}}, {"layers", nlohmann::json::array()},
                                   {"features", nlohmann::json::array()}};
        nlohmann::json terrain{{"name", "ground"}, {"kind", "terrain"}, {"world", world},
                               {"terrain", {{"chunkSize", 20.0}, {"resolution", 16}, {"lodLevels", 1}}},
                               {"position", {0.0, 0.0, 0.0}}, {"materialTextures", maps}};
        nlohmann::json document{{"format", "avgen-scene"},
                                {"version", 1},
                                {"name", "terrain-relief"},
                                {"camera", camera},
                                {"environment", {{"background", {0.0, 0.0, 0.0}}, {"intensity", 1.0}}},
                                {"nodes", {terrain}}};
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
};

const nlohmann::json kTopDown{{"mode", 1}, {"position", {0.0, 40.0, 0.01}}, {"target", {0.0, 0.0, 0.0}}, {"fov", 45.0}};
const nlohmann::json kLow{{"mode", 1}, {"position", {0.0, 1.2, 3.0}}, {"target", {0.0, 0.0, 0.0}}, {"fov", 45.0}};

nlohmann::json set(const char* colour, const char* height, double depth, double tile = 40.0) {
    nlohmann::json s{{"baseColor", {{"asset", colour}}}, {"tileMetres", tile}, {"antiTiling", 0.0}};
    if (height != nullptr) {
        s["height"] = {{"asset", height}};
        s["heightDepth"] = depth;
    }
    return s;
}

} // namespace

TEST_CASE("A terrain's rock shows where its height map stands above the ground's, not only where the slope says",
          "[gpu][terrain][material-textures][height-maps]") {
    Harness h;
    // On flat ground with cover 0.5 the rock mask is a half everywhere: without height maps that is an even mix; with
    // them, rock (red) takes the half of the ground where its map is white (x > 0) and the ground (green) the half
    // where it is black (x < 0), the ground's own map being mid-grey.
    const auto blockOf = [](bool heights, double cover) {
        nlohmann::json rock = set("art/red.png", heights ? "art/halves.png" : nullptr, 0.0);
        rock["cover"] = cover;
        return nlohmann::json{{"ground", set("art/green.png", heights ? "art/mid.png" : nullptr, 0.0)}, {"rock", rock}};
    };
    gpu::Image8 mixed;
    gpu::Image8 byHeight;
    gpu::Image8 flatNoCover;
    scene::Camera camera;
    {
        ReliefFixture f(blockOf(false, 0.5), kTopDown);
        camera = f.comp->scene().camera;
        mixed = h.render(f.comp->scene());
    }
    {
        ReliefFixture f(blockOf(true, 0.5), kTopDown);
        byHeight = h.render(f.comp->scene());
    }
    {
        ReliefFixture f(blockOf(true, 0.0), kTopDown);
        flatNoCover = h.render(f.comp->scene());
    }
    const Rect east = screenRect(camera, {4.0f, 0.0f, -8.0f}, {14.0f, 0.0f, 8.0f}, 2.0f);
    const Rect west = screenRect(camera, {-14.0f, 0.0f, -8.0f}, {-4.0f, 0.0f, 8.0f}, 2.0f);
    const glm::vec3 me = meanRgb(mixed, east), mw = meanRgb(mixed, west);
    const glm::vec3 he = meanRgb(byHeight, east), hw = meanRgb(byHeight, west);
    const glm::vec3 fe = meanRgb(flatNoCover, east), fw = meanRgb(flatNoCover, west);
    INFO("mix: east " << me.x << "," << me.y << " west " << mw.x << "," << mw.y);
    INFO("by height: east " << he.x << "," << he.y << " west " << hw.x << "," << hw.y);
    INFO("no cover: east " << fe.x << "," << fe.y << " west " << fw.x << "," << fw.y);
    // without heights, both halves are the same even mix of the two
    CHECK(std::abs(me.x - mw.x) < 3.0f);
    CHECK(std::abs(me.y - mw.y) < 3.0f);
    // with heights, rock where the rock map is high, ground where it is low
    CHECK(he.x > 2.0f * he.y);
    CHECK(hw.y > 2.0f * hw.x);
    // and with no cover, flat ground is all ground whatever the heights say: rock comes in only through the mask
    CHECK(fe.y > 2.0f * fe.x);
    CHECK(fw.y > 2.0f * fw.x);
}

TEST_CASE("A terrain's relief sinks its ground by its depth: a colour edge moves where the geometry says",
          "[gpu][terrain][material-textures][height-maps]") {
    Harness h;
    // The ground's map black everywhere: the whole ground sits heightDepth below the mesh, so the red-green edge at z = 0
    // is seen through it where the ray to it crosses y = 0: z0 = d x 3 / (1.2 + d), from a camera at (0, 1.2, 3).
    constexpr float kDepth = 0.2f;
    gpu::Image8 flat;
    gpu::Image8 sunk;
    scene::Camera camera;
    h.renderer.setQuality(rendering::QualityTier::High); // the first tier that marches a terrain
    {
        ReliefFixture f(nlohmann::json{{"ground", set("art/split.png", nullptr, 0.0)}}, kLow);
        camera = f.comp->scene().camera;
        flat = h.render(f.comp->scene());
    }
    {
        ReliefFixture f(nlohmann::json{{"ground", set("art/split.png", "art/black.png", kDepth)}}, kLow);
        sunk = h.render(f.comp->scene());
    }
    const float flatRow = redGreenBoundary(flat);
    const float sunkRow = redGreenBoundary(sunk);
    const float expectedFlat = projectToPixel(camera, {0.0f, 0.0f, 0.0f}).y;
    const float expectedSunk = projectToPixel(camera, {0.0f, 0.0f, kDepth * 3.0f / (1.2f + kDepth)}).y;
    INFO("flat edge row " << flatRow << " (expected " << expectedFlat << "), sunk edge row " << sunkRow << " (expected "
                          << expectedSunk << ")");
    REQUIRE(flatRow > 0.0f);
    REQUIRE(sunkRow > 0.0f);
    CHECK(std::abs(flatRow - expectedFlat) <= 1.5f);
    CHECK(std::abs(sunkRow - expectedSunk) <= 2.0f);
    CHECK(sunkRow - flatRow > 8.0f);
}

TEST_CASE("A terrain's relief draws exactly flat where it must: depth 0, the march off, Realtime and Preview",
          "[gpu][terrain][material-textures][height-maps]") {
    Harness h;
    h.renderer.setQuality(rendering::QualityTier::High);
    const nlohmann::json deep{{"ground", set("art/split.png", "art/ridges64.png", 0.12, 8.0)}};
    const nlohmann::json zero{{"ground", set("art/split.png", "art/ridges64.png", 0.0, 8.0)}};
    const nlohmann::json none{{"ground", set("art/split.png", nullptr, 0.0, 8.0)}};
    std::uint64_t deepHash = 0;
    std::uint64_t zeroHash = 0;
    std::uint64_t noneHash = 0;
    {
        ReliefFixture f(deep, kLow, true);
        deepHash = gpu::hashImage(h.render(f.comp->scene()));
        auto q = h.renderer.qualitySettings();
        REQUIRE(rendering::SceneRenderer::setQualityArm(q, "norelief"));
        h.renderer.setQualitySettings(q);
        zeroHash = gpu::hashImage(h.render(f.comp->scene())); // the march turned off
        h.renderer.setQuality(rendering::QualityTier::High);
    }
    {
        ReliefFixture f(zero, kLow, true);
        CHECK(gpu::hashImage(h.render(f.comp->scene())) == zeroHash); // a depth of 0 is the march off, exactly
    }
    {
        ReliefFixture f(none, kLow, true);
        noneHash = gpu::hashImage(h.render(f.comp->scene()));
    }
    CHECK(deepHash != zeroHash); // the relief is drawn
    CHECK(zeroHash == noneHash); // a ground alone has nothing to blend: unmarched, its height map changes nothing
    for (const auto tier : {rendering::QualityTier::Realtime, rendering::QualityTier::Preview}) { // neither marches
        h.renderer.setQuality(tier);
        std::uint64_t tierNone = 0;
        {
            ReliefFixture f(none, kLow, true);
            tierNone = gpu::hashImage(h.render(f.comp->scene()));
        }
        ReliefFixture f(deep, kLow, true);
        CHECK(gpu::hashImage(h.render(f.comp->scene())) == tierNone);
    }
    h.renderer.setQuality(rendering::QualityTier::Preview);
    std::uint64_t previewNone = 0;
    {
        ReliefFixture f(none, kLow, true);
        previewNone = gpu::hashImage(h.render(f.comp->scene()));
    }
    {
        ReliefFixture f(deep, kLow, true);
        CHECK(gpu::hashImage(h.render(f.comp->scene())) == previewNone); // Preview does not march
    }
}

TEST_CASE("A terrain's relief shadows its own grooves, the Draft view turns it down, and a cold renderer draws the same",
          "[gpu][terrain][material-textures][height-maps][draft]") {
    // 12 cm, so the relief spans enough of this small frame's pixels to be drawn in full where it is measured
    const nlohmann::json ridged{{"ground", set("art/grey.png", "art/ridges.png", 0.12, 4.0)}};
    Harness h;
    h.renderer.setQuality(rendering::QualityTier::Offline); // 24 steps and 12 to the sun
    gpu::Image8 full;
    gpu::Image8 unshadowed;
    gpu::Image8 draft;
    gpu::Image8 draftFull;
    scene::Camera camera;
    {
        ReliefFixture f(ridged, kLow, true);
        camera = f.comp->scene().camera;
        full = h.render(f.comp->scene());
        {
            Harness again; // cold: nothing carried between frames
            again.renderer.setQuality(rendering::QualityTier::Offline);
            CHECK(gpu::hashImage(again.render(f.comp->scene())) == gpu::hashImage(full));
        }
        // Draft: the march at most 4 steps and no shadow; asked back to Full for height maps, the frame is Full's march
        rendering::DraftRequest request;
        request.mode = rendering::ViewMode::Draft;
        CHECK(h.renderer.setDraft(request).empty());
        CHECK(h.renderer.effectiveQualitySettings().reliefSteps <= 4u);
        CHECK(h.renderer.effectiveQualitySettings().reliefShadowSteps == 0u);
        CHECK(h.renderer.effectiveQualitySettings().parallaxShadowSteps == 0u);
        bool listed = false;
        for (const auto& row : h.renderer.draftState(f.comp->scene())) {
            listed = listed || (row.feature == "heightMaps" && row.treatment == rendering::DraftTreatment::Reduced);
        }
        CHECK(listed); // the badge says so
        draft = h.render(f.comp->scene());
        request.overrides = {{"heightMaps", rendering::DraftTreatment::Full}};
        CHECK(h.renderer.setDraft(request).empty());
        CHECK(h.renderer.effectiveQualitySettings().reliefSteps == 24u);
        draftFull = h.render(f.comp->scene());
        h.renderer.setDraft(rendering::DraftRequest{});
        CHECK(gpu::hashImage(h.render(f.comp->scene())) == gpu::hashImage(full)); // back in Full: the same frame
        auto q = h.renderer.qualitySettings();
        REQUIRE(rendering::SceneRenderer::setQualityArm(q, "noreliefshadow"));
        h.renderer.setQualitySettings(q);
        unshadowed = h.render(f.comp->scene());
    }
    CHECK(gpu::hashImage(draft) != gpu::hashImage(draftFull)); // Draft turned the march down
    const Rect middle = screenRect(camera, {-1.0f, 0.0f, -1.0f}, {1.0f, 0.0f, 1.0f}, 2.0f);
    const double lit = meanLuma(unshadowed, middle);
    const double dark = meanLuma(full, middle);
    INFO("mean luma without self-shadowing " << lit << ", with " << dark);
    CHECK(lit > 20.0);
    CHECK(dark < 0.95 * lit);
    // Draft's frame has no self-shadowing: it is brighter in the grooves than Full's march
    CHECK(meanLuma(draft, middle) > dark);
}

// ---- ADR-3150: previews and the cost at 1080p (hidden: run by name) ----------------------------------------------
//
//   AVGEN_HEIGHT_PREVIEW_DIR=<folder> avgen_render_tests "[.terrain-relief-preview]"
//   avgen_render_tests "[.perf][terrain-relief]"
//
// Every map is generated here: a forest floor (moss and leaf litter in soft lumps) and stones (hp::cobbles), each with a
// normal map from its own height, so "before" is the same ground drawn as it was before height maps: rock by slope
// alone, and the relief by its normal maps.

namespace {

namespace tr {

hp::Field forestFloor(std::uint32_t size) {
    hp::Field f;
    f.size = size;
    f.height.resize(static_cast<std::size_t>(size) * size);
    f.albedo.resize(f.height.size());
    const auto tiled = [](float x, float y, float period, int seed) { // value noise that wraps every `period`
        const auto wrap = [period](float v) { return v - std::floor(v / period) * period; };
        const float fx = wrap(x), fy = wrap(y);
        const int xi = static_cast<int>(std::floor(fx)), yi = static_cast<int>(std::floor(fy));
        const int p = static_cast<int>(period);
        const float tx = fx - static_cast<float>(xi), ty = fy - static_cast<float>(yi);
        const float sx = tx * tx * (3.0f - 2.0f * tx), sy = ty * ty * (3.0f - 2.0f * ty);
        const auto h = [&](int i, int j) { return hp::hash(((i % p) + p) % p, ((j % p) + p) % p, seed); };
        const float a = h(xi, yi), b = h(xi + 1, yi), c = h(xi, yi + 1), d = h(xi + 1, yi + 1);
        return (a + (b - a) * sx) + ((c + (d - c) * sx) - (a + (b - a) * sx)) * sy;
    };
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(size);
            const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(size);
            const float lumps = 0.55f * tiled(u * 6.0f, v * 6.0f, 6.0f, 11) + 0.3f * tiled(u * 17.0f, v * 17.0f, 17.0f, 12) +
                                0.15f * tiled(u * 53.0f, v * 53.0f, 53.0f, 13);
            const float moss = std::clamp((tiled(u * 4.0f, v * 4.0f, 4.0f, 21) - 0.35f) * 3.0f, 0.0f, 1.0f);
            const float leaf = tiled(u * 31.0f, v * 31.0f, 31.0f, 22);
            const std::size_t k = static_cast<std::size_t>(y) * size + x;
            f.height[k] = std::clamp(lumps * (0.7f + 0.3f * moss), 0.0f, 1.0f);
            const glm::vec3 litter = glm::mix(glm::vec3(0.20f, 0.12f, 0.06f), glm::vec3(0.36f, 0.22f, 0.10f), leaf);
            const glm::vec3 green = glm::mix(glm::vec3(0.07f, 0.13f, 0.04f), glm::vec3(0.16f, 0.24f, 0.07f), leaf);
            f.albedo[k] = glm::mix(litter, green, moss) * (0.75f + 0.35f * f.height[k]);
        }
    }
    return f;
}

void writeField(const fs::path& dir, const std::string& name, const hp::Field& f, float tileMetres, float depth) {
    const std::uint32_t n = f.size;
    const auto at = [&](int x, int y) {
        const int wx = ((x % static_cast<int>(n)) + static_cast<int>(n)) % static_cast<int>(n);
        const int wy = ((y % static_cast<int>(n)) + static_cast<int>(n)) % static_cast<int>(n);
        return f.height[static_cast<std::size_t>(wy) * n + static_cast<std::size_t>(wx)];
    };
    const float texel = tileMetres / static_cast<float>(n);
    std::vector<std::uint8_t> colour, normal, height;
    for (std::uint32_t y = 0; y < n; ++y) {
        for (std::uint32_t x = 0; x < n; ++x) {
            const std::size_t k = static_cast<std::size_t>(y) * n + x;
            const glm::vec3 c = glm::clamp(f.albedo[k], glm::vec3(0.0f), glm::vec3(1.0f));
            for (const float ch : {c.x, c.y, c.z}) {
                colour.push_back(static_cast<std::uint8_t>(std::lround(hp::srgbEncode(ch) * 255.0f)));
            }
            colour.push_back(255);
            const float dhdu = (at(static_cast<int>(x) + 1, static_cast<int>(y)) - at(static_cast<int>(x) - 1, static_cast<int>(y))) * depth / (2.0f * texel);
            const float dhdv = (at(static_cast<int>(x), static_cast<int>(y) + 1) - at(static_cast<int>(x), static_cast<int>(y) - 1)) * depth / (2.0f * texel);
            const glm::vec3 nrm = glm::normalize(glm::vec3(-dhdu, -dhdv, 1.0f)) * 0.5f + 0.5f;
            for (const float ch : {nrm.x, nrm.y, nrm.z}) {
                normal.push_back(static_cast<std::uint8_t>(std::lround(ch * 255.0f)));
            }
            normal.push_back(255);
            const auto g = static_cast<std::uint8_t>(std::lround(f.height[k] * 255.0f));
            height.insert(height.end(), {g, g, g, std::uint8_t{255}});
        }
    }
    REQUIRE(assets::writePng(dir / (name + "_baseColor.png"), n, n, colour).has_value());
    REQUIRE(assets::writePng(dir / (name + "_normal.png"), n, n, normal).has_value());
    REQUIRE(assets::writePng(dir / (name + "_height.png"), n, n, height).has_value());
}

struct Maps {
    fs::path dir = testsupport::processTempDir() / "terrain_relief_preview";
    explicit Maps(std::uint32_t size) {
        fs::create_directories(dir / "art");
        writeField(dir / "art", "floor", forestFloor(size), 2.0f, 0.03f);
        hp::Field stones = hp::cobbles(size, 5);
        for (glm::vec3& c : stones.albedo) {
            c *= 0.55f; // weathered stone, not paving
        }
        writeField(dir / "art", "stones", stones, 1.5f, 0.08f);
        // a 60 m world with a hill rising to 14 m on its far side: slopes from flat to about 30 degrees
        testsupport::writeHeightPng16(dir / "art/slope.png", 128, 128, [](std::uint32_t x, std::uint32_t y) {
            const double u = static_cast<double>(x) / 127.0 - 0.5;
            const double v = static_cast<double>(y) / 127.0;
            const double ridge = std::clamp((0.62 - v) / 0.45, 0.0, 1.0);
            return ridge * ridge * (3.0 - 2.0 * ridge) * (0.85 + 0.15 * std::cos(u * 9.0));
        });
    }
};

// The terrain's materialTextures: `after` adds the height maps, their depths and the cover.
nlohmann::json floorMaps(bool after, double cover, bool slopes = false) {
    nlohmann::json ground{{"baseColor", {{"asset", "art/floor_baseColor.png"}}}, {"normal", {{"asset", "art/floor_normal.png"}}},
                          {"tileMetres", 2.0}};
    nlohmann::json rock{{"baseColor", {{"asset", "art/stones_baseColor.png"}}}, {"normal", {{"asset", "art/stones_normal.png"}}},
                        {"tileMetres", 1.5}};
    if (slopes) {
        rock["slope"] = {0.02, 0.12}; // the hill's own range of steepness (1 - normal.y), so rock climbs it
    }
    if (after) {
        ground["height"] = {{"asset", "art/floor_height.png"}};
        ground["heightDepth"] = 0.03;
        rock["height"] = {{"asset", "art/stones_height.png"}};
        rock["heightDepth"] = 0.08;
        rock["cover"] = cover;
        rock["blendSoftness"] = 0.12;
    }
    return nlohmann::json{{"ground", ground}, {"rock", rock}};
}

struct Ground {
    assets::AssetRegistry registry;
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<scene::Composition> comp;
    Ground(const fs::path& dir, const nlohmann::json& maps, bool slope, glm::vec3 eye, glm::vec3 target, float sunElevation,
           float size = 60.0f)
        : registry(dir) {
        nlohmann::json world{{"name", "floor"}, {"size", {size, size}}, {"layers", nlohmann::json::array()},
                             {"features", nlohmann::json::array()}};
        if (slope) {
            world["heightImage"] = "art/slope.png";
            world["imageHeight"] = 14.0;
            world["imageBlend"] = 1.0;
        }
        const nlohmann::json terrain{{"name", "ground"}, {"kind", "terrain"}, {"world", world},
                                     {"terrain", {{"chunkSize", size / 2.0f}, {"resolution", 96}, {"lodLevels", 1}}},
                                     {"materialTextures", maps}};
        const float el = glm::radians(sunElevation);
        // from the far side (grazing across the floor towards the camera), or for a slope facing the camera, from the front
        const float facing = slope ? 1.0f : -1.0f;
        const glm::vec3 toSun = glm::normalize(glm::vec3(-0.5f * std::cos(el), std::sin(el), facing * 0.85f * std::cos(el)));
        const nlohmann::json document{
            {"format", "avgen-scene"},
            {"version", 1},
            {"name", "forest-floor"},
            {"camera", {{"mode", 1}, {"position", {eye.x, eye.y, eye.z}}, {"target", {target.x, target.y, target.z}}, {"fov", 50.0}}},
            {"environment", {{"background", {0.35, 0.42, 0.5}}, {"intensity", 0.6}}},
            {"lights", {{{"name", "sun"}, {"type", "directional"}, {"direction", {-toSun.x, -toSun.y, -toSun.z}},
                         {"intensity", 4.0}, {"color", {1.0, 0.93, 0.82}}}}},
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

} // namespace tr

} // namespace

TEST_CASE("Terrain height map previews: forest floor and rocky slope, before and after, and grazing light",
          "[.terrain-relief-preview]") {
    const char* out = std::getenv("AVGEN_HEIGHT_PREVIEW_DIR");
    if (out == nullptr) {
        SKIP("set AVGEN_HEIGHT_PREVIEW_DIR");
    }
    const fs::path dir(out);
    fs::create_directories(dir);
    const tr::Maps maps(1024);
    Harness h;
    h.renderer.setQuality(rendering::QualityTier::Offline);
    const glm::vec3 floorEye{0.0f, 1.1f, 4.0f};
    const glm::vec3 floorTarget{0.0f, 0.0f, -1.5f};
    const glm::vec3 slopeEye{2.0f, 4.0f, 26.0f};
    const glm::vec3 slopeTarget{0.0f, 4.0f, 2.0f};
    for (const bool after : {false, true}) {
        const std::string tag = after ? "after" : "before";
        {
            tr::Ground g(maps.dir, tr::floorMaps(after, 0.25), false, floorEye, floorTarget, 24.0f);
            hp::savePng(dir / ("06-forest-floor-" + tag + ".png"), hp::renderAt(h.renderer, g.comp->scene(), 1280, 720));
        }
        {
            tr::Ground g(maps.dir, tr::floorMaps(after, 0.0, true), true, slopeEye, slopeTarget, 30.0f);
            hp::savePng(dir / ("07-rocky-slope-" + tag + ".png"), hp::renderAt(h.renderer, g.comp->scene(), 1280, 720));
        }
    }
    // the strip: sun at 5, 15, 30 and 60 degrees; top row the height blend alone (not marched), bottom row marched
    std::vector<std::vector<gpu::Image8>> rows(2);
    for (int row = 0; row < 2; ++row) {
        for (const float el : {5.0f, 15.0f, 30.0f, 60.0f}) {
            h.renderer.setQuality(rendering::QualityTier::Offline);
            if (row == 0) {
                auto q = h.renderer.qualitySettings();
                REQUIRE(rendering::SceneRenderer::setQualityArm(q, "norelief"));
                h.renderer.setQualitySettings(q);
            }
            tr::Ground g(maps.dir, tr::floorMaps(true, 0.25), false, floorEye, floorTarget, el);
            rows[static_cast<std::size_t>(row)].push_back(hp::renderAt(h.renderer, g.comp->scene(), 480, 270));
        }
    }
    hp::savePng(dir / "08-grazing-light-strip.png", hp::grid(rows));
    // the ladder: Preview (blend only), Realtime, High, Offline, and the Draft view at Realtime
    std::vector<std::vector<gpu::Image8>> ladder(1);
    for (const auto tier : {rendering::QualityTier::Preview, rendering::QualityTier::Realtime, rendering::QualityTier::High,
                            rendering::QualityTier::Offline}) {
        h.renderer.setQuality(tier);
        tr::Ground g(maps.dir, tr::floorMaps(true, 0.25), false, floorEye, floorTarget, 15.0f);
        ladder[0].push_back(hp::renderAt(h.renderer, g.comp->scene(), 480, 270));
    }
    hp::savePng(dir / "09-terrain-quality-ladder.png", hp::grid(ladder));
}

TEST_CASE("Terrain relief cost at 1080p: the scene pass with and without, per tier", "[.perf][terrain-relief]") {
    constexpr std::uint32_t kW = 1920;
    constexpr std::uint32_t kH = 1080;
    constexpr int kWarm = 15;
    constexpr int kMeasure = 40;
    const tr::Maps maps(2048);
    const auto median = [](std::vector<double> v) {
        std::sort(v.begin(), v.end());
        return v.empty() ? -1.0 : v[v.size() / 2];
    };
    // Two views of a 200 m forest floor: walking (eye 1.7 m, the ground the lower 60 percent of the frame) and looking
    // down at the ground ahead (it fills the frame: every pixel near enough to march).
    struct View {
        const char* name;
        glm::vec3 eye, target;
    };
    const View views[] = {{"walk", {0.0f, 1.7f, 0.0f}, {0.0f, 1.0f, -10.0f}}, {"fill", {0.0f, 1.7f, 0.0f}, {0.0f, 0.0f, -2.5f}}};
    struct Arm {
        const char* name;
        rendering::QualityTier tier;
        bool heights;
        const char* arm; // a quality arm, or null
        std::uint32_t steps = 0; // > 0: march this many steps (unshadowed) whatever the tier says
    };
    const Arm arms[] = {
        {"realtime, no height maps", rendering::QualityTier::Realtime, false, nullptr},
        {"realtime (blend only)", rendering::QualityTier::Realtime, true, nullptr},
        {"realtime + a 4-step march", rendering::QualityTier::Realtime, true, nullptr, 4},
        {"high, no height maps", rendering::QualityTier::High, false, nullptr},
        {"high, marched, no shadow", rendering::QualityTier::High, true, "noreliefshadow"},
        {"high, marched + shadow", rendering::QualityTier::High, true, nullptr},
        {"offline, no height maps", rendering::QualityTier::Offline, false, nullptr},
        {"offline, marched + shadow", rendering::QualityTier::Offline, true, nullptr},
    };
    Harness h;
    for (const View& view : views) {
        std::vector<double> best(std::size(arms), 1e9);
        for (int round = 0; round < 3; ++round) {
            for (std::size_t a = 0; a < std::size(arms); ++a) {
                const Arm& arm = arms[a];
                tr::Ground g(maps.dir, tr::floorMaps(arm.heights, 0.25), false, view.eye, view.target, 24.0f, 200.0f);
                h.renderer.setQuality(arm.tier);
                if (arm.arm != nullptr || arm.steps > 0) {
                    auto q = h.renderer.qualitySettings();
                    if (arm.arm != nullptr) {
                        REQUIRE(rendering::SceneRenderer::setQualityArm(q, arm.arm));
                    }
                    if (arm.steps > 0) {
                        q.reliefSteps = arm.steps;
                        q.reliefShadowSteps = 0;
                    }
                    h.renderer.setQualitySettings(q);
                }
                std::vector<double> scene;
                for (int i = 0; i < kWarm + kMeasure; ++i) {
                    REQUIRE(h.renderer.renderToImage(g.comp->scene(), hp::previewFrame(static_cast<std::uint64_t>(i)), kW, kH).has_value());
                    if (i >= kWarm && h.renderer.timeline().msFor("scene") >= 0.0) {
                        scene.push_back(h.renderer.timeline().msFor("scene"));
                    }
                }
                CHECK(!scene.empty());
                best[a] = std::min(best[a], median(scene));
            }
        }
        for (std::size_t a = 0; a < std::size(arms); ++a) {
            std::printf("[terrain-relief cost] %-5s %-28s scene pass %.3f ms (least of three medians of %d frames)\n", view.name,
                        arms[a].name, best[a], kMeasure);
        }
    }
}
