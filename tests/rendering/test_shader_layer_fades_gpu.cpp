// ADR-3390: shader layers at an opacity, on the GPU. Measured in the scene's linear light, before the tone mapping.
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/pipeline_compile.hpp"
#include "gpu/readback.hpp"
#include "gpu/resource_stats.hpp"
#include "gpu/shader_library.hpp"
#include "params/parameter_set.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"
#include "shaders/shader_layers.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <memory>
#include <unistd.h>

using namespace avgen;
using Catch::Approx;
using shaders::LayerStage;

namespace {

constexpr std::uint32_t kSize = 16;

// Every channel of the colour, alpha too, comes from the input.
const char* kFlat = R"(/*{ "INPUTS": [{"NAME": "tint", "TYPE": "color", "DEFAULT": [0.2, 0.6, 0.9, 1.0], "MIN": [0,0,0,0], "MAX": [8,8,8,8]}] }*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> { return inputs.tint; }
)";
const char* kDouble = R"(
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    return vec4<f32>(textureSampleLevel(inputImage, linearSampler, uv, 0.0).rgb * 2.0 + vec3<f32>(uv, 0.0), 1.0);
}
)";
// Seeds itself on its first frame and adds a tenth on each: what it shows counts the frames since it began.
const char* kCounts = R"(/*{ "PASSES": [{"TARGET": "acc", "PERSISTENT": true, "FLOAT": true}, {}] }*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let before = textureSampleLevel(acc, linearSampler, uv, 0.0);
    if (sys.passIndex < 0.5) {
        if (sys.frameIndex < 0.5) { return vec4<f32>(before.r + 1.0, 0.0, 0.0, 1.0); }
        return vec4<f32>(before.r + 0.1, 0.0, 0.0, 1.0);
    }
    return vec4<f32>(before.rgb, 1.0);
}
)";

struct Rig {
    std::unique_ptr<gpu::Context> ctx;
    std::unique_ptr<gpu::ShaderLibrary> library;
    std::unique_ptr<rendering::SceneRenderer> renderer;
    params::ParameterSet params;
    shaders::ShaderLayerSet layers{params, 0.0};
    scene::Scene scene;
    std::filesystem::path folder;
    std::uint64_t frame = 0;

    Rig() {
        static bool logs = false;
        if (!logs) {
            log::init(log::Level::Warn);
            logs = true;
        }
        auto made = gpu::Context::create(gpu::ContextDesc{});
        if (!made) {
            SKIP("no GPU adapter available: " << made.error().message);
        }
        ctx = std::move(*made);
        library = std::make_unique<gpu::ShaderLibrary>(*ctx, std::vector<std::filesystem::path>{AVGEN_SHADER_SOURCE_DIR});
        renderer = std::make_unique<rendering::SceneRenderer>(*ctx, *library);
        REQUIRE(renderer->init().has_value());
        scene.environment.backgroundColor = {0.05f, 0.05f, 0.05f};
        scene.post.bloomEnabled = false; // it would lift a flat picture as a whole
        folder = std::filesystem::temp_directory_path() / ("avgen_fades_" + std::to_string(getpid()));
        std::filesystem::create_directories(folder);
    }
    ~Rig() {
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }
    void add(const std::string& name, const char* source, LayerStage stage, glm::vec4 tint = glm::vec4(-1.0f)) {
        const auto path = folder / (name + ".wgsl");
        std::ofstream(path) << source;
        REQUIRE(layers.add(path, stage, name).has_value());
        if (tint.x >= 0.0f) {
            params.findAs<glm::vec4>("shader/" + name + "/tint")->setBase(tint);
        }
    }
    void opacity(const std::string& name, float value) { params.find("shader/" + name + "/opacity")->setBaseComponent(0, value); }
    // The next frame's scene-linear texels, exactly as the target holds them.
    std::vector<float> draw() {
        FrameTime time{};
        time.frameIndex = frame++;
        params.resetFinals();
        layers.update(time, shaders::StdUniforms{});
        const rendering::ShaderFrameInputs inputs{&layers, nullptr};
        REQUIRE(renderer->renderToImage(scene, time, kSize, kSize, &inputs).has_value());
        CHECK(ctx->errorCount() == 0);
        auto image = gpu::readTextureF16(*ctx, renderer->hdrOutputTexture(), kSize, kSize);
        REQUIRE(image.has_value());
        return image->rgba;
    }
    static glm::vec4 at(const std::vector<float>& texels, std::uint32_t x = 8, std::uint32_t y = 8) {
        glm::vec4 out;
        for (int c = 0; c < 4; ++c) {
            out[c] = texels[(y * kSize + x) * 4 + static_cast<std::size_t>(c)];
        }
        return out;
    }
};

void near(const glm::vec4& got, const glm::vec4& want) {
    INFO("got " << got.x << " " << got.y << " " << got.z << " " << got.w << ", want " << want.x << " " << want.y << " " << want.z << " "
                << want.w);
    for (int c = 0; c < 3; ++c) { // the post chain writes its own alpha
        CHECK(got[c] == Approx(want[c]).epsilon(0.003).margin(0.001)); // three steps of a half float
    }
}

const glm::vec4 kA{4.0f, 1.0f, 0.25f, 1.0f};
const glm::vec4 kB{0.5f, 1.0f, 2.0f, 0.25f};

} // namespace

