// ADR-3399: a shader layer keeps what it remembers when the size it is drawn at changes.
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "params/parameter_set.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"
#include "shaders/shader_layers.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <memory>
#include <unistd.h>

using namespace avgen;
using Catch::Approx;

namespace {

// `small` is 4x4 whatever the output is, `full` follows the output. Both count their frames in red (1 on the first, a
// tenth on each after); `full` also holds a checkerboard of 0 and 100 in green, written on the first frame and then only
// carried, one texel to one texel. Shows, the same in every pixel (the frame's lens effects move colour between
// neighbours): small's count, full's count, and what is wrong with the checkerboard: the number of texels that are neither
// 0 nor 100, plus 1000 when no 0 is left and 2000 when no 100 is.
const char* kRemembers = R"(/*{ "PASSES": [
  {"TARGET": "small", "PERSISTENT": true, "FLOAT": true, "WIDTH": "4", "HEIGHT": "4"},
  {"TARGET": "full", "PERSISTENT": true, "FLOAT": true},
  {}
] }*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let a = textureLoad(small, vec2<i32>(uv * vec2<f32>(textureDimensions(small))), 0);
    let at = vec2<i32>(uv * vec2<f32>(textureDimensions(full)));
    let b = textureLoad(full, at, 0);
    let first = sys.frameIndex < 0.5;
    if (sys.passIndex < 0.5) {
        return vec4<f32>(a.r + select(0.1, 1.0, first), 0.0, 0.0, 1.0);
    }
    if (sys.passIndex < 1.5) {
        let board = select(b.g, f32((at.x + at.y) % 2) * 100.0, first);
        return vec4<f32>(b.r + select(0.1, 1.0, first), board, 0.0, 1.0);
    }
    let size = vec2<i32>(textureDimensions(full));
    var zeros = 0;
    var hundreds = 0;
    var others = 0;
    for (var y = 0; y < size.y; y++) {
        for (var x = 0; x < size.x; x++) {
            let v = textureLoad(full, vec2<i32>(x, y), 0).g;
            if (v == 0.0) { zeros++; } else if (v == 100.0) { hundreds++; } else { others++; }
        }
    }
    let wrong = f32(others) + select(0.0, 1000.0, zeros == 0) + select(0.0, 2000.0, hundreds == 0);
    return vec4<f32>(textureLoad(small, vec2<i32>(0, 0), 0).r, textureLoad(full, vec2<i32>(0, 0), 0).r, wrong, 1.0);
}
)";

} // namespace

TEST_CASE("a layer's persistent targets keep their contents when the resolution changes", "[gpu][shaders][adr3399]") {
    log::init(log::Level::Warn);
    auto made = gpu::Context::create(gpu::ContextDesc{});
    if (!made) {
        SKIP("no GPU adapter available: " << made.error().message);
    }
    auto ctx = std::move(*made);
    gpu::ShaderLibrary library(*ctx, std::vector<std::filesystem::path>{AVGEN_SHADER_SOURCE_DIR});
    rendering::SceneRenderer renderer(*ctx, library);
    REQUIRE(renderer.init().has_value());
    scene::Scene empty;
    empty.post.bloomEnabled = false;
    params::ParameterSet params;
    shaders::ShaderLayerSet layers{params, 0.0};
    const auto path = std::filesystem::temp_directory_path() / ("avgen_resize_" + std::to_string(getpid()) + ".wgsl");
    std::ofstream(path) << kRemembers;
    const auto id = layers.add(path, shaders::LayerStage::Background, "remembers");
    REQUIRE(id.has_value());

    std::uint64_t frame = 0;
    // One frame at `size` x `size`: the counts, and what is wrong with the checkerboard (0 when nothing is).
    struct Read {
        float small = 0.0f;
        float full = 0.0f;
        float wrong = 0.0f;
    };
    const auto draw = [&](std::uint32_t size) {
        FrameTime time{};
        time.frameIndex = frame++;
        params.resetFinals();
        layers.update(time, shaders::StdUniforms{});
        const rendering::ShaderFrameInputs inputs{&layers, nullptr};
        REQUIRE(renderer.renderToImage(empty, time, size, size, &inputs).has_value());
        CHECK(ctx->errorCount() == 0);
        auto image = gpu::readTextureF16(*ctx, renderer.hdrOutputTexture(), size, size);
        REQUIRE(image.has_value());
        Read r;
        r.small = image->rgba[0];
        r.full = image->rgba[1];
        r.wrong = image->rgba[2];
        return r;
    };

    float count = 0.9f;
    // Up, down to a size that is no simple fraction of it, and back.
    for (const std::uint32_t size : {16u, 16u, 24u, 24u, 10u, 16u, 16u}) {
        INFO("frame " << frame << " at " << size);
        count += 0.1f;
        const Read r = draw(size);
        CHECK(r.small == Approx(count).margin(0.01));
        CHECK(r.full == Approx(count).margin(0.01));
        CHECK(r.wrong == Approx(0.0f).margin(0.01)); // the board is there, its numbers copied and never blended
    }

    // A changed shader still starts from nothing, at a new size as at the old one.
    std::ofstream(path) << kRemembers << "\n// edited\n";
    REQUIRE(layers.reload(*id).has_value());
    const Read r = draw(20);
    CHECK(r.small == Approx(0.1f).margin(0.01));
    CHECK(r.full == Approx(0.1f).margin(0.01));
    std::filesystem::remove(path);
}
