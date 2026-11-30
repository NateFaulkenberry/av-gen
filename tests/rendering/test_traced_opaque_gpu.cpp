// Traced-opaque mode (ADR-2254, ADR-2255): a path-traced frame takes the place of the raster's opaque surfaces, and
// everything after the opaque pass runs on it as it would on the raster's own.

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "rendering/traced_frame.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/quaternion.hpp>

#include <bit>
#include <cmath>
#include <filesystem>
#include <memory>

using namespace avgen;
using Catch::Approx;

namespace {

constexpr std::uint32_t kWidth = 160;
constexpr std::uint32_t kHeight = 96;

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

// A red unlit box in the middle of a black frame: what the raster draws when nothing is traced.
scene::Scene boxScene() {
    scene::Scene s;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.environment.showSkybox = false;
    s.camera.position = {0.0f, 0.0f, 6.0f};
    s.camera.target = {0.0f, 0.0f, 0.0f};
    s.camera.nearPlane = 0.1f;
    s.camera.farPlane = 200.0f;
    scene::Entity& box = s.addEntity("box", s.addMesh(scene::makeCube(1.0f)));
    box.material.unlit = true;
    box.material.baseColor = glm::vec3(1.0f, 0.0f, 0.0f);
    return s;
}

FrameTime frameAt(std::uint64_t index) {
    FrameTime t{};
    t.renderTime = static_cast<double>(index) / 60.0;
    t.deltaTime = 1.0 / 60.0;
    t.frameIndex = index;
    return t;
}

float r32f(gpu::Context& context, const wgpu::Texture& texture, std::uint32_t x, std::uint32_t y) {
    auto v = gpu::readTexelR32Float(context, texture, x, y);
    REQUIRE(v.has_value());
    return *v;
}

} // namespace

TEST_CASE("an injected traced frame fills the scene targets exactly, and the raster's opaque draws are skipped",
          "[gpu][traced][adr2254]") {
    auto context = makeContext();
    gpu::ShaderLibrary shaders(*context, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*context, shaders);
    REQUIRE(renderer.init().has_value());
    REQUIRE(renderer.resize(kWidth, kHeight).has_value());
    renderer.setOfflineDeliverable(true);
    const scene::Scene s = boxScene();

    // The left half a traced surface 5 m away; the right half a miss (where the raster's box would be drawn).
    auto frame = std::make_shared<rendering::TracedFrame>(rendering::TracedFrame::empty(kWidth, kHeight));
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth / 2; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * kWidth + x;
            frame->radianceDepth[i] = glm::vec4(0.25f, 0.5f, 1.0f, 5.0f);
            frame->normalRoughness[i] = glm::vec4(0.0f, 0.0f, 1.0f, 0.5f);
            frame->emission[i] = glm::vec4(0.125f, 0.25f, 0.375f, 0.0f);
            frame->ids[i] = rendering::packTracedIds(7.0f, 8.0f);
        }
    }
    REQUIRE(renderer.setTracedFrame(frame).has_value());
    REQUIRE(renderer.tracedFramePending());
    REQUIRE(renderer.renderFrame(s, frameAt(0), kWidth, kHeight).has_value());
    CHECK(renderer.stats().tracedOpaque);
    CHECK_FALSE(renderer.tracedFramePending()); // one-shot

    auto hdr = gpu::readTextureF16(*context, renderer.sceneHdrTexture(), kWidth, kHeight);
    REQUIRE(hdr.has_value());
    const std::uint32_t lx = kWidth / 4;
    const std::uint32_t cy = kHeight / 2;
    const std::uint32_t box = kWidth / 2 + 4; // inside the raster's box, on the traced frame's miss side
    CHECK(hdr->pixel(lx, cy)[0] == 0.25f);
    CHECK(hdr->pixel(lx, cy)[1] == 0.5f);
    CHECK(hdr->pixel(lx, cy)[2] == 1.0f);
    CHECK(hdr->pixel(box, cy)[0] == 0.0f); // the raster's box is not drawn: the miss shows the background
    // The linear depth (through the hardware depth the inject wrote) is the traced view depth.
    CHECK(r32f(*context, renderer.linearDepthTexture(), lx, cy) == Approx(5.0f).epsilon(1e-4));
    CHECK(r32f(*context, renderer.linearDepthTexture(), box, cy) > 1.0e6f); // nothing drawn there
    auto normal = gpu::readTextureF16(*context, renderer.normalRoughnessTexture(), kWidth, kHeight);
    REQUIRE(normal.has_value());
    CHECK(normal->pixel(lx, cy)[0] == 0.0f); // octEncode((0, 0, 1)) = (0, 0)
    CHECK(normal->pixel(lx, cy)[1] == 0.0f);
    CHECK(normal->pixel(lx, cy)[2] == 0.5f);
    CHECK(normal->pixel(lx, cy)[3] == 3.0f); // lit | emissive
    auto emission = gpu::readTextureF16(*context, renderer.emissionTexture(), kWidth, kHeight);
    REQUIRE(emission.has_value());
    CHECK(emission->pixel(lx, cy)[0] == 0.125f);
    CHECK(emission->pixel(lx, cy)[2] == 0.375f);
    CHECK(emission->pixel(lx, cy)[3] == 1.0f);
    auto ids = gpu::readTexelR32Uint(*context, renderer.identifierTexture(), lx, cy);
    REQUIRE(ids.has_value());
    CHECK(*ids == rendering::packTracedIds(7.0f, 8.0f));

    // The next frame has no traced frame and is the raster's again: the box is back.
    REQUIRE(renderer.renderFrame(s, frameAt(1), kWidth, kHeight).has_value());
    CHECK_FALSE(renderer.stats().tracedOpaque);
    auto again = gpu::readTextureF16(*context, renderer.sceneHdrTexture(), kWidth, kHeight);
    REQUIRE(again.has_value());
    CHECK(again->pixel(box, cy)[0] > 0.5f);
}

