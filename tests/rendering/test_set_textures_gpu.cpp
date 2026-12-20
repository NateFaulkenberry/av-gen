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
#include "rendering/scene_renderer.hpp"
#include "scene/composition.hpp"
#include "scene/scene.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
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