TEST_CASE("a background layer fading in over another crosses over with no dip", "[gpu][shaders][adr3390]") {
    Rig rig;
    rig.add("a", kFlat, LayerStage::Background, kA);
    const auto onlyA = rig.draw();
    rig.add("b", kFlat, LayerStage::Background, kB);
    rig.layers.layers().front()->enabled = false;
    const auto onlyB = rig.draw();
    rig.layers.layers().front()->enabled = true;
    for (const float o : {0.25f, 0.5f, 0.9f}) {
        rig.opacity("b", o);
        near(Rig::at(rig.draw()), glm::mix(kA, kB, o));
    }
    rig.opacity("b", 1.0f);
    CHECK(rig.draw() == onlyB); // to the bit: it replaces what is under it
    rig.opacity("b", 0.0f);
    CHECK(rig.draw() == onlyA);
    rig.opacity("a", 0.0f);
    near(Rig::at(rig.draw()), glm::vec4(0.05f, 0.05f, 0.05f, 1.0f)); // the scene's own background
}

TEST_CASE("a post or late layer at an opacity is a mix of what it read and what it made of it", "[gpu][shaders][adr3390]") {
    for (const LayerStage stage : {LayerStage::Post, LayerStage::Late}) {
        INFO(shaders::layerStageName(stage));
        Rig rig;
        rig.add("a", kFlat, LayerStage::Background, kA);
        const auto plain = rig.draw();
        rig.add("twice", kDouble, stage);
        const auto full = rig.draw();
        CHECK(full != plain);
        rig.opacity("twice", 0.0f);
        CHECK(rig.draw() == plain); // to the bit
        rig.opacity("twice", 1.0f);
        CHECK(rig.draw() == full);
        for (const float o : {0.3f, 0.75f}) {
            rig.opacity("twice", o);
            const auto part = rig.draw();
            for (const std::uint32_t x : {0u, 7u, 15u}) {
                near(Rig::at(part, x, 3), glm::mix(Rig::at(plain, x, 3), Rig::at(full, x, 3), o));
            }
        }
    }
}

TEST_CASE("a layer at opacity 0 runs no pass", "[gpu][shaders][adr3390]") {
    for (const LayerStage stage : {LayerStage::Background, LayerStage::Post, LayerStage::Late}) {
        INFO(shaders::layerStageName(stage));
        Rig rig;
        rig.add("a", kFlat, LayerStage::Background, kA);
        (void)rig.draw();
        (void)rig.draw(); // the first frame has passes of its own
        const auto count = [&] { return rig.renderer->stats().state.renderPasses + rig.renderer->stats().unclassifiedPasses; };
        const auto passes = count();
        const auto draws = rig.renderer->stats().drawCalls;
        rig.add("counts", kCounts, stage);
        (void)rig.draw();
        CHECK(count() > passes);
        CHECK(rig.renderer->stats().drawCalls > draws);
        rig.opacity("counts", 0.0f);
        (void)rig.draw();
        CHECK(count() == passes);
        CHECK(rig.renderer->stats().drawCalls == draws);
    }
}

TEST_CASE("a layer with a persistent target starts over when it comes back from opacity 0", "[gpu][shaders][adr3390]") {
    for (const LayerStage stage : {LayerStage::Background, LayerStage::Post}) {
        INFO(shaders::layerStageName(stage));
        Rig rig;
        rig.add("counts", kCounts, stage);
        std::vector<std::vector<float>> fresh;
        for (int i = 0; i < 4; ++i) {
            fresh.push_back(rig.draw());
        }
        CHECK(fresh[3] != fresh[2]); // it is counting
        rig.opacity("counts", 0.0f);
        for (int i = 0; i < 3; ++i) {
            (void)rig.draw();
        }
        rig.opacity("counts", 1.0f);
        for (int i = 0; i < 4; ++i) {
            INFO("frame " << i << " after it came back");
            CHECK(rig.draw() == fresh[static_cast<std::size_t>(i)]);
        }
        // Switched off and on again it goes on from where it was, as it always did.
        rig.layers.layers().front()->enabled = false;
        (void)rig.draw();
        rig.layers.layers().front()->enabled = true;
        CHECK(Rig::at(rig.draw()).x > Rig::at(fresh[3]).x);
    }
}

TEST_CASE("a layer that begins at opacity 0 seeds itself when it is first shown", "[gpu][shaders][adr3390]") {
    Rig rig;
    rig.add("counts", kCounts, LayerStage::Background);
    rig.opacity("counts", 0.0f);
    for (int i = 0; i < 5; ++i) {
        (void)rig.draw();
    }
    rig.opacity("counts", 1.0f);
    (void)rig.draw();
    CHECK(Rig::at(rig.draw()).x == Approx(1.1f).margin(0.01)); // the seed and one step, not two steps from black
}

TEST_CASE("in the live editor a layer's first showing and first fade compile nothing in their frame", "[gpu][shaders][adr3390]") {
    Rig rig;
    rig.renderer->setInteractivePipelineDeferral(true);
    rig.add("a", kFlat, LayerStage::Background, kA);
    rig.add("b", kCounts, LayerStage::Background);
    rig.add("c", kDouble, LayerStage::Post);
    rig.opacity("b", 0.0f);
    rig.opacity("c", 0.0f);
    (void)rig.draw();
    (void)rig.draw();
    for (int i = 0; i < 2000 && rig.renderer->onDemandPipelinesPending() > 0; ++i) {
        rig.ctx->instance().ProcessEvents();
        usleep(5000);
    }
    REQUIRE(rig.renderer->onDemandPipelinesPending() == 0);
    (void)rig.draw();
    const auto before = gpu::pipelineCompileProgress().started;
    for (const float o : {0.5f, 1.0f, 0.2f}) {
        rig.opacity("b", o);
        rig.opacity("c", o);
        (void)rig.draw();
    }
    CHECK(gpu::pipelineCompileProgress().started == before);
}