TEST_CASE("the injected depth is the frame's own projection: it unprojects through invViewProj to the traced depth",
          "[gpu][traced][adr2254]") {
    // The volume composite reads the HARDWARE depth and rebuilds positions through `invViewProj` (Agent 2,
    // cf1f66f63), so the depth the inject writes -- 1 + B - A / v, the inverse of linearViewDepth -- must put a pixel
    // at view depth v when unprojected. Checked on the CPU with the renderer's own A and B, at depths from 0.5 m to
    // the far plane, then on the GPU through the linear-depth target.
    scene::Scene s = boxScene();
    const float aspect = static_cast<float>(kWidth) / static_cast<float>(kHeight);
    const glm::mat4 proj = s.camera.projection(aspect);
    const glm::mat4 inv = glm::inverse(proj * s.camera.view());
    const double a = -static_cast<double>(proj[3][2]);
    const double b = -(static_cast<double>(proj[2][2]) + 1.0);
    const glm::vec3 forward = glm::normalize(s.camera.target - s.camera.position);
    for (const float v : {0.5f, 5.0f, 40.0f, 150.0f}) {
        const float d = static_cast<float>(1.0 + b - a / v);
        const glm::vec4 h = inv * glm::vec4(0.3f, -0.2f, d, 1.0f);
        const glm::vec3 p = glm::vec3(h) / h.w;
        INFO("view depth " << v << " hardware " << d);
        CHECK(glm::dot(p - s.camera.position, forward) == Approx(v).epsilon(2e-3));
    }

    auto context = makeContext();
    gpu::ShaderLibrary shaders(*context, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*context, shaders);
    REQUIRE(renderer.init().has_value());
    REQUIRE(renderer.resize(kWidth, kHeight).has_value());
    renderer.setOfflineDeliverable(true);
    for (const float v : {0.5f, 40.0f, 150.0f}) {
        auto frame = std::make_shared<rendering::TracedFrame>(rendering::TracedFrame::empty(kWidth, kHeight));
        for (auto& rd : frame->radianceDepth) rd = glm::vec4(0.1f, 0.1f, 0.1f, v);
        REQUIRE(renderer.setTracedFrame(frame).has_value());
        REQUIRE(renderer.renderFrame(s, frameAt(0), kWidth, kHeight).has_value());
        INFO("view depth " << v);
        CHECK(r32f(*context, renderer.linearDepthTexture(), 13, 70) == Approx(v).epsilon(1e-3));
    }
    // Beyond the far plane the raster would clip the surface: the inject discards it.
    auto far = std::make_shared<rendering::TracedFrame>(rendering::TracedFrame::empty(kWidth, kHeight));
    for (auto& rd : far->radianceDepth) rd = glm::vec4(0.1f, 0.1f, 0.1f, 500.0f);
    REQUIRE(renderer.setTracedFrame(far).has_value());
    REQUIRE(renderer.renderFrame(s, frameAt(0), kWidth, kHeight).has_value());
    CHECK(r32f(*context, renderer.linearDepthTexture(), 13, 70) > 1.0e6f);
}

