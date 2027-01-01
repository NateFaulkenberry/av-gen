// ADR-3459: the opening mixed into the picture Syphon and NDI are given: black and the logo first, then the scene as far
// as it has come, then the scene untouched. Skipped without an adapter.
#include "core/log.hpp"
#include "core/opening_art.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/opening_mix.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <vector>

using namespace avgen;

namespace {
constexpr std::uint32_t kWidth = 640, kHeight = 360;

// One colour all over, as the editor's final picture: blue 200, green 100, red 40.
wgpu::Texture scene(gpu::Context& ctx) {
    wgpu::TextureDescriptor desc{};
    desc.size = {kWidth, kHeight, 1};
    desc.format = wgpu::TextureFormat::BGRA8Unorm;
    desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
    wgpu::Texture t = ctx.device().CreateTexture(&desc);
    const std::vector<std::uint32_t> pixels(kWidth * kHeight, 0xff2864c8u);
    wgpu::TexelCopyTextureInfo to{};
    to.texture = t;
    wgpu::TexelCopyBufferLayout layout{};
    layout.bytesPerRow = kWidth * 4;
    layout.rowsPerImage = kHeight;
    const wgpu::Extent3D size{kWidth, kHeight, 1};
    ctx.queue().WriteTexture(&to, pixels.data(), pixels.size() * 4, &layout, &size);
    return t;
}
} // namespace

TEST_CASE("the opening over a picture is the logo's own pixels on the scene as far as it has come", "[gpu][outputs][opening]") {
    log::init(log::Level::Warn);
    auto made = gpu::Context::create(gpu::ContextDesc{});
    if (!made) {
        SKIP("no GPU adapter available: " << made.error().message);
    }
    gpu::Context& ctx = **made;
    gpu::ShaderLibrary shaders(ctx, std::vector<std::filesystem::path>{AVGEN_SHADER_SOURCE_DIR});
    rendering::OpeningMix mix(ctx, shaders);
    const wgpu::Texture under = scene(ctx);

    core::OpeningArt art(kWidth, kHeight);
    const auto box = art.box();
    std::vector<std::uint32_t> logo(static_cast<std::size_t>(box.width) * static_cast<std::size_t>(box.height));
    for (const auto& m : {rendering::OpeningMix::Moment{3.2, 1.0, 0.0}, {5.0, 0.4, 0.02}, {6.0, 0.0, 0.5}, {7.0, 0.0, 1.0}}) {
        auto picture = mix.draw(under, m);
        REQUIRE(picture.has_value());
        auto read = gpu::readTexture8(ctx, *picture, kWidth, kHeight, true);
        REQUIRE(read.has_value());
        art.draw(m.seconds, m.keep, logo.data(), box.width);
        int worst = 0;
        for (int y = 0; y < static_cast<int>(kHeight); ++y) {
            for (int x = 0; x < static_cast<int>(kWidth); ++x) {
                const bool in = m.keep > 0.0 && x >= box.x && y >= box.y && x < box.x + box.width && y < box.y + box.height;
                const std::uint32_t over = in ? logo[static_cast<std::size_t>((y - box.y) * box.width + x - box.x)] : 0u;
                const auto* px = &read->rgba[(static_cast<std::size_t>(y) * kWidth + static_cast<std::size_t>(x)) * 4];
                const double want[3] = {40 * m.shown + (over >> 16 & 255u), 100 * m.shown + (over >> 8 & 255u),
                                        200 * m.shown + (over & 255u)};
                for (int c = 0; c < 3; ++c) {
                    worst = std::max(worst, std::abs(static_cast<int>(px[c]) - static_cast<int>(std::lround(std::min(want[c], 255.0)))));
                }
            }
        }
        INFO("at " << m.seconds);
        CHECK(worst <= 1);
    }
}
