// Compressed GPU textures (ADR-3124): the content key and what invalidates it, the cache file and what a reader refuses,
// the encoder's round trip (PSNR on a generated image), sRGB against linear, normal maps, and the background
// compressor's disk cache and live-show pause. Every image here is generated; nothing is read from the asset library.

#include "assets/texture_compression.hpp"
#include "core/image_mips.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

// A map with the features compression is judged on: smooth gradients (banding), a hard edge (ringing), and
// deterministic fine noise (detail).
scene::TextureData testImage(std::uint32_t w, std::uint32_t h, scene::TextureFormat format, std::uint32_t seed = 1) {
    scene::TextureData t;
    t.name = "generated";
    t.width = w;
    t.height = h;
    t.format = format;
    t.data.resize(static_cast<std::size_t>(w) * h * 4);
    std::uint32_t state = seed * 2654435761u + 12345u;
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            state = state * 1664525u + 1013904223u;
            const int noise = static_cast<int>((state >> 24) & 15u) - 8;
            const float u = static_cast<float>(x) / static_cast<float>(w);
            const float v = static_cast<float>(y) / static_cast<float>(h);
            const bool edge = (x / 32 + y / 32) % 2 == 0;
            std::uint8_t* p = t.data.data() + (static_cast<std::size_t>(y) * w + x) * 4;
            p[0] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(u * 255.0f) + noise, 0, 255));
            p[1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(v * 200.0f) + 30 + noise, 0, 255));
            p[2] = static_cast<std::uint8_t>(edge ? 200 : 60);
            p[3] = 255;
        }
    }
    return t;
}

// A tangent-space normal map from a field of round bumps, encoded the usual way (n * 0.5 + 0.5).
scene::TextureData normalMap(std::uint32_t w, std::uint32_t h) {
    scene::TextureData t;
    t.name = "generated-normal";
    t.width = w;
    t.height = h;
    t.format = scene::TextureFormat::Rgba8Unorm;
    t.data.resize(static_cast<std::size_t>(w) * h * 4);
    const auto height = [&](float x, float y) {
        return 0.5f * std::sin(x * 0.19f) * std::cos(y * 0.13f) + 0.25f * std::sin((x + y) * 0.41f);
    };
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const float fx = static_cast<float>(x);
            const float fy = static_cast<float>(y);
            const float dx = height(fx + 1.0f, fy) - height(fx - 1.0f, fy);
            const float dy = height(fx, fy + 1.0f) - height(fx, fy - 1.0f);
            float nx = -dx * 2.0f;
            float ny = -dy * 2.0f;
            float nz = 1.0f;
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            nx /= len;
            ny /= len;
            nz /= len;
            std::uint8_t* p = t.data.data() + (static_cast<std::size_t>(y) * w + x) * 4;
            p[0] = static_cast<std::uint8_t>(std::lround((nx * 0.5f + 0.5f) * 255.0f));
            p[1] = static_cast<std::uint8_t>(std::lround((ny * 0.5f + 0.5f) * 255.0f));
            p[2] = static_cast<std::uint8_t>(std::lround((nz * 0.5f + 0.5f) * 255.0f));
            p[3] = 255;
        }
    }
    return t;
}

double psnrRgb(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    REQUIRE(a.size() == b.size());
    double se = 0.0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.size(); i += 4) {
        for (int c = 0; c < 3; ++c) {
            const double d = static_cast<double>(a[i + c]) - static_cast<double>(b[i + c]);
            se += d * d;
            ++n;
        }
    }
    const double mse = se / static_cast<double>(n);
    return mse <= 0.0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}

fs::path freshDir(const char* name) {
    const fs::path dir = testsupport::processTempDir() / name;
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

} // namespace