TEST_CASE("traced-opaque mode is refused, with the reason, by any renderer that is not an offline deliverable's",
          "[gpu][traced][adr2255]") {
    auto context = makeContext();
    gpu::ShaderLibrary shaders(*context, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*context, shaders);
    REQUIRE(renderer.init().has_value());
    REQUIRE(renderer.resize(kWidth, kHeight).has_value());
    auto frame = std::make_shared<rendering::TracedFrame>(rendering::TracedFrame::empty(kWidth, kHeight));
    // A live (or editor) renderer: refused, never silently ignored.
    CHECK_FALSE(renderer.tracedOpaqueRefusal().empty());
    auto refused = renderer.setTracedFrame(frame);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message.find("offline only") != std::string::npos);
    CHECK_FALSE(renderer.tracedFramePending());
    // An offline deliverable's renderer takes it -- but not at the wrong size.
    renderer.setOfflineDeliverable(true);
    CHECK(renderer.tracedOpaqueRefusal().empty());
    auto wrong = std::make_shared<rendering::TracedFrame>(rendering::TracedFrame::empty(kWidth / 2, kHeight));
    auto sized = renderer.setTracedFrame(wrong);
    REQUIRE_FALSE(sized.has_value());
    CHECK(sized.error().message.find("scene target") != std::string::npos);
    CHECK(renderer.setTracedFrame(frame).has_value());
    CHECK(renderer.setTracedFrame(nullptr).has_value()); // withdrawn
    CHECK_FALSE(renderer.tracedFramePending());
}

