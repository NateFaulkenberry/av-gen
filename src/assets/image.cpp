#include "api/open_for_write.hpp"

#include "core/file_fence.hpp"
#include "assets/image.hpp"

#include "assets/exr.hpp"
#include "world/world_map.hpp"

#include <stb_image.h>
#include <stb_image_write.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace avgen::assets {

namespace {

constexpr int kChannels = 4; // every decode/encode path is RGBA

struct StbiFree {
    void operator()(void* p) const noexcept { stbi_image_free(p); }
};
template <typename T>
using StbiPtr = std::unique_ptr<T, StbiFree>;

// Case-insensitive ".exr" test on the extension. An HDRI can arrive with any capitalisation and
// the one that prompted this arrived lower-case; matching only lower-case would have worked today
// and failed on the next asset.
bool isExrPath(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".exr";
}

// stb_image reports failure reasons through a global string; snapshot it immediately after a failed call.
std::string failureReason() {
    const char* reason = stbi_failure_reason();
    return reason != nullptr ? reason : "unknown error";
}

// Copies a tightly packed RGBA buffer decoded by stb into TextureData.
scene::TextureData makeTexture(std::string name, int width, int height, scene::TextureFormat format,
                               const void* pixels) {
    scene::TextureData tex;
    tex.name = std::move(name);
    tex.width = static_cast<std::uint32_t>(width);
    tex.height = static_cast<std::uint32_t>(height);
    tex.format = format;
    // The vector's storage comes from operator new and is therefore aligned for float, so floatPixels()
    // can reinterpret it in place without copying.
    const std::size_t bytes =
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * tex.bytesPerPixel();
    tex.data.resize(bytes);
    std::memcpy(tex.data.data(), pixels, bytes);
    return tex;
}

bool dimensionsOk(int width, int height) {
    // Guard the width*height*bpp product against overflow before allocating.
    if (width <= 0 || height <= 0) {
        return false;
    }
    constexpr std::size_t kMaxPixels = std::size_t{1} << 30; // 1 Gpixel; 16 GiB for float RGBA
    return static_cast<std::size_t>(width) * static_cast<std::size_t>(height) <= kMaxPixels;
}

Result<scene::TextureData> decodeHdrFile(const std::filesystem::path& path, std::string name) {
    int width = 0;
    int height = 0;
    int channels = 0;
    StbiPtr<float> pixels(stbi_loadf(path.string().c_str(), &width, &height, &channels, kChannels));
    if (!pixels) {
        return fail("failed to decode HDR image '{}': {}", path.string(), failureReason());
    }
    if (!dimensionsOk(width, height)) {
        return fail("HDR image '{}' has unsupported dimensions {}x{}", path.string(), width, height);
    }
    return makeTexture(std::move(name), width, height, scene::TextureFormat::Rgba32Float, pixels.get());
}

Result<scene::TextureData> decodeLdrFile(const std::filesystem::path& path, bool srgb, std::string name) {
    int width = 0;
    int height = 0;
    int channels = 0;
    StbiPtr<stbi_uc> pixels(stbi_load(path.string().c_str(), &width, &height, &channels, kChannels));
    if (!pixels) {
        return fail("failed to decode image '{}': {}", path.string(), failureReason());
    }
    if (!dimensionsOk(width, height)) {
        return fail("image '{}' has unsupported dimensions {}x{}", path.string(), width, height);
    }
    return makeTexture(std::move(name), width, height,
                       srgb ? scene::TextureFormat::Rgba8Srgb : scene::TextureFormat::Rgba8Unorm,
                       pixels.get());
}

Result<int> checkedLength(std::span<const std::uint8_t> bytes) {
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return fail("image buffer too large ({} bytes)", bytes.size());
    }
    return static_cast<int>(bytes.size());
}

Result<void> checkRgbaSize(std::uint32_t width, std::uint32_t height, std::size_t elements,
                           const char* what) {
    if (width == 0 || height == 0) {
        return fail("{}: image dimensions must be non-zero (got {}x{})", what, width, height);
    }
    if (width > static_cast<std::uint32_t>(std::numeric_limits<int>::max() / kChannels) ||
        height > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
        return fail("{}: image dimensions {}x{} exceed the encoder limit", what, width, height);
    }
    const std::size_t expected =
        static_cast<std::size_t>(width) * height * static_cast<std::size_t>(kChannels);
    if (elements != expected) {
        return fail("{}: expected {} RGBA elements for {}x{}, got {}", what, expected, width, height,
                    elements);
    }
    return {};
}