TEST_CASE("A compression key is the pixels, size, colour space, role and quality, and nothing else",
          "[texture-compression]") {
    const scene::TextureData a = testImage(64, 64, scene::TextureFormat::Rgba8Srgb);
    const assets::CompressionSettings colour{assets::TextureRole::Color, assets::CompressionQuality::Medium};
    const Hash128 key = assets::compressionKey(a, colour);

    scene::TextureData renamed = a;
    renamed.name = "another name";
    renamed.source = "/Users/someone/elsewhere/map.png";
    CHECK(assets::compressionKey(renamed, colour) == key); // the file's name and place are not its content

    scene::TextureData edited = a;
    edited.data[4 * (17 * 64 + 9) + 1] ^= 1u; // one bit of one texel
    CHECK_FALSE(assets::compressionKey(edited, colour) == key);

    scene::TextureData linear = a;
    linear.format = scene::TextureFormat::Rgba8Unorm;
    CHECK_FALSE(assets::compressionKey(linear, colour) == key);

    CHECK_FALSE(assets::compressionKey(a, {assets::TextureRole::Linear, assets::CompressionQuality::Medium}) == key);
    CHECK_FALSE(assets::compressionKey(a, {assets::TextureRole::Color, assets::CompressionQuality::Fast}) == key);

    // Same bytes, transposed size: a different image.
    scene::TextureData reshaped = testImage(32, 128, scene::TextureFormat::Rgba8Srgb);
    reshaped.data = a.data;
    CHECK_FALSE(assets::compressionKey(reshaped, colour) == key);
}

TEST_CASE("Only 8-bit images with block-aligned sides are compressible", "[texture-compression]") {
    CHECK(assets::compressible(testImage(64, 32, scene::TextureFormat::Rgba8Unorm)));
    CHECK(assets::compressible(testImage(4, 4, scene::TextureFormat::Rgba8Srgb)));
    CHECK_FALSE(assets::compressible(testImage(66, 64, scene::TextureFormat::Rgba8Unorm))); // not a multiple of 4
    CHECK_FALSE(assets::compressible(testImage(2, 2, scene::TextureFormat::Rgba8Unorm)));   // smaller than a block
    scene::TextureData hdr;
    hdr.width = 8;
    hdr.height = 8;
    hdr.format = scene::TextureFormat::Rgba32Float;
    hdr.data.resize(8 * 8 * 16);
    CHECK_FALSE(assets::compressible(hdr));
    CHECK(assets::defaultRole(testImage(8, 8, scene::TextureFormat::Rgba8Srgb)) == assets::TextureRole::Color);
    CHECK(assets::defaultRole(testImage(8, 8, scene::TextureFormat::Rgba8Unorm)) == assets::TextureRole::Linear);
}

TEST_CASE("An encoded texture holds every level of the mip chain at 8 bits a texel, and decodes close to its source",
          "[texture-compression]") {
    const scene::TextureData image = testImage(256, 128, scene::TextureFormat::Rgba8Unorm);
    auto encoded = assets::encodeAstc(image, {assets::TextureRole::Linear, assets::CompressionQuality::Medium}, 2);
    REQUIRE(encoded.has_value());
    CHECK_FALSE(encoded->srgb);
    REQUIRE(encoded->levelCount() == 9); // 256x128 .. 1x1
    std::uint64_t rgbaBytes = 0;
    for (std::uint32_t i = 0; i < encoded->levelCount(); ++i) {
        const std::uint32_t w = std::max(1u, 256u >> i);
        const std::uint32_t h = std::max(1u, 128u >> i);
        INFO("level " << i);
        CHECK(encoded->levels[i].size() == assets::astcLevelBytes(w, h));
        rgbaBytes += static_cast<std::uint64_t>(w) * h * 4;
    }
    // A quarter of RGBA8 at level 0; the chain's tail (levels under a block still take a whole block) adds a little.
    CHECK(encoded->levels[0].size() * 4 == image.data.size());
    CHECK(encoded->bytes() * 4 <= rgbaBytes + 4 * 16 * 8);

    auto decoded = assets::decodeAstcLevel(*encoded, 0);
    REQUIRE(decoded.has_value());
    const double psnr = psnrRgb(image.data, *decoded);
    INFO("PSNR level 0: " << psnr << " dB");
    CHECK(psnr > 38.0);
    // Level 1 decodes to the uncompressed chain's level 1, compressed: the shared filter, not a second one.
    const auto chain = image::mipChainRgba8(image.data, image.width, image.height, false);
    auto level1 = assets::decodeAstcLevel(*encoded, 1);
    REQUIRE(level1.has_value());
    CHECK(psnrRgb(chain[0], *level1) > 38.0);

    // The control: a different image is far from this one, so the threshold above is not met by any decode.
    const scene::TextureData other = testImage(256, 128, scene::TextureFormat::Rgba8Unorm, 7);
    scene::TextureData flipped = other;
    for (std::size_t i = 0; i < flipped.data.size(); i += 4) {
        flipped.data[i] = static_cast<std::uint8_t>(255 - flipped.data[i]);
    }
    CHECK(psnrRgb(image.data, flipped.data) < 20.0);
}

