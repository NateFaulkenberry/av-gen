// Compressed GPU textures on pixels (ADR-3124).
//
//   * which block-compressed families this machine's adapter exposes, and that the device was given ASTC;
//   * a model wearing a generated 2K PBR set (baseColor, normal, ORM, emissive) through material.set_textures, drawn
//     with compression off and on: the first compressed-on frame is still RGBA8 (nothing waits), the encoded set swaps
//     in afterwards, the picture matches the RGBA8 picture within a tolerance, and the textures' GPU memory falls by
//     about 4x -- by the renderer's own count and by Dawn's;
//   * a terrain's ground maps (the program-texture arrays) swap to ASTC the same way;
//   * a second renderer over the same cache folder reads the files instead of encoding, during a show.

#include "assets/asset_registry.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/resource_stats.hpp"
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
    log::init(log::Level::Warn);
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
};

std::uint8_t clampByte(float v) { return static_cast<std::uint8_t>(std::clamp(std::lround(v), 0l, 255l)); }

// Generated maps, deterministic. `kind`: 0 baseColor, 1 normal, 2 ORM, 3 emissive.
std::vector<std::uint8_t> generatedMap(std::uint32_t n, int kind) {
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(n) * n * 4);
    std::uint32_t state = 0x9E3779B9u + static_cast<std::uint32_t>(kind);
    for (std::uint32_t y = 0; y < n; ++y) {
        for (std::uint32_t x = 0; x < n; ++x) {
            state = state * 1664525u + 1013904223u;
            const float grain = static_cast<float>((state >> 24) & 15u) - 7.5f;
            const float u = static_cast<float>(x) / static_cast<float>(n);
            const float v = static_cast<float>(y) / static_cast<float>(n);
            std::uint8_t* p = rgba.data() + (static_cast<std::size_t>(y) * n + x) * 4;
            switch (kind) {
            case 0: { // warm/cool bands, tiles, grain
                const bool tile = ((x * 8 / n) + (y * 8 / n)) % 2 == 0;
                p[0] = clampByte(60.0f + 160.0f * u + grain);
                p[1] = clampByte((tile ? 150.0f : 90.0f) + grain);
                p[2] = clampByte(200.0f - 150.0f * v + grain);
                break;
            }
            case 1: { // bumps
                const float fx = u * 40.0f;
                const float fy = v * 40.0f;
                float nx = -0.35f * std::cos(fx) * std::cos(fy);
                float ny = 0.35f * std::sin(fx) * std::sin(fy);
                float nz = 1.0f;
                const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                p[0] = clampByte((nx / len * 0.5f + 0.5f) * 255.0f);
                p[1] = clampByte((ny / len * 0.5f + 0.5f) * 255.0f);
                p[2] = clampByte((nz / len * 0.5f + 0.5f) * 255.0f);
                break;
            }
            case 2: // occlusion, roughness, metallic
                p[0] = clampByte(230.0f + grain);
                p[1] = clampByte(80.0f + 120.0f * v + grain);
                p[2] = clampByte(u > 0.5f ? 40.0f : 0.0f);
                break;
            default: // a faint emissive
                p[0] = clampByte(10.0f * u);
                p[1] = clampByte(6.0f * v);
                p[2] = 0;
                break;
            }
            p[3] = 255;
        }
    }
    return rgba;
}

struct ModelFixture {
    fs::path dir;
    assets::AssetRegistry registry;
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<scene::Composition> comp;
    fs::path glb;

