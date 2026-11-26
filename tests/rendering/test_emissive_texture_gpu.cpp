// ADR-2177 on pixels: a glTF emissive texture renders, as glTF defines it (texture x factor x strength),
// and a node's `emissiveBoost` moves the light it gives -- on the emitter's pixels and nowhere else.
//
// The fixture is two flat glTF quads side by side, facing the camera: the emitter, whose emissive texture
// is white on its left half and black on its right (factor 1, strength 2, nearest filtering, so the edge
// between them is one texel line), and a dull neighbour with no emission at all. The checks:
//
//   * the emission target (the AOV that holds exactly what a surface emits) is bright on the texture's
//     white half, zero on its black half, and zero on the neighbour;
//   * at emissiveBoost 8 against 1, the emission target changes on the white half by 8x and on no other
//     pixel; the finished frame changes, and with the post chain off (no bloom to spread the light) every
//     changed pixel is on the white half.
//
// With AVGEN_EMISSIVE_DUMP=<dir> every frame is written as a PNG for a person to look at.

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
#include <cstdlib>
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
    gpu::Image8 emission(const scene::Scene& s, float scale) {
        renderer.setAuxDebugView(rendering::AuxDebugView::Emission);
        renderer.setAuxDebugScale(scale);
        gpu::Image8 img = render(s);
        renderer.setAuxDebugView(rendering::AuxDebugView::None);
        return img;
    }
};

void dump(const gpu::Image8& image, const std::string& name) {
    const char* dir = std::getenv("AVGEN_EMISSIVE_DUMP");
    if (dir == nullptr || dir[0] == '\0') {
        return;
    }
    static_cast<void>(assets::writePng(fs::path(dir) / (name + ".png"), image.width, image.height, image.rgba));
}

glm::vec2 project(const scene::Camera& camera, const glm::vec3& p) {
    const glm::mat4 vp = camera.projection(static_cast<float>(kWidth) / static_cast<float>(kHeight)) * camera.view();
    const glm::vec4 c = vp * glm::vec4(p, 1.0f);
    const glm::vec2 ndc = glm::vec2(c) / c.w;
    return {(ndc.x * 0.5f + 0.5f) * static_cast<float>(kWidth), (0.5f - ndc.y * 0.5f) * static_cast<float>(kHeight)};
}

// A screen rectangle, from two world corners, shrunk by `inset` pixels on every side (negative grows it).
struct Rect {
    float x0, y0, x1, y1;
    [[nodiscard]] bool contains(std::uint32_t x, std::uint32_t y) const {
        const float fx = static_cast<float>(x) + 0.5f;
        const float fy = static_cast<float>(y) + 0.5f;
        return fx >= x0 && fx < x1 && fy >= y0 && fy < y1;
    }
};
Rect screenRect(const scene::Camera& camera, glm::vec3 a, glm::vec3 b, float inset) {
    const glm::vec2 pa = project(camera, a);
    const glm::vec2 pb = project(camera, b);
    return {std::min(pa.x, pb.x) + inset, std::min(pa.y, pb.y) + inset, std::max(pa.x, pb.x) - inset,
            std::max(pa.y, pb.y) - inset};
}

int pixelDelta(const gpu::Image8& a, const gpu::Image8& b, std::uint32_t x, std::uint32_t y) {
    const std::uint8_t* p = a.pixel(x, y);
    const std::uint8_t* q = b.pixel(x, y);
    return std::abs(p[0] - q[0]) + std::abs(p[1] - q[1]) + std::abs(p[2] - q[2]);
}

double meanIn(const gpu::Image8& img, const Rect& r) {
    double sum = 0.0;
    std::size_t n = 0;
    for (std::uint32_t y = 0; y < img.height; ++y) {
        for (std::uint32_t x = 0; x < img.width; ++x) {
            if (r.contains(x, y)) {
                const std::uint8_t* p = img.pixel(x, y);
                sum += p[0] + p[1] + p[2];
                ++n;
            }
        }
    }
    REQUIRE(n > 100);
    return sum / static_cast<double>(n);
}