TEST_CASE("sRGB data is encoded in the sRGB profile and linear data in the linear one", "[texture-compression]") {
    // A dark ramp: where sRGB and linear disagree most, and where a wrong profile shows first.
    scene::TextureData ramp;
    ramp.width = 64;
    ramp.height = 64;
    ramp.format = scene::TextureFormat::Rgba8Srgb;
    for (std::uint32_t y = 0; y < 64; ++y) {
        for (std::uint32_t x = 0; x < 64; ++x) {
            const auto v = static_cast<std::uint8_t>(x / 2 + y / 8);
            ramp.data.insert(ramp.data.end(), {v, v, v, 255});
        }
    }
    auto srgb = assets::encodeAstc(ramp, {assets::TextureRole::Color, assets::CompressionQuality::Medium});
    REQUIRE(srgb.has_value());
    CHECK(srgb->srgb);
    auto back = assets::decodeAstcLevel(*srgb, 0);
    REQUIRE(back.has_value());
    CHECK(psnrRgb(ramp.data, *back) > 40.0);
    CHECK((*back)[3] == 255);
    CHECK((*back)[back->size() - 1] == 255);

    // The colour space follows the bytes, not the role: a linear image asked for as Color stays linear.
    scene::TextureData linear = ramp;
    linear.format = scene::TextureFormat::Rgba8Unorm;
    auto asColour = assets::encodeAstc(linear, {assets::TextureRole::Color, assets::CompressionQuality::Fastest});
    REQUIRE(asColour.has_value());
    CHECK_FALSE(asColour->srgb);

    // ASTC's bitstream carries no colour space (the GPU format chosen from `srgb` decides how the hardware decodes it),
    // so the same bytes can give the same level-0 blocks either way; the mip chain cannot: sRGB levels are filtered in
    // linear light, and a level below 0 holds other texels.
    const scene::TextureData detailed = testImage(64, 64, scene::TextureFormat::Rgba8Srgb);
    scene::TextureData detailedLinear = detailed;
    detailedLinear.format = scene::TextureFormat::Rgba8Unorm;
    auto inSrgb = assets::encodeAstc(detailed, {assets::TextureRole::Color, assets::CompressionQuality::Medium});
    auto inLinear = assets::encodeAstc(detailedLinear, {assets::TextureRole::Linear, assets::CompressionQuality::Medium});
    REQUIRE(inSrgb.has_value());
    REQUIRE(inLinear.has_value());
    CHECK(inSrgb->srgb);
    CHECK_FALSE(inLinear->srgb);
    REQUIRE(inLinear->levelCount() == inSrgb->levelCount());
    CHECK(inLinear->levels[1] != inSrgb->levels[1]);

    // The mip chain of sRGB data is filtered in linear light: a black/white checker's level 1 is sRGB 188, not 128.
    std::vector<std::uint8_t> checker;
    for (int i = 0; i < 4; ++i) {
        const std::uint8_t v = (i == 0 || i == 3) ? 255 : 0;
        checker.insert(checker.end(), {v, v, v, 255});
    }
    const auto chain = image::mipChainRgba8(checker, 2, 2, true);
    REQUIRE(chain.size() == 1);
    CHECK(chain[0][0] == 188);
}

TEST_CASE("A normal map survives compression with a small angular error", "[texture-compression]") {
    const scene::TextureData map = normalMap(128, 128);
    auto encoded = assets::encodeAstc(map, {assets::TextureRole::Normal, assets::CompressionQuality::Medium}, 2);
    REQUIRE(encoded.has_value());
    CHECK_FALSE(encoded->srgb);
    auto back = assets::decodeAstcLevel(*encoded, 0);
    REQUIRE(back.has_value());
    const auto unpack = [](const std::uint8_t* p) {
        float v[3];
        for (int c = 0; c < 3; ++c) {
            v[c] = static_cast<float>(p[c]) / 255.0f * 2.0f - 1.0f;
        }
        const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        return std::array<float, 3>{v[0] / len, v[1] / len, v[2] / len};
    };
    double sum = 0.0;
    double worst = 0.0;
    const std::size_t n = map.data.size() / 4;
    for (std::size_t i = 0; i < n; ++i) {
        const auto a = unpack(map.data.data() + i * 4);
        const auto b = unpack(back->data() + i * 4);
        const double dot = std::clamp(static_cast<double>(a[0] * b[0] + a[1] * b[1] + a[2] * b[2]), -1.0, 1.0);
        const double deg = std::acos(dot) * 180.0 / 3.14159265358979;
        sum += deg;
        worst = std::max(worst, deg);
    }
    const double mean = sum / static_cast<double>(n);
    INFO("mean angular error " << mean << " deg, worst " << worst << " deg");
    CHECK(mean < 1.5);
    CHECK(worst < 10.0);
}

