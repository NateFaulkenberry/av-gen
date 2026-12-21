// ADR-3148: an animated volume on the GPU. A sequence grid (`framesFile`) is stateless: the grid table holds frame
// floor(u) blended toward the next by fract(u), u = (t - frameStart) * frameRate, so the bytes a seek lands on are the
// bytes play reached, with no replay. Checked on the raw table, then through the fog: a smoke that leaves the far box
// between the first and the last frame dims it, then clears it, and a seek renders the very pixels play rendered.
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/field_uniforms.hpp"
#include "rendering/scene_renderer.hpp"
#include "rendering/simulation.hpp"
#include "scene/scene.hpp"
#include "spatial/field.hpp"
#include "spatial/grid_field.hpp"
#include "spatial/grid_frames.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <unistd.h>
#include <vector>

using namespace avgen;
using Catch::Approx;

namespace {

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

std::filesystem::path scratch(const char* name) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / (std::string(name) + "_" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    return dir;
}

void writeFloats(const std::filesystem::path& file, const std::vector<float>& values) {
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char*>(values.data()), static_cast<std::streamsize>(values.size() * sizeof(float)));
}

struct Sim {
    Sim(gpu::Context& ctx, gpu::ShaderLibrary& shaders) : ctx(ctx), fields(ctx), sim(ctx, shaders) {
        REQUIRE(sim.init(fields.gridBuffer()).has_value());
    }
    void frame(const scene::Scene& s, double t) {
        fields.update(s.fields, t);
        wgpu::CommandEncoder e = ctx.device().CreateCommandEncoder();
        sim.update(e, s, FrameTime{t, 1.0 / 30.0, 0}, &fields);
        wgpu::CommandBuffer c = e.Finish();
        ctx.queue().Submit(1, &c);
        ctx.waitForQueue();
    }
    void seek(const scene::Scene& s, double t) {
        sim.markDiscontinuity();
        frame(s, t);
    }
    std::vector<float> cells(const scene::Scene& s) {
        auto g = sim.readGrid(s.fields, 0);
        REQUIRE(g.has_value());
        return *g;
    }
    gpu::Context& ctx;
    rendering::FieldUniforms fields;
    rendering::Simulation sim;
};

// Frame f of an 8 x 8 x 8 sequence: cell value = f + cell index / 1000, so every frame and every cell differ.
constexpr int kRes = 8;
constexpr int kCells = kRes * kRes * kRes;
float valueOf(int frame, int cell) { return static_cast<float>(frame) + static_cast<float>(cell) / 1000.0f; }

scene::Scene sequenceScene(const std::filesystem::path& file, int frames, float rate, bool loop) {
    std::vector<float> v;
    for (int f = 0; f < frames; ++f) {
        for (int c = 0; c < kCells; ++c) {
            v.push_back(valueOf(f, c));
        }
    }
    writeFloats(file, v);
    spatial::GridField g;
    g.name = "smoke";
    g.mode = spatial::GridMode::Scalar;
    g.resolution = {kRes, kRes, kRes};
    g.boundsMin = glm::vec3(-1.0f);
    g.boundsMax = glm::vec3(1.0f);
    g.framesFile = file.string();
    g.frameCount = frames;
    g.frameRate = rate;
    g.frameStart = 0.25f;
    g.loop = loop;
    REQUIRE(g.validate().has_value());
    REQUIRE(spatial::loadGridFrames(g, file).has_value());
    scene::Scene s;
    s.fields.grids.push_back(g);
    return s;
}

} // namespace