// A 4x4 texture, white in its left two columns and black in its right two.
testsupport::GlbTexture halfWhite() {
    testsupport::GlbTexture t;
    t.width = 4;
    t.height = 4;
    t.nearest = true;
    for (std::uint32_t y = 0; y < 4; ++y) {
        for (std::uint32_t x = 0; x < 4; ++x) {
            const std::uint8_t v = x < 2 ? 255 : 0;
            t.rgba.insert(t.rgba.end(), {v, v, v, 255});
        }
    }
    return t;
}

struct Fixture {
    fs::path emitterGlb;
    fs::path dullGlb;
    assets::AssetRegistry registry{testsupport::processTempDir()};
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<scene::Composition> comp;

    Fixture() {
        testsupport::GlbMesh emitter;
        emitter.node = "emitter";
        emitter.material = "emitter_mat";
        emitter.color = glm::vec3(0.02f);
        emitter.roughness = 0.9f;
        testsupport::appendPlane(emitter, {-1.0f, -1.0f}, {1.0f, 1.0f}, 0.0f);
        emitter.emissive = glm::vec3(1.0f);
        emitter.emissiveStrength = 2.0f;
        emitter.emissiveTexture = halfWhite();
        testsupport::GlbMesh dull = emitter;
        dull.node = "dull";
        dull.material = "dull_mat";
        dull.emissive = glm::vec3(0.0f);
        dull.emissiveStrength = 1.0f;
        dull.emissiveTexture = {};
        emitterGlb = testsupport::writeMeshesGlb("emissive_texture_gpu_emitter", std::vector{emitter});
        dullGlb = testsupport::writeMeshesGlb("emissive_texture_gpu_dull", std::vector{dull});
        // The quads lie in XZ facing +Y; a quarter turn about X stands them up facing the camera on +Z.
        const auto node = [](const char* name, const fs::path& file, float x) {
            return nlohmann::json{{"name", name},
                                  {"kind", "gltf"},
                                  {"asset", file.filename().string()},
                                  {"position", {x, 0.0, 0.0}},
                                  {"rotation", {90.0, 0.0, 0.0}}};
        };
        const nlohmann::json document{
            {"format", "avgen-scene"},
            {"version", 1},
            {"name", "emissive-texture"},
            {"camera", {{"mode", 1}, {"position", {0.0, 0.0, 6.0}}, {"target", {0.0, 0.0, 0.0}}, {"fov", 45.0}}},
            {"environment", {{"background", {0.0, 0.0, 0.0}}, {"intensity", 0.0}}},
            {"nodes", {node("emitter", emitterGlb, -1.3f), node("dull", dullGlb, 1.3f)}}};
        auto loaded = scene::Composition::fromJson(document, registry);
        if (!loaded) {
            FAIL(loaded.error().message);
        }
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        frame();
    }
    ~Fixture() {
        comp.reset();
        fs::remove(emitterGlb);
        fs::remove(dullGlb);
    }
    void frame() {
        params.resetFinals();
        FrameTime t{};
        t.renderTime = 1.0;
        comp->update(t);
    }
    void boost(float value) {
        auto* p = params.findAs<float>("nodes/emitter/emissiveBoost");
        REQUIRE(p != nullptr);
        p->setBase(value);
        frame();
    }
};

} // namespace