TEST_CASE("A cache file reads back as written, and anything else reads as a miss", "[texture-compression]") {
    const fs::path dir = freshDir("texture_compression_files");
    const scene::TextureData image = testImage(32, 32, scene::TextureFormat::Rgba8Srgb);
    const assets::CompressionSettings settings{assets::TextureRole::Color, assets::CompressionQuality::Fastest};
    const Hash128 key = assets::compressionKey(image, settings);
    auto encoded = assets::encodeAstc(image, settings);
    REQUIRE(encoded.has_value());
    const fs::path path = assets::compressedTexturePath(dir, key);
    CHECK(path.parent_path() == dir);
    CHECK(path.filename().string() == key.hex() + ".astc");
    REQUIRE(assets::writeCompressedTexture(path, key, *encoded).has_value());

    auto read = assets::readCompressedTexture(path, key);
    REQUIRE(read.has_value());
    CHECK(read->width == 32);
    CHECK(read->height == 32);
    CHECK(read->srgb);
    CHECK(read->levels == encoded->levels);

    // Another key's name on this file (a hash collision on disk, a renamed file): refused.
    Hash128 other = key;
    other.lo ^= 1;
    CHECK_FALSE(assets::readCompressedTexture(path, other).has_value());
    // Missing.
    CHECK_FALSE(assets::readCompressedTexture(dir / "absent.astc", key).has_value());
    // Truncated.
    const auto size = fs::file_size(path);
    fs::copy_file(path, dir / "cut.astc");
    fs::resize_file(dir / "cut.astc", size - 5);
    CHECK_FALSE(assets::readCompressedTexture(dir / "cut.astc", key).has_value());
    // Trailing bytes.
    fs::copy_file(path, dir / "long.astc");
    {
        std::ofstream(dir / "long.astc", std::ios::binary | std::ios::app) << "x";
    }
    CHECK_FALSE(assets::readCompressedTexture(dir / "long.astc", key).has_value());
    // Another version.
    fs::copy_file(path, dir / "v2.astc");
    {
        std::fstream f(dir / "v2.astc", std::ios::binary | std::ios::in | std::ios::out);
        f.seekp(8);
        const std::uint32_t v = assets::kCompressedTextureVersion + 1;
        f.write(reinterpret_cast<const char*>(&v), sizeof(v));
    }
    CHECK_FALSE(assets::readCompressedTexture(dir / "v2.astc", key).has_value());
    // No temporary is left beside the file.
    for (const auto& e : fs::directory_iterator(dir)) {
        CHECK(e.path().filename().string().find(".tmp") == std::string::npos);
    }
}

TEST_CASE("The project cache folder is hidden inside the project", "[texture-compression]") {
    const fs::path folder = "/Users/someone/Documents/AV Gen/Song";
    const fs::path dir = assets::projectTextureCacheDir(folder);
    CHECK(dir == folder / ".avgen" / "gpu-textures");
    // Save As copies assets/, art/ and references/ (and files the scene names): never a dot-folder.
    CHECK(dir.lexically_relative(folder).begin()->string().starts_with("."));
    CHECK(assets::projectTextureCacheDir({}).empty());
}