void appendToVector(void* context, void* data, int size) {
    auto* out = static_cast<std::vector<std::uint8_t>*>(context);
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    out->insert(out->end(), bytes, bytes + size);
}

} // namespace

Result<scene::TextureData> loadImage(const std::filesystem::path& path, bool srgb) {
    if (auto may = fence::admit(path); !may) { // ADR-3500
        return std::unexpected(may.error());
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return fail("image file not found: '{}'", path.string());
    }
    std::string name = path.filename().string();
    // EXR goes to tinyexr, which this module already links for `writeExr`. stb_image has no EXR
    // decoder at all, so before this an `.exr` fell through to `decodeLdrFile` and came back
    // "unknown image type" -- which is what an `--env foo.exr` or a scene `environment.map`
    // pointing at an EXR did, and it failed *initialisation* rather than degrading. The asset
    // catalogue has classified `.exr` as an "environment" the whole time (asset_catalog.cpp),
    // so the format was advertised and not readable.
    if (isExrPath(path)) {
        auto exr = readExr(path);
        if (!exr) {
            return std::unexpected(exr.error());
        }
        exr->name = std::move(name);
        return exr;
    }
    if (stbi_is_hdr(path.string().c_str()) != 0) {
        return decodeHdrFile(path, std::move(name));
    }
    return decodeLdrFile(path, srgb, std::move(name));
}

Result<std::shared_ptr<const world::HeightImage>> loadHeightImage(const std::filesystem::path& path) {
    if (auto may = fence::admit(path); !may) { // ADR-3500
        return std::unexpected(may.error());
    }
    constexpr int kMaxSide = 8192;
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
    auto out = std::make_shared<world::HeightImage>();
    if (ext == ".exr") {
        auto tex = readExr(path);
        if (!tex) {
            return std::unexpected(tex.error());
        }
        if (tex->width > static_cast<std::uint32_t>(kMaxSide) || tex->height > static_cast<std::uint32_t>(kMaxSide)) {
            return fail("height image '{}': {}x{} is larger than {}x{}", path.string(), tex->width, tex->height, kMaxSide, kMaxSide);
        }
        const std::span<const float> px = floatPixels(*tex);
        out->width = tex->width;
        out->height = tex->height;
        out->samples.resize(static_cast<std::size_t>(out->width) * out->height);
        for (std::size_t i = 0; i < out->samples.size(); ++i) {
            const float v = px[i * 4];
            out->samples[i] = std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
        }
        return std::shared_ptr<const world::HeightImage>(std::move(out));
    }
    int width = 0;
    int height = 0;
    int channels = 0;
    if (stbi_info(path.string().c_str(), &width, &height, &channels) == 0) {
        return fail("height image '{}': cannot read it: {}", path.string(), failureReason());
    }
    if (width <= 0 || height <= 0 || width > kMaxSide || height > kMaxSide) {
        return fail("height image '{}': {}x{} is outside 1..{} on a side", path.string(), width, height, kMaxSide);
    }
    StbiPtr<stbi_us> pixels(stbi_load_16(path.string().c_str(), &width, &height, &channels, 1));
    if (!pixels) {
        return fail("height image '{}': cannot decode it: {}", path.string(), failureReason());
    }
    out->width = static_cast<std::uint32_t>(width);
    out->height = static_cast<std::uint32_t>(height);
    out->samples.resize(static_cast<std::size_t>(width) * height);
    for (std::size_t i = 0; i < out->samples.size(); ++i) {
        out->samples[i] = static_cast<float>(pixels.get()[i]) / 65535.0f;
    }
    return std::shared_ptr<const world::HeightImage>(std::move(out));
}