TEST_CASE("A glTF emissive texture renders as texture x factor x strength, and emissiveBoost moves only its pixels",
          "[gpu][emission][emissive][adr2177]") {
    Harness h;
    Fixture f;
    const scene::Scene& s = f.comp->scene();
    // The node is rotated a quarter turn about X, so the quad's (x, z) corners stand at (x, -z) in y.
    // Inset two pixels from every edge, so a rasterisation or filtering difference at an edge cannot count.
    const Rect white = screenRect(s.camera, {-2.3f, 1.0f, 0.0f}, {-1.3f, -1.0f, 0.0f}, 2.0f);
    const Rect black = screenRect(s.camera, {-1.3f, 1.0f, 0.0f}, {-0.3f, -1.0f, 0.0f}, 2.0f);
    const Rect dull = screenRect(s.camera, {0.3f, 1.0f, 0.0f}, {2.3f, -1.0f, 0.0f}, 2.0f);
    // Where light may land at all: the white half, grown by two pixels.
    const Rect whiteGrown = screenRect(s.camera, {-2.3f, 1.0f, 0.0f}, {-1.3f, -1.0f, 0.0f}, -2.0f);

    constexpr float kScale = 0.04f; // 2 (strength) x 8 (boost) x 0.04 x 255 = 163: the x8 arm fits the 8-bit view
    f.boost(1.0f);
    const gpu::Image8 e1 = h.emission(s, kScale);
    const gpu::Image8 c1 = h.render(s);
    f.boost(8.0f);
    const gpu::Image8 e8 = h.emission(s, kScale);
    const gpu::Image8 c8 = h.render(s);
    dump(e1, "emission-boost1");
    dump(e8, "emission-boost8");
    dump(c1, "colour-boost1");
    dump(c8, "colour-boost8");

    SECTION("the emission target: the texture's white half emits, its black half and the neighbour do not") {
        const double whiteMean = meanIn(e1, white);
        INFO("emission at boost 1: white " << whiteMean << ", black " << meanIn(e1, black) << ", dull "
                                           << meanIn(e1, dull));
        // 1 (factor) x 1 (texel, sRGB white is linear 1) x 2 (strength) x 0.04 x 255 = 20.4 per channel
        CHECK(whiteMean > 3.0 * 17.0);
        CHECK(whiteMean < 3.0 * 24.0);
        CHECK(meanIn(e1, black) == 0.0);
        CHECK(meanIn(e1, dull) == 0.0);
    }
    SECTION("emissiveBoost 8 against 1: eight times the light on the white half, and no other pixel changes") {
        const double ratio = meanIn(e8, white) / meanIn(e1, white);
        INFO("emission ratio on the white half " << ratio);
        CHECK(ratio > 7.5);
        CHECK(ratio < 8.5);
        std::size_t outside = 0;
        for (std::uint32_t y = 0; y < kHeight; ++y) {
            for (std::uint32_t x = 0; x < kWidth; ++x) {
                if (!whiteGrown.contains(x, y) && pixelDelta(e1, e8, x, y) != 0) {
                    ++outside;
                }
            }
        }
        CHECK(outside == 0);
    }
    SECTION("the finished frame: boost 8 is a different frame, brighter on the emitter") {
        CHECK(gpu::hashImage(c1) != gpu::hashImage(c8));
        CHECK(meanIn(c8, white) > meanIn(c1, white) + 30.0);
    }
    SECTION("with no post chain to spread it, every pixel the boost changes is on the texture's white half") {
        rendering::SceneRenderer::PassToggles toggles = h.renderer.passToggles();
        REQUIRE(rendering::SceneRenderer::setPassArm(toggles, "post", false));
        h.renderer.setPassToggles(toggles);
        f.boost(1.0f);
        const gpu::Image8 raw1 = h.render(s);
        f.boost(8.0f);
        const gpu::Image8 raw8 = h.render(s);
        dump(raw1, "nopost-boost1");
        dump(raw8, "nopost-boost8");
        std::size_t inside = 0;
        std::size_t outside = 0;
        for (std::uint32_t y = 0; y < kHeight; ++y) {
            for (std::uint32_t x = 0; x < kWidth; ++x) {
                if (pixelDelta(raw1, raw8, x, y) == 0) {
                    continue;
                }
                (whiteGrown.contains(x, y) ? inside : outside) += 1;
            }
        }
        INFO("changed pixels: " << inside << " on the white half, " << outside << " elsewhere");
        CHECK(inside > 1000);
        CHECK(outside == 0);
    }
}
