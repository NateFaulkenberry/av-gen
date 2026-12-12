#include "api/open_for_write.hpp"
#include "assets/exr.hpp"

#include <tinyexr.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

namespace avgen::assets {

namespace {

std::string takeError(const char* err, const char* fallback) {
    std::string message = err != nullptr ? err : fallback;
    if (err != nullptr) {
        FreeEXRErrorMessage(err);
    }
    return message;
}

} // namespace

Result<void> writeExr(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                      std::span<const float> rgba, bool half) {
    if (width == 0 || height == 0) {
        return fail("writeExr: empty image ({}x{})", width, height);
    }
    if (rgba.size() != static_cast<std::size_t>(width) * height * 4) {
        return fail("writeExr: expected {} floats for {}x{} RGBA, got {}", static_cast<std::size_t>(width) * height * 4,
                    width, height, rgba.size());
    }
    // ADR-2208: encoded in memory, then one atomic write, so tinyexr never touches the filesystem and there is no staging
    // name for a link to be planted at. The bytes are the ones SaveEXR would have written (it encodes the same way).
    unsigned char* encoded = nullptr;
    const char* err = nullptr;
    const int size = SaveEXRToMemory(rgba.data(), static_cast<int>(width), static_cast<int>(height), 4, half ? 1 : 0,
                                     &encoded, &err);
    if (size <= 0 || encoded == nullptr) {
        return fail("cannot write '{}': {} (tinyexr {})", path.string(), takeError(err, "unknown error"), size);
    }
    const std::unique_ptr<unsigned char, decltype(&std::free)> owned(encoded, &std::free);
    return api::writeFileAtomic(path, std::string_view(reinterpret_cast<const char*>(encoded), static_cast<std::size_t>(size)));
}

Result<scene::TextureData> readExr(const std::filesystem::path& path) {
    float* pixels = nullptr;
    int width = 0;
    int height = 0;
    const char* err = nullptr;
    const int ret = LoadEXR(&pixels, &width, &height, path.string().c_str(), &err);
    if (ret != TINYEXR_SUCCESS || pixels == nullptr) {
        return fail("cannot read '{}': {} (tinyexr {})", path.string(), takeError(err, "unknown error"), ret);
    }
    std::unique_ptr<float, decltype(&std::free)> owned(pixels, &std::free);
    if (width <= 0 || height <= 0) {
        return fail("cannot read '{}': bad size {}x{}", path.string(), width, height);
    }
    scene::TextureData tex;
    tex.name = path.filename().string();
    tex.width = static_cast<std::uint32_t>(width);
    tex.height = static_cast<std::uint32_t>(height);
    tex.format = scene::TextureFormat::Rgba32Float;
    const std::size_t bytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4 * sizeof(float);
    tex.data.resize(bytes);
    std::memcpy(tex.data.data(), pixels, bytes);
    return tex;
}


Result<void> writeExrLayers(const std::filesystem::path& path, std::uint32_t width,
                            std::uint32_t height, std::span<const ExrChannel> channels) {
    if (width == 0 || height == 0) return fail("exr: {}x{} is not an image", width, height);
    if (channels.empty()) return fail("exr: no channels given for '{}'", path.string());
    const std::size_t pixels = static_cast<std::size_t>(width) * height;
    for (std::size_t i = 0; i < channels.size(); ++i) {
        if (channels[i].name.empty()) return fail("exr: channel {} has no name", i);
        if (channels[i].name.size() >= 255) return fail("exr: channel name '{}' is too long", channels[i].name);
        if (channels[i].data.size() != pixels) {
            return fail("exr: channel '{}' has {} values but the image is {}x{}", channels[i].name,
                        channels[i].data.size(), width, height);
        }
        for (std::size_t j = i + 1; j < channels.size(); ++j) {
            if (channels[i].name == channels[j].name) {
                return fail("exr: duplicate channel name '{}'", channels[i].name);
            }
        }
    }

    EXRHeader header;
    InitEXRHeader(&header);
    EXRImage image;
    InitEXRImage(&image);

    const int n = static_cast<int>(channels.size());
    image.num_channels = n;

    // ADR-2245: the channel list goes into the file sorted by name, byte-wise. OpenEXR keeps a header's channels in a
    // sorted map and lays the pixel data out in that order, so a file whose list is in any other order is read with
    // every channel's data under another channel's name -- the path tracer's AOV file put `R,G,B,albedo.*,normal.*,
    // ...` in the order given, and a sorted reader (this repo's own tools/read_exr.py among them) read the normals as
    // infinities and the depth as +-0.008. tinyexr writes data in header order, so sorting the header is sufficient.
    std::vector<std::size_t> order(channels.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return std::strcmp(channels[a].name.c_str(), channels[b].name.c_str()) < 0;
    });
    image.width = static_cast<int>(width);
    image.height = static_cast<int>(height);

    // tinyexr wants planar data, one pointer per channel. The spans are already planar, so this is
    // only an array of pointers -- no copy.
    std::vector<const float*> planes(static_cast<std::size_t>(n));
    for (std::size_t c = 0; c < order.size(); ++c) planes[c] = channels[order[c]].data.data();
    image.images = reinterpret_cast<unsigned char**>(const_cast<float**>(planes.data()));

    std::vector<EXRChannelInfo> infos(static_cast<std::size_t>(n));
    std::vector<int> pixelTypes(static_cast<std::size_t>(n));
    std::vector<int> requested(static_cast<std::size_t>(n));
    for (int c = 0; c < n; ++c) {
        const auto ci = static_cast<std::size_t>(c);
        const ExrChannel& channel = channels[order[ci]];
        std::memset(infos[ci].name, 0, sizeof(infos[ci].name));
        std::strncpy(infos[ci].name, channel.name.c_str(), sizeof(infos[ci].name) - 1);
        // The caller always hands us float; `requested_pixel_types` is what lands in the file, so
        // this is where per-channel half lives -- something writeExr cannot express at all.
        pixelTypes[ci] = TINYEXR_PIXELTYPE_FLOAT;
        requested[ci] = channel.half ? TINYEXR_PIXELTYPE_HALF : TINYEXR_PIXELTYPE_FLOAT;
    }
    header.num_channels = n;
    header.channels = infos.data();
    header.pixel_types = pixelTypes.data();
    header.requested_pixel_types = requested.data();
    header.compression_type = TINYEXR_COMPRESSIONTYPE_ZIP;

    const char* err = nullptr;
    // ADR-2208: encoded in memory, then one atomic write (see writeExr).
    unsigned char* encoded = nullptr;
    const std::size_t size = SaveEXRImageToMemory(&image, &header, &encoded, &err);
    if (size == 0 || encoded == nullptr) {
        const std::string message = err != nullptr ? err : "unknown error";
        if (err != nullptr) {
            FreeEXRErrorMessage(err);
        }
        return fail("exr: could not write '{}': {}", path.string(), message);
    }
    const std::unique_ptr<unsigned char, decltype(&std::free)> owned(encoded, &std::free);
    return api::writeFileAtomic(path, std::string_view(reinterpret_cast<const char*>(encoded), size));
}

} // namespace avgen::assets