Result<ImageFacts> probeImage(const std::filesystem::path& path) {
    auto decoded = loadImage(path, true);
    if (!decoded) {
        return std::unexpected(decoded.error());
    }
    ImageFacts facts;
    facts.width = decoded->width;
    facts.height = decoded->height;
    facts.hdr = decoded->format == scene::TextureFormat::Rgba32Float;
    facts.bitDepth = facts.hdr ? 32 : 8;
    facts.channels = 4;
    if (!isExrPath(path)) {
        int w = 0;
        int h = 0;
        int n = 0;
        if (stbi_info(path.string().c_str(), &w, &h, &n) != 0) {
            facts.channels = n;
        }
    }
    // The container is read from the bytes, not trusted from the name.
    std::ifstream in(path, std::ios::binary);
    unsigned char magic[8] = {};
    in.read(reinterpret_cast<char*>(magic), sizeof magic);
    if (isExrPath(path)) {
        facts.container = "exr";
    } else if (magic[0] == 0x89 && magic[1] == 'P') {
        facts.container = "png";
    } else if (magic[0] == 0xFF && magic[1] == 0xD8) {
        facts.container = "jpeg";
    } else if (magic[0] == '#' && magic[1] == '?') {
        facts.container = "hdr";
    } else {
        facts.container = facts.hdr ? "hdr" : "tga";
    }
    return facts;
}

std::string sniffImageContainer(std::span<const std::uint8_t> bytes) {
    const auto starts = [&](std::initializer_list<int> magic, std::size_t at = 0) {
        if (bytes.size() < at + magic.size()) {
            return false;
        }
        std::size_t i = at;
        for (const int m : magic) {
            if (bytes[i++] != static_cast<std::uint8_t>(m)) {
                return false;
            }
        }
        return true;
    };
    const auto text = [&](std::string_view word, std::size_t at = 0) {
        if (bytes.size() < at + word.size()) {
            return false;
        }
        for (std::size_t i = 0; i < word.size(); ++i) {
            if (std::tolower(bytes[at + i]) != std::tolower(static_cast<unsigned char>(word[i]))) {
                return false;
            }
        }
        return true;
    };
    if (starts({0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A})) return "png";
    if (starts({0xFF, 0xD8, 0xFF})) return "jpeg";
    if (text("#?RADIANCE") || text("#?RGBE")) return "hdr";
    if (starts({'R', 'I', 'F', 'F'}) && starts({'W', 'E', 'B', 'P'}, 8)) return "webp";
    if (starts({'I', 'I', 0x2A, 0x00}) || starts({'M', 'M', 0x00, 0x2A})) return "tiff";
    if (text("GIF87a") || text("GIF89a")) return "gif";
    if (starts({'B', 'M'})) return "bmp";
    if (starts({0x76, 0x2F, 0x31, 0x01})) return "exr";
    if (starts({'8', 'B', 'P', 'S'})) return "psd";
    if (starts({'%', 'P', 'D', 'F'})) return "pdf";
    if (starts({'P', 'K', 0x03, 0x04})) return "zip";
    // Text: skip a byte-order mark and leading white space, then look for markup.
    std::size_t at = starts({0xEF, 0xBB, 0xBF}) ? 3 : 0;
    while (at < bytes.size() && at < 512 && std::isspace(bytes[at]) != 0) {
        ++at;
    }
    if (text("<svg", at)) return "svg";
    if (text("<?xml", at) || text("<!--", at)) {
        // An XML prologue or a comment first: SVG if an <svg element follows soon after.
        const std::string_view head(reinterpret_cast<const char*>(bytes.data()), std::min<std::size_t>(bytes.size(), 4096));
        std::string lower(head);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("<svg") != std::string::npos ? "svg" : "xml";
    }
    if (text("<!doctype html", at) || text("<html", at)) return "html";
    return {};
}

Result<ImageSize> imageSizeFromMemory(std::span<const std::uint8_t> bytes) {
    ImageSize header;
    header.container = sniffImageContainer(bytes);
    if (header.container != "png" && header.container != "jpeg" && header.container != "hdr") {
        return fail("not a PNG, JPEG or Radiance HDR image{}",
                    header.container.empty() ? std::string() : " (it is " + header.container + ")");
    }
    const auto length = checkedLength(bytes);
    if (!length) {
        return std::unexpected(length.error());
    }
    int w = 0;
    int h = 0;
    int n = 0;
    if (stbi_info_from_memory(bytes.data(), *length, &w, &h, &n) == 0 || w <= 0 || h <= 0) {
        return fail("the {} header does not read: {}", header.container, failureReason());
    }
    header.width = static_cast<std::uint32_t>(w);
    header.height = static_cast<std::uint32_t>(h);
    header.hdr = header.container == "hdr";
    return header;
}