    explicit ModelFixture(std::uint32_t size)
        : dir(testsupport::processTempDir() / ("texture_compression_gpu_" + std::to_string(size))), registry(dir) {
        fs::create_directories(dir / "art");
        const char* names[] = {"base.png", "normal.png", "orm.png", "emissive.png"};
        for (int k = 0; k < 4; ++k) {
            if (!fs::exists(dir / "art" / names[k])) {
                REQUIRE(assets::writePng(dir / "art" / names[k], size, size, generatedMap(size, k)).has_value());
            }
        }
        testsupport::GlbMesh slab;
        slab.node = "slab";
        slab.material = "Slab";
        slab.color = glm::vec3(1.0f);
        slab.roughness = 1.0f;
        slab.emissive = glm::vec3(1.0f);
        testsupport::appendPlane(slab, {-1.0f, -1.0f}, {1.0f, 1.0f}, 0.0f);
        slab.baseColorTexture.width = 2;
        slab.baseColorTexture.height = 2;
        slab.baseColorTexture.rgba = std::vector<std::uint8_t>(16, 255);
        glb = testsupport::writeMeshesGlb("texture_compression_gpu_slab", std::vector{slab});
        fs::copy_file(glb, dir / "slab.glb", fs::copy_options::overwrite_existing);
        nlohmann::json node{{"name", "slab"},
                            {"kind", "gltf"},
                            {"asset", "slab.glb"},
                            {"position", {0.0, 0.0, 0.0}},
                            {"rotation", {90.0, 0.0, 0.0}},
                            {"scale", {1.6, 1.6, 1.6}}};
        node["materialTextures"] = {{"Slab",
                                     {{"baseColor", {{"asset", "art/base.png"}}},
                                      {"normal", {{"asset", "art/normal.png"}}},
                                      {"orm", {{"asset", "art/orm.png"}}},
                                      {"emissive", {{"asset", "art/emissive.png"}}}}}};
        const nlohmann::json document{
            {"format", "avgen-scene"},
            {"version", 1},
            {"name", "texture-compression"},
            {"camera", {{"mode", 1}, {"position", {0.0, 0.0, 5.0}}, {"target", {0.0, 0.0, 0.0}}, {"fov", 45.0}}},
            {"environment", {{"background", {0.0, 0.0, 0.0}}, {"intensity", 1.0}}},
            {"nodes", {node}}};
        auto loaded = scene::Composition::fromJson(document, registry);
        if (!loaded) {
            FAIL(loaded.error().message);
        }
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        for (int i = 0; i < 3; ++i) {
            params.resetFinals();
            FrameTime t{};
            t.renderTime = 1.0;
            comp->update(t);
        }
    }
    ~ModelFixture() {
        comp.reset();
        fs::remove(glb);
    }
};

struct Diff {
    double mean = 0.0;     // mean absolute channel difference over the region
    double p99 = 0.0;      // 99th percentile of the per-pixel max channel difference
    std::size_t lit = 0;   // pixels in the region that are not background
};

Diff compare(const gpu::Image8& a, const gpu::Image8& b) {
    REQUIRE(a.width == b.width);
    REQUIRE(a.height == b.height);
    std::vector<int> perPixel;
    double sum = 0.0;
    Diff d;
    for (std::uint32_t y = 0; y < a.height; ++y) {
        for (std::uint32_t x = 0; x < a.width; ++x) {
            const std::uint8_t* p = a.pixel(x, y);
            const std::uint8_t* q = b.pixel(x, y);
            if (p[0] + p[1] + p[2] > 15) {
                ++d.lit;
            }
            int worst = 0;
            for (int c = 0; c < 3; ++c) {
                const int delta = std::abs(p[c] - q[c]);
                sum += delta;
                worst = std::max(worst, delta);
            }
            perPixel.push_back(worst);
        }
    }
    d.mean = sum / static_cast<double>(perPixel.size() * 3);
    std::sort(perPixel.begin(), perPixel.end());
    d.p99 = perPixel[perPixel.size() * 99 / 100];
    return d;
}

rendering::TextureCompressionSettings compressionOn(const fs::path& cacheDir) {
    rendering::TextureCompressionSettings s;
    s.enabled = true;
    s.cacheDir = cacheDir;
    s.quality = assets::CompressionQuality::Fast;
    return s;
}

} // namespace

TEST_CASE("The adapter's compressed texture families are recorded, and ASTC reaches the device when present",
          "[gpu][texture-compression]") {
    auto ctx = makeContext();
    const gpu::Capabilities& caps = ctx->capabilities();
    const wgpu::Adapter& adapter = ctx->adapter();
    WARN("adapter " << caps.adapterName << " (" << caps.backendName << "): ASTC "
                    << adapter.HasFeature(wgpu::FeatureName::TextureCompressionASTC) << ", ASTC sliced 3D "
                    << adapter.HasFeature(wgpu::FeatureName::TextureCompressionASTCSliced3D) << ", BC "
                    << adapter.HasFeature(wgpu::FeatureName::TextureCompressionBC) << ", BC sliced 3D "
                    << adapter.HasFeature(wgpu::FeatureName::TextureCompressionBCSliced3D) << ", ETC2 "
                    << adapter.HasFeature(wgpu::FeatureName::TextureCompressionETC2) << ", unaligned "
                    << adapter.HasFeature(wgpu::FeatureName::TextureCompressionUnaligned));
    CHECK(caps.textureCompressionAstc == adapter.HasFeature(wgpu::FeatureName::TextureCompressionASTC));
    CHECK(caps.textureCompressionBc == adapter.HasFeature(wgpu::FeatureName::TextureCompressionBC));
    CHECK(caps.textureCompressionEtc2 == adapter.HasFeature(wgpu::FeatureName::TextureCompressionETC2));
    CHECK(ctx->device().HasFeature(wgpu::FeatureName::TextureCompressionASTC) == caps.textureCompressionAstc);
}

