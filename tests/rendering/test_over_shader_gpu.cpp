// ADR-3394: a shader layer that redraws one layer of the 2D composition, on the GPU, in the finished 8-bit picture.
#include "app/engine.hpp"
#include "app/render_job.hpp"
#include "assets/image.hpp"
#include "comp/layer_stack.hpp"
#include "comp/shape_layer.hpp"
#include "comp/text_layer.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "gpu/transient_pool.hpp"
#include "params/parameter_set.hpp"
#include "rendering/composition_renderer.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"
#include "shaders/shader_layers.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>

using namespace avgen;
namespace fs = std::filesystem;
using shaders::LayerStage;

namespace {

constexpr std::uint32_t kW = 320;
constexpr std::uint32_t kH = 180;

std::string over(const std::string& body, const std::string& more = {}) {
    return "/*{ \"INPUTS\": [{\"NAME\": \"words\", \"TYPE\": \"image\"}]" + more +
           " }*/\nfn mainImage(uv: vec2<f32>, p: vec2<f32>) -> vec4<f32> {\n" + body + "\n}\n";
}
const std::string kAsItIs = over("    return textureSampleLevel(words, linearSampler, uv, 0.0);");
const std::string kSwap = over("    let c = textureSampleLevel(words, linearSampler, uv, 0.0);\n    return vec4<f32>(c.b, c.r, c.g, c.a);");
const std::string kAside = over("    return textureSampleLevel(words, linearSampler, uv - vec2<f32>(0.25, 0.0), 0.0);");
// The words in red whose amount is the frames since it began, a tenth each.
const std::string kCounts = "/*{ \"INPUTS\": [{\"NAME\": \"words\", \"TYPE\": \"image\"}], \"PASSES\": [{\"TARGET\": \"acc\", \"PERSISTENT\": true, "
                            "\"FLOAT\": true}, {}] }*/\nfn mainImage(uv: vec2<f32>, p: vec2<f32>) -> vec4<f32> {\n"
                            "    let before = textureSampleLevel(acc, linearSampler, uv, 0.0).r;\n"
                            "    if (sys.passIndex < 0.5) { return vec4<f32>(before + 0.1, 0.0, 0.0, 1.0); }\n"
                            "    return vec4<f32>(before, 0.0, 0.0, 1.0) * textureSampleLevel(words, linearSampler, uv, 0.0).a;\n}\n";

struct Rig {
    std::unique_ptr<gpu::Context> ctx;
    std::unique_ptr<gpu::ShaderLibrary> library;
    std::unique_ptr<rendering::SceneRenderer> renderer;
    std::unique_ptr<rendering::CompositionRenderer> compositor;
    params::ParameterSet params;
    shaders::ShaderLayerSet layers{params, 0.0};
    scene::Scene scene;
    comp::LayerStack stack;
    fs::path folder = testsupport::processTempDir() / "over_shader";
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
        scene.environment.backgroundColor = {0.9f, 0.75f, 0.6f}; // bright: a wrong alpha shows as a dark or light rim
        scene.post.bloomEnabled = false;
        fs::create_directories(folder);
    }
    shaders::ShaderLayer& add(const std::string& name, const std::string& source, std::uint32_t reads) {
        std::ofstream(folder / (name + ".wgsl")) << source;
        const auto id = layers.add(folder / (name + ".wgsl"), LayerStage::Over, name);
        INFO((id ? std::string() : id.error().message));
        REQUIRE(id.has_value());
        layers.find(*id)->source = reads;
        return *layers.find(*id);
    }
    void opacity(const std::string& name, float value) { params.find("shader/" + name + "/opacity")->setBaseComponent(0, value); }
    gpu::Image8 shot(std::uint32_t w = kW, std::uint32_t h = kH) {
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

int worst(const gpu::Image8& a, const gpu::Image8& b) {
    REQUIRE(a.rgba.size() == b.rgba.size());
    int out = 0;
    for (std::size_t i = 0; i < a.rgba.size(); ++i) {
        out = std::max(out, std::abs(static_cast<int>(a.rgba[i]) - static_cast<int>(b.rgba[i])));
    }
    return out;
}

comp::TextLayer& words(Rig& rig) {
    comp::TextLayer& t = rig.stack.addText("Soft");
    t.size = 0.35f;
    t.color = {0.1f, 0.3f, 0.8f, 0.85f};
    t.outlineWidth = 0.03f;
    t.outlineColor = {1.0f, 1.0f, 0.2f, 0.9f};
    t.glowRadius = 0.08f;
    t.glowColor = {0.9f, 0.1f, 0.5f, 0.7f};
    t.shadowOpacity = 0.5f;
    return t;
}

} // namespace

TEST_CASE("words that a shader returns as they are look as they did, soft edges, outline and glow over a bright picture",
          "[gpu][composition][shaders][adr3394]") {
    Rig rig;
    comp::TextLayer& t = words(rig);
    comp::ShapeLayer& disc = rig.stack.addShape(comp::ShapeKind::Ellipse); // over the words, and stays there
    disc.size = {0.2f, 0.2f};
    disc.color = {0.0f, 0.6f, 0.2f, 0.5f};
    disc.glowRadius = 0.05f;
    rig.shot();
    const gpu::Image8 plain = rig.shot();
    rig.add("same", kAsItIs, t.id);
    CHECK(worst(plain, rig.shot()) <= 1);
    t.opacity = 0.4f;
    const gpu::Image8 faded = rig.shot();
    rig.opacity("same", 0.0f);
    CHECK(worst(rig.shot(), faded) <= 1);
    CHECK(worst(plain, faded) > 20);

    // A shape in each blend mode.
    rig.opacity("same", 1.0f);
    rig.layers.layers().front()->source = disc.id;
    for (const comp::BlendMode blend : {comp::BlendMode::Additive, comp::BlendMode::Screen, comp::BlendMode::Multiply}) {
        disc.blend = blend;
        const gpu::Image8 through = rig.shot();
        rig.opacity("same", 0.0f);
        CHECK(worst(rig.shot(), through) <= 1);
        rig.opacity("same", 1.0f);
    }
}

TEST_CASE("nothing of the picture moves by a bit, and nothing is made, while no shader redraws a layer", "[gpu][composition][shaders][adr3394]") {
    Rig rig;
    comp::TextLayer& t = words(rig);
    rig.shot();
    const gpu::Image8 plain = rig.shot();
    const std::size_t textures = rig.renderer->transientPool().size();
    shaders::ShaderLayer& swap = rig.add("swap", kSwap, t.id);
    rig.opacity("swap", 0.0f);
    CHECK(rig.shot().rgba == plain.rgba);
    rig.opacity("swap", 1.0f);
    swap.enabled = false;
    CHECK(rig.shot().rgba == plain.rgba);
    swap.enabled = true;
    swap.source = 999; // a layer that is gone
    CHECK(rig.shot().rgba == plain.rgba);
    CHECK(rig.renderer->transientPool().size() == textures);
    swap.source = t.id;
    CHECK(worst(rig.shot(), plain) > 50);
    // One that never compiled leaves the words plain rather than striping the picture.
    swap.enabled = false;
    rig.add("broken", over("    return notAThing(uv);"), t.id);
    CHECK(rig.shot().rgba == plain.rgba);
}

TEST_CASE("opacity is how much of the effect shows, and effects on one layer apply in order", "[gpu][composition][shaders][adr3394]") {
    Rig rig;
    comp::ShapeLayer& plate = rig.stack.addShape(comp::ShapeKind::Rectangle);
    plate.size = {0.5f, 0.5f};
    plate.color = {0.8f, 0.4f, 0.0f, 1.0f};
    const auto middle = [&] {
        const gpu::Image8 image = rig.shot();
        const std::uint8_t* c = image.pixel(kW / 2, kH / 2);
        return std::array<int, 3>{c[0], c[1], c[2]};
    };
    rig.shot();
    CHECK(middle() == std::array<int, 3>{204, 102, 0});
    rig.add("swap", kSwap, plate.id); // b r g
    CHECK(middle() == std::array<int, 3>{0, 204, 102});
    rig.opacity("swap", 0.5f);
    const auto half = middle();
    CHECK(std::abs(half[0] - 102) <= 1);
    CHECK(std::abs(half[1] - 153) <= 1);
    CHECK(std::abs(half[2] - 51) <= 1);
    rig.opacity("swap", 1.0f);
    rig.add("again", kSwap, plate.id);
    CHECK(middle() == std::array<int, 3>{102, 0, 204});
    // Moved aside, the plate is not where it was.
    rig.opacity("again", 0.0f);
    rig.opacity("swap", 0.0f);
    const gpu::Image8 plain = rig.shot();
    rig.add("aside", kAside, plate.id);
    const gpu::Image8 moved = rig.shot();
    CHECK(std::equal(moved.pixel(kW / 2 + 80, kH / 2), moved.pixel(kW / 2 + 80, kH / 2) + 3, plain.pixel(kW / 2, kH / 2)));
    CHECK(std::equal(moved.pixel(kW / 2 - 40, kH / 2), moved.pixel(kW / 2 - 40, kH / 2) + 3, plain.pixel(4, 4)));
}

TEST_CASE("an effect with a trail starts over when its layer comes back", "[gpu][composition][shaders][adr3394]") {
    Rig rig;
    comp::ShapeLayer& plate = rig.stack.addShape(comp::ShapeKind::Rectangle);
    plate.size = {0.5f, 0.5f};
    plate.color = {1.0f, 1.0f, 1.0f, 1.0f};
    rig.add("counts", kCounts, plate.id);
    const auto red = [&] { return static_cast<int>(rig.shot().pixel(kW / 2, kH / 2)[0]); };
    const std::array<int, 3> first{red(), red(), red()};
    CHECK(first[1] > first[0]);
    CHECK(first[2] > first[1]);
    plate.enabled = false;
    red();
    red();
    plate.enabled = true;
    CHECK(red() == first[0]);
    CHECK(red() == first[1]);
}

TEST_CASE("a render has the redrawn words that the show has", "[gpu][composition][shaders][adr3394][determinism]") {
    Rig rig;
    const fs::path dir = rig.folder / "project";
    fs::remove_all(dir);
    fs::create_directories(dir);
    std::ofstream(dir / "glitch.wgsl") << over("    let row = floor(uv.y * 24.0);\n"
                                               "    let shift = (fract(sin(row * 12.9 + floor(sys.time * 8.0)) * 437.5) - 0.5) * 0.1;\n"
                                               "    return textureSampleLevel(words, linearSampler, uv + vec2<f32>(shift, 0.0), 0.0);");
    const fs::path before = fs::current_path();
    fs::current_path(dir);
    {
        app::Engine engine(app::EngineMode::Offline);
        auto& t = engine.addTextLayer("MATCH", 0.0, 0.0);
        t.size = 0.28f;
        t.pushAuthored();
        engine.renderSettings().width = 160;
        engine.renderSettings().height = 90;
        engine.renderSettings().fps = 30.0;
        engine.renderSettings().startSeconds = 1.0;
        engine.renderSettings().endSeconds = 1.05;
        engine.renderSettings().output = app::RenderOutput::PngSequence;
        engine.renderSettings().outputPath = "frames";
        REQUIRE(engine.applyProjectBlocks({{"shaders", {{{"name", "glitch"}, {"path", (dir / "glitch.wgsl").string()}, {"stage", "over"}, {"source", t.id}}}}}).has_value());
        REQUIRE(engine.saveProject("show.json").has_value());
    }
    {
        auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
        REQUIRE(engine->loadProject("show.json").has_value());
        app::RenderSettings settings = engine->renderSettings();
        settings.preRoll = false; // as the picture it is compared with
        app::RenderJob job(*rig.ctx, *rig.library, std::move(engine), settings, fs::path("."));
        REQUIRE(job.start().has_value());
        REQUIRE(job.run().has_value());
    }
    auto offline = assets::loadImage("frames/frame_000000.png", false);
    REQUIRE(offline.has_value());
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject("show.json").has_value());
    gpu::ShaderLibrary renderShaders = rig.library->forRenders(); // as the job draws
    rendering::SceneRenderer renderer(*rig.ctx, renderShaders);
    REQUIRE(renderer.init().has_value());
    renderer.setOverlay(rig.compositor.get());
    rendering::QualityTier tier = rendering::QualityTier::Offline;
    REQUIRE(rendering::qualityTierFromName(engine.renderSettings().tier, tier));
    renderer.setQuality(tier);
    renderer.setOfflineDeliverable(true);
    engine.setViewport(160, 90);
    const auto at = [&](double seconds) {
        FixedStepClock clock(30.0);
        clock.restartAt(seconds);
        const FrameTime time = engine.tick(clock);
        engine.update(time);
        rig.compositor->setInput(&engine.layers(), engine.timelineClock().seconds);
        const rendering::ShaderFrameInputs inputs{&engine.shaderLayers(), nullptr};
        auto image = renderer.renderToImage(engine.scene(), time, 160, 90, &inputs);
        REQUIRE(image.has_value());
        return std::move(*image);
    };
    const gpu::Image8 live = at(1.0);
    CHECK(std::equal(live.rgba.begin(), live.rgba.end(), offline->data.begin(), offline->data.end()));
    CHECK(worst(at(3.3), live) > 50); // the slices moved
    CHECK(at(1.0).rgba == live.rgba);
    fs::current_path(before);
}

TEST_CASE("what redrawing words costs at 4K", "[.perf][adr3394]") {
    Rig rig;
    rig.compositor->setTimeline(&rig.renderer->timeline());
    comp::TextLayer& t = words(rig);
    rig.add("same", kAsItIs, t.id);
    double with = 0.0;
    double without = 0.0;
    for (int i = 0; i < 40; ++i) {
        rig.opacity("same", i < 20 ? 0.0f : 1.0f);
        rig.shot(3840, 2160);
        double ms = 0.0;
        rig.renderer->timeline().collect();
        for (const char* pass : {"composition", "shaderlayer/over"}) {
            ms += std::max(0.0, rig.renderer->timeline().msFor(pass));
        }
        (i < 20 ? without : with) = i % 20 > 5 ? ms : 0.0;
    }
    WARN("composition and effect at 3840x2160: " << without << " ms without, " << with << " ms with; textures " << rig.renderer->transientPool().size());
}