TEST_CASE("A sequence grid holds the blended frame of the clock, and a seek lands on the bytes play reached",
          "[gpu][grid-frames][adr3148]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    const std::filesystem::path dir = scratch("avgen_grid_frames_gpu");
    const scene::Scene s = sequenceScene(dir / "smoke.f32", 12, 10.0f, true);

    // Played at 30 fps from 0 to 1.6 s (u from 0 to 13.5: past the end, so the loop wraps).
    Sim played(*ctx, shaders);
    for (int k = 0; k <= 48; ++k) {
        played.frame(s, k / 30.0);
    }
    const double t = 48 / 30.0;
    const std::vector<float> atPlay = played.cells(s);

    // The values are the two frames of the clock, blended: u = (1.6 - 0.25) * 10 = 13.5 -> frames 1 and 2, half way.
    const spatial::GridFramePick pick = spatial::gridFrameAt(s.fields.grids[0], t);
    REQUIRE(pick.first == 1);
    REQUIRE(pick.second == 2);
    REQUIRE(pick.blend == Approx(0.5f).margin(1e-4));
    for (const int c : {0, 37, kCells - 1}) {
        INFO("cell " << c);
        CHECK(atPlay[static_cast<std::size_t>(c)] ==
              Approx(valueOf(1, c) + 0.5f * (valueOf(2, c) - valueOf(1, c))).epsilon(1e-5));
    }

    // A fresh simulation jumping straight there, and one that went past and came back, hold the same bytes.
    Sim jumped(*ctx, shaders);
    jumped.seek(s, t);
    const std::vector<float> atJump = jumped.cells(s);
    Sim back(*ctx, shaders);
    back.frame(s, 0.0);
    back.seek(s, 3.7);
    back.seek(s, t);
    const std::vector<float> atBack = back.cells(s);
    REQUIRE(atPlay.size() == static_cast<std::size_t>(kCells));
    CHECK(std::memcmp(atPlay.data(), atJump.data(), atPlay.size() * sizeof(float)) == 0);
    CHECK(std::memcmp(atPlay.data(), atBack.data(), atPlay.size() * sizeof(float)) == 0);

    // On a frame boundary the grid is the file's frame exactly (no blend error).
    Sim exact(*ctx, shaders);
    exact.seek(s, 0.25 + 5.0 / 10.0);
    const std::vector<float> f5 = exact.cells(s);
    for (const int c : {0, 100, kCells - 1}) {
        CHECK(f5[static_cast<std::size_t>(c)] == valueOf(5, c));
    }
    // Nothing was replayed to get there.
    CHECK(jumped.sim.stats().catchUpSteps == 0);
    CHECK(ctx->errorCount() == 0);
    std::filesystem::remove_all(dir);
}

