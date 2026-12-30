// ADR-3410: a picture file as a layer of the 2D composition, on the GPU, in the finished 8-bit picture.
#include "assets/image.hpp"
#include "comp/layer_stack.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "params/parameter_set.hpp"
#include "rendering/composition_renderer.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"
#include "shaders/shader_layers.hpp"
#include "support/picture_files.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>

using namespace avgen;
namespace fs = std::filesystem;
using testsupport::Bytes;

namespace {

struct Rig {
    std::unique_ptr<gpu::Context> ctx;
    std::unique_ptr<gpu::ShaderLibrary> library;
    std::unique_ptr<rendering::SceneRenderer> renderer;
    std::unique_ptr<rendering::CompositionRenderer> compositor;
    params::ParameterSet params;
    shaders::ShaderLayerSet layers{params, 0.0};
    scene::Scene scene;
    comp::LayerStack stack;
    fs::path folder = testsupport::processTempDir() / "picture_gpu";
    std::uint64_t frame = 0;

    Rig() {
        auto made = gpu::Context::create(gpu::ContextDesc{});
        if (!made) {
            SKIP("no GPU adapter available: " << made.error().message);
        }
        ctx = std::move(*made);
        library = std::make_unique<gpu::ShaderLibrary>(*ctx, std::vector<fs::path>{AVGEN_SHADER_SOURCE_DIR});
        renderer = std::make_unique<rendering::SceneRenderer>(*ctx, *library);
        REQUIRE(renderer->init().has_value());
        compositor = std::make_unique<rendering::CompositionRenderer>(*ctx, *library);
        REQUIRE(compositor->init().has_value());
        renderer->setOverlay(compositor.get());
        fs::create_directories(folder);
    }
    // A layer that hides the scene, in one colour.
    void plate(glm::vec4 colour) {
        comp::ShapeLayer& p = stack.addShape(comp::ShapeKind::Rectangle);
        p.size = {4.0f, 4.0f};
        p.color = colour;
    }
    comp::PictureLayer& picture(const std::string& name, std::uint32_t w, std::uint32_t h, const Bytes& rgba, float size) {
        REQUIRE(assets::writePng(folder / name, w, h, rgba).has_value());
        auto made = std::make_unique<comp::PictureLayer>();
        made->setFile(folder / name);
        made->load();
        REQUIRE(made->problem().empty());
        made->size = size;
        return static_cast<comp::PictureLayer&>(stack.add(std::move(made)));
    }
    gpu::Image8 shot(std::uint32_t w, std::uint32_t h) {
        FrameTime time{};
        time.frameIndex = frame++;
        params.resetFinals();
        layers.update(time, shaders::StdUniforms{});
        compositor->setInput(&stack, 0.0);
        const rendering::ShaderFrameInputs inputs{&layers, nullptr};
        auto image = renderer->renderToImage(scene, time, w, h, &inputs);
        REQUIRE(image.has_value());
        CHECK(ctx->errorCount() == 0);
        return std::move(*image);
    }
};

const std::uint8_t* at(const gpu::Image8& image, std::uint32_t x, std::uint32_t y) { return &image.rgba[(std::size_t{y} * image.width + x) * 4]; }

bool near(const std::uint8_t* p, int r, int g, int b, int margin) {
    return std::abs(p[0] - r) <= margin && std::abs(p[1] - g) <= margin && std::abs(p[2] - b) <= margin;
}

} // namespace

TEST_CASE("a picture's colours reach the screen as they are in its file, and mix by its alpha", "[gpu][composition][picture][adr3410]") {
    Rig rig;
    rig.plate({1.0f, 1.0f, 1.0f, 1.0f});
    rig.picture("solid.png", 90, 90, testsupport::oneColour(90, 90, 200, 100, 50), 0.5f).position = {0.25f, 0.5f};
    rig.picture("half.png", 90, 90, testsupport::oneColour(90, 90, 200, 100, 50, 128), 0.5f).position = {0.75f, 0.5f};
    const gpu::Image8 image = rig.shot(320, 180);
    CHECK(near(at(image, 80, 90), 200, 100, 50, 1));
    CHECK(near(at(image, 240, 90), 227, 177, 152, 1)); // 255 + (c - 255) * 128 / 255
    CHECK(near(at(image, 160, 90), 255, 255, 255, 0));
    // Tint and opacity, as on the other layers.
    auto& solid = dynamic_cast<comp::PictureLayer&>(*rig.stack.at(1));
    solid.color = {0.5f, 1.0f, 1.0f, 1.0f};
    solid.opacity = 0.5f;
    CHECK(near(at(rig.shot(320, 180), 80, 90), 178, 178, 153, 1));
    // Another file for the same layer.
    REQUIRE(assets::writePng(rig.folder / "blue.png", 4, 4, testsupport::oneColour(4, 4, 0, 0, 255)).has_value());
    solid.setFile(rig.folder / "blue.png");
    solid.load();
    solid.color = glm::vec4(1.0f);
    solid.opacity = 1.0f;
    CHECK(near(at(rig.shot(320, 180), 80, 90), 0, 0, 255, 1));
}

