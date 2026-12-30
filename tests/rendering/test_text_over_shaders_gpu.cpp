// ADR-3393: words over a picture that only shader layers draw. The words come after the tone mapping, so no shader layer,
// the late ones included, changes them.
#include "comp/layer_stack.hpp"
#include "comp/shape_layer.hpp"
#include "comp/text_layer.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "params/parameter_set.hpp"
#include "rendering/composition_renderer.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"
#include "shaders/shader_layers.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>

using namespace avgen;

TEST_CASE("a late shader layer changes the picture and leaves the words over it as they are", "[gpu][composition][shaders][adr3393]") {
    auto made = gpu::Context::create(gpu::ContextDesc{});
    if (!made) {
        SKIP("no GPU adapter available: " << made.error().message);
    }
    gpu::ShaderLibrary library(**made, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(**made, library);
    REQUIRE(renderer.init().has_value());
    rendering::CompositionRenderer compositor(**made, library);
    REQUIRE(compositor.init().has_value());
    renderer.setOverlay(&compositor);

    const std::filesystem::path dir = testsupport::processTempDir() / "words_over_shaders";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "ground.wgsl") << "fn mainImage(uv: vec2<f32>, p: vec2<f32>) -> vec4<f32> { return vec4<f32>(0.02, 0.05, 0.3, 1.0); }\n";
    std::ofstream(dir / "late.wgsl") << "fn mainImage(uv: vec2<f32>, p: vec2<f32>) -> vec4<f32> {\n"
                                        "    return vec4<f32>(vec3<f32>(0.6) - textureSampleLevel(inputImage, linearSampler, uv, 0.0).rgb, 1.0);\n}\n";
    params::ParameterSet params;
    shaders::ShaderLayerSet layers{params, 0.0};
    REQUIRE(layers.add(dir / "ground.wgsl", shaders::LayerStage::Background, "ground").has_value());
    REQUIRE(layers.add(dir / "late.wgsl", shaders::LayerStage::Late, "late").has_value());

    scene::Scene scene;
    scene.post.bloomEnabled = false;
    comp::LayerStack stack;
    comp::ShapeLayer& plate = stack.addShape(comp::ShapeKind::Rectangle); // solid, so that no edge mixes with the picture
    plate.size = {0.5f, 0.5f};
    plate.color = {1.0f, 0.5f, 0.0f, 1.0f};
    comp::TextLayer& words = stack.addText("II");
    words.size = 0.3f;
    words.color = glm::vec4(1.0f);
    compositor.setInput(&stack, 0.0);

    std::uint64_t frame = 0;
    const auto shot = [&](float late) {
        params.find("shader/late/opacity")->setBaseComponent(0, late);
        FrameTime time{};
        time.frameIndex = frame++;
        params.resetFinals();
        layers.update(time, shaders::StdUniforms{});
        const rendering::ShaderFrameInputs inputs{&layers, nullptr};
        auto image = renderer.renderToImage(scene, time, 160, 90, &inputs);
        REQUIRE(image.has_value());
        CHECK((*made)->errorCount() == 0);
        return std::move(*image);
    };
    shot(1.0f); // warm-up
    const gpu::Image8 off = shot(0.0f);
    const gpu::Image8 on = shot(1.0f);
    const auto same = [&](std::uint32_t x, std::uint32_t y) { return std::equal(off.pixel(x, y), off.pixel(x, y) + 4, on.pixel(x, y)); };
    CHECK_FALSE(same(5, 5)); // the picture is changed
    int white = 0;
    int moved = 0;
    for (std::uint32_t y = 28; y < 62; ++y) { // well inside the plate
        for (std::uint32_t x = 63; x < 97; ++x) {
            moved += same(x, y) ? 0 : 1;
            white += on.pixel(x, y)[2] > 250 ? 1 : 0;
        }
    }
    CHECK(moved == 0);
    CHECK(white > 10); // and the words are there
}