namespace {

constexpr std::uint32_t kSize = 128;
constexpr std::uint32_t kNearX = 23;
constexpr std::uint32_t kFarX = 104;
constexpr std::uint32_t kMidY = kSize / 2;

scene::MeshData boxMesh(float h) {
    scene::MeshData m;
    const glm::vec3 n[6] = {{0, 0, 1}, {0, 0, -1}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
    for (const glm::vec3 normal : n) {
        const glm::vec3 u = std::abs(normal.y) > 0.5f ? glm::vec3(1, 0, 0) : glm::cross(glm::vec3(0, 1, 0), normal);
        const glm::vec3 v = glm::cross(normal, u);
        const auto base = static_cast<std::uint32_t>(m.vertices.size());
        m.vertices.push_back({normal * h - u * h - v * h, normal, {0, 0}});
        m.vertices.push_back({normal * h + u * h - v * h, normal, {1, 0}});
        m.vertices.push_back({normal * h + u * h + v * h, normal, {1, 1}});
        m.vertices.push_back({normal * h - u * h + v * h, normal, {0, 1}});
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    return m;
}

// The volume tests' two boxes: a small one 4 m away on the left, a large one 40 m away on the right.
scene::Scene twoBoxScene() {
    scene::Scene s;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.environment.fogColor = glm::vec3(0.02f, 0.03f, 0.05f);
    s.environment.showSkybox = false;
    s.camera.position = {0.0f, 0.0f, 0.0f};
    s.camera.target = {0.0f, 0.0f, -1.0f};
    s.camera.fovYRadians = 0.87266f;
    s.camera.nearPlane = 0.1f;
    s.camera.farPlane = 400.0f;
    const auto near = s.addMesh(boxMesh(0.5f));
    const auto far = s.addMesh(boxMesh(5.0f));
    {
        auto& e = s.addEntity("near", near);
        e.transform.position = {-1.2f, 0.0f, -4.0f};
        e.material.unlit = true;
        e.material.baseColor = glm::vec3(0.6f);
    }
    {
        auto& e = s.addEntity("far", far);
        e.transform.position = {12.0f, 0.0f, -40.0f};
        e.material.unlit = true;
        e.material.baseColor = glm::vec3(0.6f);
    }
    scene::PunctualLight key;
    key.direction = glm::normalize(glm::vec3(0.0f, -0.2f, -1.0f));
    key.intensity = 2.0f;
    s.addLight(key);
    s.environment.volumeScattering = 0.6f;
    s.environment.volumeAbsorption = 1.0f;
    s.environment.volumeAnisotropy = 0.2f;
    s.environment.volumeSteps = 48;
    s.environment.volumeMaxDistance = 120.0f;
    return s;
}

float luminanceAt(const gpu::ImageF& image, std::uint32_t x, std::uint32_t y) {
    const float* p = image.pixel(x, y);
    return 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2];
}

gpu::ImageF render(rendering::SceneRenderer& renderer, const scene::Scene& s, double t, std::uint64_t frame) {
    FrameTime time{};
    time.renderTime = t;
    time.deltaTime = 1.0 / 30.0;
    time.frameIndex = frame;
    auto image = renderer.renderToImageFloat(s, time, kSize, kSize);
    REQUIRE(image.has_value());
    return std::move(*image);
}

} // namespace

TEST_CASE("An animated volume moves through the fog on the clock, and a seek renders what play rendered",
          "[volume][gpu][grid-frames][adr3148]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    const std::filesystem::path dir = scratch("avgen_grid_frames_fog");
    const std::filesystem::path file = dir / "smoke.density.f32";
    // Four frames of a 24^3 smoke around the far box: a ball in frame 0 that shrinks to nothing by frame 3, as a puff
    // that thins out.
    constexpr int kFrames = 4;
    {
        std::vector<float> v;
        for (int f = 0; f < kFrames; ++f) {
            const float radius = 0.42f * (1.0f - static_cast<float>(f) / (kFrames - 1));
            for (int k = 0; k < 24; ++k) {
                for (int j = 0; j < 24; ++j) {
                    for (int i = 0; i < 24; ++i) {
                        const glm::vec3 c = (glm::vec3(i, j, k) + 0.5f) / 24.0f - 0.5f;
                        v.push_back(glm::length(c) < radius ? 1.0f : 0.0f);
                    }
                }
            }
        }
        writeFloats(file, v);
    }
    scene::Scene s = twoBoxScene();
    spatial::GridField smoke;
    smoke.name = "smoke";
    smoke.mode = spatial::GridMode::Scalar;
    smoke.resolution = {24, 24, 24};
    smoke.boundsMin = {0.0f, -12.0f, -52.0f};
    smoke.boundsMax = {24.0f, 12.0f, -28.0f};
    smoke.framesFile = file.string();
    smoke.frameCount = kFrames;
    smoke.frameRate = 4.0f; // frame f at t = f / 4
    REQUIRE(smoke.validate().has_value());
    REQUIRE(spatial::loadGridFrames(smoke, file).has_value());
    s.fields.grids.push_back(smoke);
    spatial::FieldSpec field;
    field.name = "smokeDensity";
    field.kind = spatial::FieldKind::Grid;
    field.reference = "smoke";
    s.fields.fields.push_back(field);
    s.environment.volumeDensityField = "smokeDensity";
    s.environment.volumeDensity = 0.25f;

    // Played at 30 fps through the whole sequence and a little past it.
    rendering::SceneRenderer played(*ctx, shaders);
    REQUIRE(played.init().has_value());
    gpu::ImageF first;
    gpu::ImageF atHalf;
    gpu::ImageF last;
    for (int k = 0; k <= 30; ++k) {
        const gpu::ImageF img = render(played, s, k / 30.0, static_cast<std::uint64_t>(k));
        if (k == 0) {
            first = img;
        } else if (k == 13) {
            atHalf = img; // t = 0.433: frame 1 blended a third of the way to frame 2
        } else if (k == 30) {
            last = img;
        }
    }
    const float farFirst = luminanceAt(first, kFarX, kMidY);
    const float farLast = luminanceAt(last, kFarX, kMidY);
    const float nearFirst = luminanceAt(first, kNearX, kMidY);
    INFO("far " << farFirst << " -> " << farLast << ", near " << nearFirst);
    // Frame 0: the far box sits inside the smoke and is dimmed. The last frame is empty: it is as clear as the near box.
    CHECK(farFirst < nearFirst * 0.8f);
    CHECK(farLast > farFirst * 1.2f);
    CHECK(farLast == Approx(nearFirst).epsilon(0.08));

    // A fresh renderer seeking straight to t = 13 / 30 renders the pixels play rendered there.
    rendering::SceneRenderer seeker(*ctx, shaders);
    REQUIRE(seeker.init().has_value());
    seeker.simulation().markDiscontinuity();
    const gpu::ImageF sought = render(seeker, s, 13 / 30.0, 13); // the same frame index: the same march jitter
    float worst = 0.0f;
    for (std::uint32_t y = 0; y < kSize; y += 4) {
        for (std::uint32_t x = 0; x < kSize; x += 4) {
            worst = std::max(worst, std::abs(luminanceAt(sought, x, y) - luminanceAt(atHalf, x, y)));
        }
    }
    INFO("largest luminance difference, seek vs play: " << worst);
    CHECK(worst == 0.0f);
    CHECK(ctx->errorCount() == 0);
    std::filesystem::remove_all(dir);
}