TEST_CASE("a soft white edge over white stays white, turned and at any size", "[gpu][composition][picture][adr3410]") {
    Rig rig;
    rig.plate({1.0f, 1.0f, 1.0f, 1.0f});
    Bytes rgba; // a soft white disc; what nobody sees is black
    for (int y = 0; y < 101; ++y) {
        for (int x = 0; x < 101; ++x) {
            const double a = std::clamp((46.0 - std::hypot(x - 50.0, y - 50.0)) / 8.0, 0.0, 1.0);
            const auto c = static_cast<std::uint8_t>(a > 0.0 ? 255 : 0);
            rgba.insert(rgba.end(), {c, c, c, static_cast<std::uint8_t>(a * 255.0)});
        }
    }
    comp::PictureLayer& disc = rig.picture("disc.png", 101, 101, rgba, 0.9f);
    for (const float size : {0.9f, 0.31f, 0.07f, 2.3f}) {
        disc.size = size;
        disc.rotation += 17.0f;
        const gpu::Image8 image = rig.shot(320, 180);
        int darkest = 255;
        for (std::size_t i = 0; i < image.rgba.size(); ++i) {
            darkest = std::min<int>(darkest, image.rgba[i]);
        }
        CHECK(darkest >= 253);
    }
    // It is there: on black it shows.
    disc.size = 0.9f;
    dynamic_cast<comp::ShapeLayer&>(*rig.stack.at(0)).color = {0.0f, 0.0f, 0.0f, 1.0f};
    CHECK(near(at(rig.shot(320, 180), 160, 90), 255, 255, 255, 1));
}

TEST_CASE("a picture is sharp in 4K where a pixel of it meets a pixel of the screen, and even where it is drawn smaller", "[gpu][composition][picture][adr3410]") {
    Rig rig;
    Bytes stripes;
    for (int y = 0; y < 400; ++y) {
        for (int x = 0; x < 400; ++x) {
            const auto c = static_cast<std::uint8_t>(x % 2 == 0 ? 255 : 0);
            stripes.insert(stripes.end(), {c, c, c, 255});
        }
    }
    comp::PictureLayer& picture = rig.picture("stripes.png", 400, 400, stripes, 400.0f / 2160.0f);
    const gpu::Image8 sharp = rig.shot(3840, 2160);
    int least = 255;
    for (std::uint32_t x = 1730; x < 2110; ++x) {
        least = std::min(least, std::abs(at(sharp, x, 1080)[0] - at(sharp, x + 1, 1080)[0]));
    }
    CHECK(least >= 250);
    picture.size *= 0.3f;
    const gpu::Image8 small = rig.shot(3840, 2160);
    int low = 255;
    int high = 0;
    for (std::uint32_t x = 1880; x < 1960; ++x) {
        low = std::min<int>(low, at(small, x, 1080)[0]);
        high = std::max<int>(high, at(small, x, 1080)[0]);
    }
    INFO(low << " to " << high);
    CHECK(high - low < 40);
}

TEST_CASE("a shader of the stage over redraws a picture as it does words", "[gpu][composition][shaders][picture][adr3394][adr3410]") {
    Rig rig;
    rig.plate({1.0f, 0.9f, 0.8f, 1.0f});
    comp::PictureLayer& logo = rig.picture("logo.png", 90, 90, testsupport::oneColour(90, 90, 200, 100, 50, 128), 0.5f);
    logo.rotation = 30.0f;
    const gpu::Image8 plain = rig.shot(320, 180);
    const auto file = rig.folder / "swap.wgsl";
    std::ofstream(file) << "/*{ \"INPUTS\": [{\"NAME\": \"art\", \"TYPE\": \"image\"}, {\"NAME\": \"swap\", \"TYPE\": \"float\", \"DEFAULT\": 0.0, \"MIN\": 0.0, \"MAX\": 1.0}] }*/\n"
                           "fn mainImage(uv: vec2<f32>, p: vec2<f32>) -> vec4<f32> {\n"
                           "    let c = textureSampleLevel(art, linearSampler, uv, 0.0);\n"
                           "    return mix(c, vec4<f32>(c.b, c.r, c.g, c.a), inputs.swap);\n}\n";
    const auto id = rig.layers.add(file, shaders::LayerStage::Over, "swap");
    INFO((id ? std::string() : id.error().message));
    REQUIRE(id.has_value());
    rig.layers.find(*id)->source = logo.id;
    const gpu::Image8 same = rig.shot(320, 180);
    int worst = 0;
    for (std::size_t i = 0; i < plain.rgba.size(); ++i) {
        worst = std::max(worst, std::abs(plain.rgba[i] - same.rgba[i]));
    }
    CHECK(worst <= 1);
    rig.params.find("shader/swap/swap")->setBaseComponent(0, 1.0f);
    const gpu::Image8 swapped = rig.shot(320, 180);
    CHECK(at(swapped, 160, 90)[0] + 40 < at(plain, 160, 90)[0]);
    CHECK(near(at(swapped, 10, 10), at(plain, 10, 10)[0], at(plain, 10, 10)[1], at(plain, 10, 10)[2], 0));
}