TEST_CASE("The compressor encodes off the caller's thread, writes the cache, reads it back, and re-encodes a changed "
          "source",
          "[texture-compression]") {
    const fs::path dir = freshDir("texture_compression_worker");
    auto image = std::make_shared<const scene::TextureData>(testImage(64, 64, scene::TextureFormat::Rgba8Srgb));
    const assets::CompressionSettings settings{assets::TextureRole::Color, assets::CompressionQuality::Fastest};
    const Hash128 key = assets::compressionKey(*image, settings);
    {
        assets::TextureCompressor c({dir, assets::CompressionQuality::Fastest, 1});
        const std::uint64_t g0 = c.generation();
        CHECK(c.request(key, image, assets::TextureRole::Color) == nullptr); // never ready on the first ask
        CHECK(c.request(key, image, assets::TextureRole::Color) == nullptr); // and not queued twice
        c.waitIdle();
        CHECK(c.generation() > g0);
        REQUIRE(c.find(key) != nullptr);
        const auto s = c.stats();
        CHECK(s.encoded == 1);
        CHECK(s.written == 1);
        CHECK(s.loadedFromDisk == 0);
        CHECK(s.pending == 0);
        CHECK(fs::exists(assets::compressedTexturePath(dir, key)));
        // What the worker made is what a direct encode makes.
        auto direct = assets::encodeAstc(*image, settings);
        REQUIRE(direct.has_value());
        CHECK(c.find(key)->levels == direct->levels);
        // retain() drops what is not listed from memory; the file stays.
        c.retain({});
        CHECK(c.find(key) == nullptr);
        CHECK(fs::exists(assets::compressedTexturePath(dir, key)));
    }
    {
        // A new session over the same folder: read, not encoded.
        assets::TextureCompressor c({dir, assets::CompressionQuality::Fastest, 1});
        c.request(key, image, assets::TextureRole::Color);
        c.waitIdle();
        REQUIRE(c.find(key) != nullptr);
        CHECK(c.stats().loadedFromDisk == 1);
        CHECK(c.stats().encoded == 0);

        // The source changes (one texel): a new key, so a new encode; the old file is simply never asked for.
        scene::TextureData edited = *image;
        edited.data[0] = static_cast<std::uint8_t>(edited.data[0] + 40);
        const Hash128 key2 = assets::compressionKey(edited, settings);
        REQUIRE_FALSE(key2 == key);
        c.request(key2, std::make_shared<const scene::TextureData>(edited), assets::TextureRole::Color);
        c.waitIdle();
        REQUIRE(c.find(key2) != nullptr);
        CHECK(c.stats().encoded == 1);
        CHECK(fs::exists(assets::compressedTexturePath(dir, key2)));
    }
}

TEST_CASE("While encoding is paused (a show) nothing is encoded, a cached file is still read, and the queue resumes",
          "[texture-compression]") {
    const fs::path dir = freshDir("texture_compression_pause");
    const assets::CompressionSettings settings{assets::TextureRole::Linear, assets::CompressionQuality::Fastest};
    auto cached = std::make_shared<const scene::TextureData>(testImage(32, 32, scene::TextureFormat::Rgba8Unorm, 3));
    auto fresh = std::make_shared<const scene::TextureData>(testImage(32, 32, scene::TextureFormat::Rgba8Unorm, 4));
    const Hash128 cachedKey = assets::compressionKey(*cached, settings);
    const Hash128 freshKey = assets::compressionKey(*fresh, settings);
    {
        auto e = assets::encodeAstc(*cached, settings);
        REQUIRE(e.has_value());
        REQUIRE(assets::writeCompressedTexture(assets::compressedTexturePath(dir, cachedKey), cachedKey, *e).has_value());
    }
    assets::TextureCompressor c({dir, assets::CompressionQuality::Fastest, 1});
    c.setEncodingAllowed(false);
    c.request(freshKey, fresh, assets::TextureRole::Linear);
    c.request(cachedKey, cached, assets::TextureRole::Linear);
    c.waitIdle();
    CHECK(c.find(cachedKey) != nullptr); // on disk: read during the show
    CHECK(c.find(freshKey) == nullptr);  // not encoded during the show
    auto s = c.stats();
    CHECK(s.encoded == 0);
    CHECK(s.loadedFromDisk == 1);
    CHECK(s.deferred == 1);
    CHECK(s.pending == 1);
    c.setEncodingAllowed(true);
    c.waitIdle();
    CHECK(c.find(freshKey) != nullptr);
    s = c.stats();
    CHECK(s.encoded == 1);
    CHECK(s.deferred == 0);
    CHECK(s.pending == 0);
}

TEST_CASE("An image that cannot be compressed is refused, and the compressor does not retry it",
          "[texture-compression]") {
    const scene::TextureData odd = testImage(30, 30, scene::TextureFormat::Rgba8Unorm);
    CHECK_FALSE(assets::encodeAstc(odd, {}).has_value());
    assets::TextureCompressor c({{}, assets::CompressionQuality::Fastest, 1});
    const Hash128 key = assets::compressionKey(odd, {});
    c.request(key, std::make_shared<const scene::TextureData>(odd), assets::TextureRole::Linear);
    c.waitIdle();
    CHECK(c.find(key) == nullptr);
    CHECK(c.stats().failed == 1);
    c.request(key, std::make_shared<const scene::TextureData>(odd), assets::TextureRole::Linear);
    c.waitIdle();
    CHECK(c.stats().failed == 1);
}
