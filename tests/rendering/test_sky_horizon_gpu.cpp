// The horizon of the procedural sky. A scene with nothing in it, the camera level, looking at the horizon: the rows
// across it must fade, never step, and a dark sky must have a dark lower hemisphere. The step used to be a 0.06 wide
// smoothstep from the horizon colour to the ground colour (about 3.4 degrees), which reads as the edge of the world
// whenever the two differ, and they do by default (a hazy horizon over a near-black ground).
#include "core/log.hpp"
#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>

using namespace avgen;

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

scene::Scene emptyNight(bool darkHorizon) {
    scene::Scene s;
    s.environment.showSkybox = true;
    s.environment.sky.showBackground = true;
    s.environment.gridIntensity = 0.0f;
    s.environment.sky.zenithColor = {0.012f, 0.022f, 0.06f}; // "dark navy"
    if (darkHorizon) {
        s.environment.sky.horizonColor = {0.02f, 0.035f, 0.08f};
    } // else the horizon stays at its default haze, which is what an agent that sets only the zenith leaves
    s.post.bloomEnabled = false;
    s.post.tonemap = scene::TonemapOperator::Clamp;
    s.camera.position = {0.0f, 1.7f, 0.0f};
    s.camera.target = {0.0f, 1.7f, -10.0f}; // level: the horizon is the middle row
    return s;
}

gpu::Image8 render(const scene::Scene& s, const char* name) {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    FrameTime t{};
    auto img = renderer.renderToImage(s, t, 256, 256);
    REQUIRE(img.has_value());
    if (const char* dump = std::getenv("AVGEN_SKY_HORIZON_DUMP")) {
        (void)gpu::writePpm(*img, std::filesystem::path(dump) / (std::string(name) + ".ppm"));
    }
    return *img;
}

float luma(const gpu::Image8& img, std::uint32_t y) {
    const std::uint8_t* p = img.pixel(img.width / 2, y);
    return 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2];
}

// The largest change in luminance (8-bit levels) between two neighbouring rows, over the rows around the horizon.
float steepestRow(const gpu::Image8& img) {
    float worst = 0.0f;
    for (std::uint32_t y = img.height / 2 - 40; y < img.height / 2 + 40; ++y) {
        worst = std::max(worst, std::abs(luma(img, y + 1) - luma(img, y)));
    }
    return worst;
}

} // namespace

TEST_CASE("the horizon fades into the ground, with no step", "[sky][gpu][horizon]") {
    for (const bool darkHorizon : {false, true}) {
        const gpu::Image8 img = render(emptyNight(darkHorizon), darkHorizon ? "dark_horizon" : "default_horizon");
        const float step = steepestRow(img);
        INFO((darkHorizon ? "dark horizon" : "default horizon") << ": steepest row-to-row luminance change " << step);
        CHECK(step <= 3.0f);
    }
}

TEST_CASE("a dark sky has a dark lower hemisphere", "[sky][gpu][horizon]") {
    const gpu::Image8 img = render(emptyNight(true), "dark_lower");
    float brightest = 0.0f;
    for (std::uint32_t y = img.height / 2 + 4; y < img.height; ++y) {
        brightest = std::max(brightest, luma(img, y));
    }
    INFO("brightest row below the horizon, 8-bit levels: " << brightest);
    // The horizon itself is ~52 levels here; the default ground (0.045) alone reads 58, which is the bug.
    // Nothing below the horizon outshines the horizon row itself.
    CHECK(brightest <= luma(img, img.height / 2 - 2) + 3.0f);
}