Result<scene::TextureData> loadImageFromMemory(std::span<const std::uint8_t> bytes, bool srgb,
                                               std::string name) {
    if (bytes.empty()) {
        return fail("image '{}': empty buffer", name);
    }
    const auto length = checkedLength(bytes);
    if (!length) {
        return std::unexpected(length.error());
    }
    int width = 0;
    int height = 0;
    int channels = 0;
    if (stbi_is_hdr_from_memory(bytes.data(), *length) != 0) {
        StbiPtr<float> pixels(
            stbi_loadf_from_memory(bytes.data(), *length, &width, &height, &channels, kChannels));
        if (!pixels) {
            return fail("failed to decode HDR image '{}': {}", name, failureReason());
        }
        if (!dimensionsOk(width, height)) {
            return fail("HDR image '{}' has unsupported dimensions {}x{}", name, width, height);
        }
        return makeTexture(std::move(name), width, height, scene::TextureFormat::Rgba32Float, pixels.get());
    }
    StbiPtr<stbi_uc> pixels(
        stbi_load_from_memory(bytes.data(), *length, &width, &height, &channels, kChannels));
    if (!pixels) {
        return fail("failed to decode image '{}': {}", name, failureReason());
    }
    if (!dimensionsOk(width, height)) {
        return fail("image '{}' has unsupported dimensions {}x{}", name, width, height);
    }
    return makeTexture(std::move(name), width, height,
                       srgb ? scene::TextureFormat::Rgba8Srgb : scene::TextureFormat::Rgba8Unorm,
                       pixels.get());
}

Result<void> writePng(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                      std::span<const std::uint8_t> rgba) {
    if (auto ok = checkRgbaSize(width, height, rgba.size(), "writePng"); !ok) {
        return ok;
    }
    // 113's final read (2): encoded in memory, published with an exclusive temp and a rename (a link at `path` --
    // a planted frame_000000.png -- is replaced, never written through).
    auto png = encodePng(width, height, rgba);
    if (!png) {
        return fail("failed to write PNG '{}': {}", path.string(), png.error().message);
    }
    if (auto r = api::writeFileAtomic(path, std::string_view(reinterpret_cast<const char*>(png->data()), png->size()));
        !r) {
        return fail("failed to write PNG '{}': {}", path.string(), r.error().message);
    }
    return {};
}

Result<std::vector<std::uint8_t>> encodePng(std::uint32_t width, std::uint32_t height,
                                            std::span<const std::uint8_t> rgba) {
    if (auto ok = checkRgbaSize(width, height, rgba.size(), "encodePng"); !ok) {
        return std::unexpected(ok.error());
    }
    std::vector<std::uint8_t> out;
    const int stride = static_cast<int>(width) * kChannels;
    if (stbi_write_png_to_func(appendToVector, &out, static_cast<int>(width), static_cast<int>(height),
                               kChannels, rgba.data(), stride) == 0) {
        return fail("failed to encode PNG ({}x{})", width, height);
    }
    return out;
}

Result<void> writeJpeg(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                       std::span<const std::uint8_t> rgba, int quality) {
    if (auto ok = checkRgbaSize(width, height, rgba.size(), "writeJpeg"); !ok) {
        return ok;
    }
    if (stbi_write_jpg(path.string().c_str(), static_cast<int>(width), static_cast<int>(height), kChannels, rgba.data(), quality) == 0) {
        return fail("failed to write JPEG '{}'", path.string());
    }
    return {};
}

Result<void> writeHdr(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                      std::span<const float> rgba) {
    if (auto ok = checkRgbaSize(width, height, rgba.size(), "writeHdr"); !ok) {
        return ok;
    }
    if (stbi_write_hdr(path.string().c_str(), static_cast<int>(width), static_cast<int>(height), kChannels,
                       rgba.data()) == 0) {
        return fail("failed to write HDR '{}'", path.string());
    }
    return {};
}

std::span<const float> floatPixels(const scene::TextureData& texture) {
    // TextureData stores every format as bytes. The loaders fill `data` through std::vector's allocator
    // (operator new), whose storage satisfies alignof(float), so a float view of the same bytes is a
    // valid reinterpretation as long as the size is a whole number of floats.
    if (texture.format != scene::TextureFormat::Rgba32Float || texture.data.empty() ||
        texture.data.size() % sizeof(float) != 0) {
        return {};
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    return {reinterpret_cast<const float*>(texture.data.data()), texture.data.size() / sizeof(float)};
}

} // namespace avgen::assets