TEST_CASE("with no traced frame the raster's frame is byte-identical, whatever the renderer was told",
          "[gpu][traced][adr2254]") {
    auto context = makeContext();
    gpu::ShaderLibrary shaders(*context, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    const scene::Scene s = boxScene();
    const auto render = [&](bool offline, bool setAndWithdraw) {
        rendering::SceneRenderer renderer(*context, shaders);
        REQUIRE(renderer.init().has_value());
        REQUIRE(renderer.resize(kWidth, kHeight).has_value());
        renderer.setOfflineDeliverable(offline);
        if (setAndWithdraw) {
            REQUIRE(renderer.setTracedFrame(std::make_shared<rendering::TracedFrame>(
                                                rendering::TracedFrame::empty(kWidth, kHeight)))
                        .has_value());
            REQUIRE(renderer.setTracedFrame(nullptr).has_value());
        }
        auto image = renderer.renderToImageFloat(s, frameAt(0), kWidth, kHeight);
        REQUIRE(image.has_value());
        CHECK_FALSE(renderer.stats().tracedOpaque);
        return gpu::hashImage(*image);
    };
    const std::uint64_t plain = render(false, false);
    CHECK(render(true, false) == plain);
    CHECK(render(true, true) == plain);
}

TEST_CASE("the traced colour takes the raster's own surface fog: an unlit wall far out agrees",
          "[gpu][traced][fog][adr2254]") {
    // An unlit wall square to the camera at 150 m in thick fog. The raster shades it `applyFog(baseColor, p)`; the
    // traced frame hands the inject the same colour at the same view depth, and the inject applies the same
    // function. With the volume march running over both (same depth, same air), the frames agree per pixel.
    scene::Scene s;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.environment.showSkybox = false;
    s.environment.volumeDensity = 0.01f;
    s.environment.volumeAbsorption = 0.5f;
    s.environment.fogColor = glm::vec3(0.2f, 0.3f, 0.5f);
    s.camera.position = {0.0f, 2.0f, 0.0f};
    s.camera.target = {0.0f, 2.0f, -1.0f};
    s.camera.nearPlane = 0.1f;
    s.camera.farPlane = 1000.0f;
    const float wallDepth = 150.0f;
    scene::Entity& wall = s.addEntity("wall", s.addMesh(scene::makeQuad(1.0f)));
    wall.transform.position = {0.0f, 2.0f, -wallDepth};
    wall.transform.scale = glm::vec3(400.0f);
    wall.material.unlit = true;
    wall.material.baseColor = glm::vec3(0.8f, 0.6f, 0.4f);

    auto context = makeContext();
    gpu::ShaderLibrary shaders(*context, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    const auto renderHdr = [&](bool traced) {
        rendering::SceneRenderer renderer(*context, shaders);
        REQUIRE(renderer.init().has_value());
        REQUIRE(renderer.resize(kWidth, kHeight).has_value());
        if (traced) {
            renderer.setOfflineDeliverable(true);
            auto frame = std::make_shared<rendering::TracedFrame>(rendering::TracedFrame::empty(kWidth, kHeight));
            for (auto& rd : frame->radianceDepth) rd = glm::vec4(wall.material.baseColor, wallDepth);
            REQUIRE(renderer.setTracedFrame(frame).has_value());
        }
        REQUIRE(renderer.renderFrame(s, frameAt(0), kWidth, kHeight).has_value());
        CHECK(renderer.stats().tracedOpaque == traced);
        auto hdr = gpu::readTextureF16(*context, renderer.sceneHdrTexture(), kWidth, kHeight);
        REQUIRE(hdr.has_value());
        return *hdr;
    };
    const gpu::ImageF raster = renderHdr(false);
    const gpu::ImageF hybrid = renderHdr(true);
    // The fog is live: the wall is far from its unfogged colour.
    const float* centre = raster.pixel(kWidth / 2, kHeight / 2);
    REQUIRE(std::abs(centre[0] - 0.8f) > 0.1f);
    double worst = 0.0;
    for (std::uint32_t y = 4; y < kHeight - 4; y += 4) {
        for (std::uint32_t x = 4; x < kWidth - 4; x += 4) {
            for (int c = 0; c < 3; ++c) {
                const double r = raster.pixel(x, y)[c];
                const double h = hybrid.pixel(x, y)[c];
                worst = std::max(worst, std::abs(h - r) / std::max(r, 1e-3));
            }
        }
    }
    INFO("worst relative difference " << worst);
    CHECK(worst < 0.01);
}

TEST_CASE("traced-opaque mode is refused in the Draft view, with the reason, at hand-over and at render",
          "[gpu][traced][adr2340]") {
    auto context = makeContext();
    gpu::ShaderLibrary shaders(*context, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*context, shaders);
    REQUIRE(renderer.init().has_value());
    REQUIRE(renderer.resize(kWidth, kHeight).has_value());
    renderer.setOfflineDeliverable(true);
    auto frame = std::make_shared<rendering::TracedFrame>(rendering::TracedFrame::empty(kWidth, kHeight));
    // The control: an offline renderer in the Full view takes it.
    CHECK(renderer.tracedOpaqueRefusal().empty());
    // In Draft: refused at hand-over, with a reason that names the view and says what to do.
    rendering::DraftRequest draft;
    draft.mode = rendering::ViewMode::Draft;
    (void)renderer.setDraft(draft);
    const std::string why = renderer.tracedOpaqueRefusal();
    CHECK(why.find("Full view") != std::string::npos);
    CHECK(why.find("draft") != std::string::npos);
    auto refused = renderer.setTracedFrame(frame);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message == why);
    CHECK_FALSE(renderer.tracedFramePending());
    // Handed over in Full, then the view switched to Draft before the render: the render refuses, never draws it.
    (void)renderer.setDraft(rendering::DraftRequest{});
    REQUIRE(renderer.setTracedFrame(frame).has_value());
    (void)renderer.setDraft(draft);
    auto rendered = renderer.renderFrame(boxScene(), frameAt(0), kWidth, kHeight);
    REQUIRE_FALSE(rendered.has_value());
    CHECK(rendered.error().message.find("Full view") != std::string::npos);
    CHECK_FALSE(renderer.tracedFramePending()); // consumed by the refusal, not left for a later frame
}