TEST_CASE("A 2K PBR set renders the same compressed as uncompressed, in about a quarter of the GPU memory",
          "[gpu][texture-compression]") {
    constexpr std::uint32_t kSize = 2048;
    ModelFixture f(kSize);
    const fs::path cache = f.dir / ".avgen" / "gpu-textures";
    fs::remove_all(cache);

    gpu::Image8 plain;
    rendering::TextureCompressionStats plainStats;
    gpu::MemoryReport plainMemory;
    {
        Harness h;
        if (!h.ctx->capabilities().textureCompressionAstc) {
            SKIP("this adapter has no ASTC");
        }
        plain = h.render(f.comp->scene());
        plainStats = h.renderer.textureCompressionStats();
        plainMemory = gpu::memoryReport(h.ctx->device(), 8);
    }
    gpu::Image8 compressed;
    rendering::TextureCompressionStats beforeSwap;
    rendering::TextureCompressionStats afterSwap;
    gpu::MemoryReport compressedMemory;
    {
        Harness h;
        h.renderer.setTextureCompression(compressionOn(cache));
        {
            // One frame: its upload requests the encodes and draws RGBA8 (an encode finishing later swaps in at the
            // next frame, never inside this one).
            FrameTime t{};
            t.renderTime = 1.0;
            REQUIRE(h.renderer.renderToImage(f.comp->scene(), t, kWidth, kHeight).has_value());
            beforeSwap = h.renderer.textureCompressionStats();
        }
        h.renderer.waitForTextureCompression();
        compressed = h.render(f.comp->scene());
        afterSwap = h.renderer.textureCompressionStats();
        compressedMemory = gpu::memoryReport(h.ctx->device(), 8);
    }
    const auto mb = [](std::uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    WARN("2K set: material textures " << mb(plainStats.materialTextureBytes) << " MiB RGBA8 -> "
                                      << mb(afterSwap.materialTextureBytes) << " MiB ASTC 4x4 ("
                                      << afterSwap.compressedTextures << " of " << afterSwap.materialTextures
                                      << " textures); Dawn texture total " << mb(plainMemory.textureBytes) << " -> "
                                      << mb(compressedMemory.textureBytes) << " MiB");

    // Off: nothing is compressed. On: the four maps are eligible, and all four are compressed after the encode.
    CHECK(plainStats.compressedTextures == 0);
    REQUIRE(plainStats.materialTextures >= 4);
    CHECK(beforeSwap.eligibleTextures >= 4);
    // Nothing waited: after the first frame the 2K encodes are still running (a near-constant map can finish inside the
    // frame and be swapped in before the draws, which is fine; the frame never blocks on one).
    CHECK(beforeSwap.compressedTextures < beforeSwap.eligibleTextures);
    CHECK(beforeSwap.pending > 0);
    CHECK(afterSwap.compressedTextures == beforeSwap.eligibleTextures);
    CHECK(afterSwap.pending == 0);

    // Memory: four 2K maps with full mip chains are 4 x 22.4 MB in RGBA8 and 4 x 5.6 MB in ASTC 4x4.
    CHECK(plainStats.materialTextureBytes >= 4ull * 22'000'000); // at least the four maps
    CHECK(afterSwap.materialTextureBytes * 3 < plainStats.materialTextureBytes);
    if (plainMemory.available && compressedMemory.available) {
        // Dawn's own accounting agrees: the device holds at least 60 MB less texture memory.
        CHECK(plainMemory.textureBytes > compressedMemory.textureBytes + 60ull * 1000 * 1000);
    }

    // The picture: the same within a compression tolerance, and not trivially (the slab is lit and textured).
    const Diff d = compare(plain, compressed);
    INFO("mean " << d.mean << ", p99 " << d.p99 << ", lit " << d.lit);
    CHECK(d.lit > 5000);
    CHECK(d.mean < 1.5);
    CHECK(d.p99 <= 12.0);
    // The cache holds one file per map.
    std::size_t files = 0;
    for (const auto& e : fs::directory_iterator(cache)) {
        files += e.path().extension() == ".astc" ? 1 : 0;
    }
    CHECK(files == beforeSwap.eligibleTextures);

    {
        INFO("a second session over the same cache reads the files, even during a show");
        Harness h;
        auto settings = compressionOn(cache);
        settings.encodingAllowed = false;
        h.renderer.setTextureCompression(settings);
        (void)h.render(f.comp->scene());
        h.renderer.waitForTextureCompression();
        const gpu::Image8 again = h.render(f.comp->scene());
        CHECK(h.renderer.textureCompressionStats().compressedTextures == beforeSwap.eligibleTextures);
        CHECK(compare(compressed, again).mean == 0.0); // the same blocks, the same picture
    }
    {
        INFO("during a show with an empty cache, nothing is encoded and the picture stays RGBA8");
        Harness h;
        auto settings = compressionOn(f.dir / "empty-cache");
        settings.encodingAllowed = false;
        h.renderer.setTextureCompression(settings);
        (void)h.render(f.comp->scene());
        h.renderer.waitForTextureCompression();
        const gpu::Image8 again = h.render(f.comp->scene());
        const auto s = h.renderer.textureCompressionStats();
        CHECK(s.compressedTextures == 0);
        CHECK(s.pending == beforeSwap.eligibleTextures);
        CHECK(compare(plain, again).mean == 0.0);
        fs::remove_all(f.dir / "empty-cache");
    }
}

TEST_CASE("A terrain's ground maps swap to compressed texture arrays", "[gpu][texture-compression][terrain-maps]") {
    const fs::path dir = testsupport::processTempDir() / "texture_compression_terrain_gpu";
    fs::create_directories(dir / "art");
    REQUIRE(assets::writePng(dir / "art/ground.png", 256, 256, generatedMap(256, 0)).has_value());
    REQUIRE(assets::writePng(dir / "art/ground_n.png", 256, 256, generatedMap(256, 1)).has_value());
    assets::AssetRegistry registry{dir};
    params::ParameterSet params;
    params::Modulator modulator;
    nlohmann::json terrain{{"name", "ground"}, {"kind", "terrain"}, {"world", {{"name", "small"}, {"size", {20, 20}}}},
                           {"terrain", {{"chunkSize", 10.0}, {"resolution", 16}, {"lodLevels", 1}}},
                           {"position", {0.0, 0.0, 0.0}}};
    terrain["materialTextures"] = {{"ground",
                                    {{"baseColor", {{"asset", "art/ground.png"}}},
                                     {"normal", {{"asset", "art/ground_n.png"}}},
                                     {"tileMetres", 4.0}}}};
    const nlohmann::json document{
        {"format", "avgen-scene"},
        {"version", 1},
        {"name", "terrain-compression"},
        {"camera", {{"mode", 1}, {"position", {0.0, 40.0, 0.01}}, {"target", {0.0, 0.0, 0.0}}, {"fov", 45.0}}},
        {"environment", {{"background", {0.0, 0.0, 0.0}}, {"intensity", 1.0}}},
        {"nodes", {terrain}}};
    auto loaded = scene::Composition::fromJson(document, registry);
    REQUIRE(loaded.has_value());
    auto comp = std::move(*loaded);
    comp->attach(params, modulator);
    for (int i = 0; i < 3; ++i) {
        params.resetFinals();
        FrameTime t{};
        t.renderTime = 1.0;
        comp->update(t);
    }
    REQUIRE(comp->scene().programTextures.size() == 2);

    gpu::Image8 plain;
    {
        Harness h;
        if (!h.ctx->capabilities().textureCompressionAstc) {
            SKIP("this adapter has no ASTC");
        }
        plain = h.render(comp->scene());
        CHECK(h.renderer.textureCompressionStats().programArraysCompressed == 0);
    }
    Harness h;
    h.renderer.setTextureCompression(compressionOn({})); // no folder: kept in memory
    (void)h.render(comp->scene());
    h.renderer.waitForTextureCompression();
    const gpu::Image8 compressed = h.render(comp->scene());
    const auto s = h.renderer.textureCompressionStats();
    CHECK(s.programArraysCompressed == 2);
    const Diff d = compare(plain, compressed);
    INFO("mean " << d.mean << ", p99 " << d.p99 << ", lit " << d.lit);
    CHECK(d.lit > 3000);
    CHECK(d.mean < 1.5);
    CHECK(d.p99 <= 12.0);
    CHECK(gpu::hashImage(plain) != gpu::hashImage(compressed)); // compressed for real: not the same bytes
}
