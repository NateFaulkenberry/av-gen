#include "assets/texture_compression.hpp"

#include "assets/texture_cache_store.hpp"

#include "core/image_mips.hpp"
#include "core/log.hpp"

#include <unistd.h>

#include <astcenc.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <system_error>

namespace avgen::assets {

namespace fs = std::filesystem;

namespace {

constexpr std::array<char, 8> kMagic = {'A', 'V', 'G', 'A', 'S', 'T', 'C', '1'};
constexpr std::uint32_t kMaxSide = 16384;
// Mixed into the key so a newer astc-encoder (whose output may differ) gets new files.
constexpr std::uint32_t kEncoderVersion = (5u << 16) | (7u << 8) | 1u;

float effort(CompressionQuality q, TextureRole role) {
    // Normal maps one step up: three correlated channels whose error reads as lighting, not colour.
    int level = static_cast<int>(q) + (role == TextureRole::Normal ? 1 : 0);
    switch (std::min(level, 3)) {
    case 0: return ASTCENC_PRE_FASTEST;
    case 1: return ASTCENC_PRE_FAST;
    case 2: return ASTCENC_PRE_MEDIUM;
    default: return ASTCENC_PRE_THOROUGH;
    }
}

struct ContextDeleter {
    void operator()(astcenc_context* c) const { astcenc_context_free(c); }
};
using ContextPtr = std::unique_ptr<astcenc_context, ContextDeleter>;

Result<ContextPtr> makeContext(bool srgb, float quality, unsigned threads, unsigned flags) {
    astcenc_config config{};
    const astcenc_profile profile = srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR;
    if (const astcenc_error e = astcenc_config_init(profile, kAstcBlockSize, kAstcBlockSize, 1, quality, flags, &config);
        e != ASTCENC_SUCCESS) {
        return fail("astc-encoder config: {}", astcenc_get_error_string(e));
    }
    astcenc_context* raw = nullptr;
    if (const astcenc_error e = astcenc_context_alloc(&config, threads, &raw, nullptr); e != ASTCENC_SUCCESS) {
        return fail("astc-encoder context: {}", astcenc_get_error_string(e));
    }
    return ContextPtr(raw);
}

Result<std::vector<std::uint8_t>> encodeLevel(astcenc_context* ctx, unsigned threads, std::uint32_t w, std::uint32_t h,
                                              const std::vector<std::uint8_t>& rgba) {
    std::vector<std::uint8_t> out(astcLevelBytes(w, h));
    void* slice = const_cast<std::uint8_t*>(rgba.data()); // astc-encoder only reads its input
    astcenc_image img{w, h, 1, ASTCENC_TYPE_U8, &slice};
    const astcenc_swizzle swizzle{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    std::vector<astcenc_error> errors(threads, ASTCENC_SUCCESS);
    if (threads <= 1) {
        errors[0] = astcenc_compress_image(ctx, &img, &swizzle, out.data(), out.size(), 0);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(threads);
        for (unsigned t = 0; t < threads; ++t) {
            pool.emplace_back([&, t] { errors[t] = astcenc_compress_image(ctx, &img, &swizzle, out.data(), out.size(), t); });
        }
        for (std::thread& t : pool) {
            t.join();
        }
    }
    astcenc_compress_reset(ctx);
    for (const astcenc_error e : errors) {
        if (e != ASTCENC_SUCCESS) {
            return fail("astc-encoder: {}", astcenc_get_error_string(e));
        }
    }
    return out;
}

template <typename T>
void put(std::vector<std::uint8_t>& out, T v) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
    out.insert(out.end(), p, p + sizeof(T));
}
template <typename T>
bool get(const std::vector<std::uint8_t>& in, std::size_t& at, T& v) {
    if (at + sizeof(T) > in.size()) {
        return false;
    }
    std::memcpy(&v, in.data() + at, sizeof(T));
    at += sizeof(T);
    return true;
}

} // namespace

const char* textureRoleName(TextureRole role) {
    switch (role) {
    case TextureRole::Color: return "color";
    case TextureRole::Linear: return "linear";
    case TextureRole::Normal: return "normal";
    }
    return "?";
}

std::uint64_t CompressedTexture::bytes() const {
    std::uint64_t n = 0;
    for (const auto& l : levels) {
        n += l.size();
    }
    return n;
}

std::uint32_t astcBlocksAcross(std::uint32_t texels) { return (texels + kAstcBlockSize - 1) / kAstcBlockSize; }

std::uint64_t astcLevelBytes(std::uint32_t w, std::uint32_t h) {
    return static_cast<std::uint64_t>(astcBlocksAcross(w)) * astcBlocksAcross(h) * kAstcBlockBytes;
}

bool compressible(const scene::TextureData& image) {
    return image.valid() && !image.isHdr() && image.width >= kAstcBlockSize && image.height >= kAstcBlockSize &&
           image.width % kAstcBlockSize == 0 && image.height % kAstcBlockSize == 0 && image.width <= kMaxSide &&
           image.height <= kMaxSide;
}

TextureRole defaultRole(const scene::TextureData& image) {
    return image.format == scene::TextureFormat::Rgba8Srgb ? TextureRole::Color : TextureRole::Linear;
}

Hash128 compressionKey(const scene::TextureData& image, const CompressionSettings& settings) {
    const Hash128 pixels = fastHash128(std::span<const std::uint8_t>(image.data.data(), image.data.size()));
    std::vector<std::uint8_t> header;
    put(header, pixels.lo);
    put(header, pixels.hi);
    put(header, image.width);
    put(header, image.height);
    put(header, static_cast<std::uint8_t>(image.format));
    put(header, static_cast<std::uint8_t>(settings.role));
    put(header, static_cast<std::uint8_t>(settings.quality));
    put(header, kCompressedTextureVersion);
    put(header, kEncoderVersion);
    put(header, kAstcBlockSize);
    return fastHash128(header, 0xA57CA57Cull);
}

Result<CompressedTexture> encodeAstc(const scene::TextureData& image, const CompressionSettings& settings,
                                     unsigned threads) {
    if (!compressible(image)) {
        return fail("texture '{}' ({}x{}) cannot be compressed: 8-bit, sides a multiple of 4", image.name, image.width,
                    image.height);
    }
    threads = std::max(threads, 1u);
    // sRGB data is the sRGB profile whatever the role says: the GPU format must match what the bytes mean.
    const bool srgb = image.format == scene::TextureFormat::Rgba8Srgb;
    auto ctx = makeContext(srgb, effort(settings.quality, settings.role), threads, 0);
    if (!ctx) {
        return std::unexpected(ctx.error());
    }
    CompressedTexture out;
    out.width = image.width;
    out.height = image.height;
    out.srgb = srgb;
    auto level0 = encodeLevel(ctx->get(), threads, image.width, image.height, image.data);
    if (!level0) {
        return std::unexpected(level0.error());
    }
    out.levels.push_back(std::move(*level0));
    const auto chain = image::mipChainRgba8(image.data, image.width, image.height, srgb);
    std::uint32_t w = image.width;
    std::uint32_t h = image.height;
    for (const auto& level : chain) {
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
        // Small levels: one thread (a few blocks are not worth a pool).
        auto encoded = encodeLevel(ctx->get(), w * h >= 256u * 256u ? threads : 1u, w, h, level);
        if (!encoded) {
            return std::unexpected(encoded.error());
        }
        out.levels.push_back(std::move(*encoded));
    }
    return out;
}

Result<std::vector<std::uint8_t>> decodeAstcLevel(const CompressedTexture& texture, std::uint32_t level) {
    if (level >= texture.levels.size()) {
        return fail("level {} of {}", level, texture.levels.size());
    }
    auto ctx = makeContext(texture.srgb, ASTCENC_PRE_FASTEST, 1, ASTCENC_FLG_DECOMPRESS_ONLY);
    if (!ctx) {
        return std::unexpected(ctx.error());
    }
    const std::uint32_t w = std::max(1u, texture.width >> level);
    const std::uint32_t h = std::max(1u, texture.height >> level);
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * h * 4);
    void* slice = rgba.data();
    astcenc_image img{w, h, 1, ASTCENC_TYPE_U8, &slice};
    const astcenc_swizzle swizzle{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    const auto& blocks = texture.levels[level];
    if (const astcenc_error e = astcenc_decompress_image(ctx->get(), blocks.data(), blocks.size(), &img, &swizzle, 0);
        e != ASTCENC_SUCCESS) {
        return fail("astc-encoder decode: {}", astcenc_get_error_string(e));
    }
    return rgba;
}

fs::path compressedTexturePath(const fs::path& dir, const Hash128& key) { return dir / (key.hex() + ".astc"); }

Result<void> writeCompressedTexture(const fs::path& path, const Hash128& key, const CompressedTexture& texture) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        return fail("cannot create {}: {}", path.parent_path().string(), ec.message());
    }
    std::vector<std::uint8_t> header(kMagic.begin(), kMagic.end());
    put(header, kCompressedTextureVersion);
    put(header, texture.width);
    put(header, texture.height);
    put(header, static_cast<std::uint16_t>(texture.levels.size()));
    put(header, static_cast<std::uint16_t>(texture.srgb ? 1 : 0));
    put(header, key.lo);
    put(header, key.hi);
    fs::path tmp = path;
    // The process too: two running copies share the folder (ADR-3385).
    tmp += ".tmp" + std::to_string(::getpid()) + "-" + std::to_string(reinterpret_cast<std::uintptr_t>(&texture));
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            return fail("cannot write {}", tmp.string());
        }
        out.write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(header.size()));
        for (const auto& level : texture.levels) {
            out.write(reinterpret_cast<const char*>(level.data()), static_cast<std::streamsize>(level.size()));
        }
        if (!out) {
            fs::remove(tmp, ec);
            return fail("short write to {}", tmp.string());
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return fail("cannot rename into {}", path.string());
    }
    return {};
}

std::optional<CompressedTexture> readCompressedTexture(const fs::path& path, const Hash128& key) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (bytes.size() < kMagic.size() || !std::equal(kMagic.begin(), kMagic.end(), bytes.begin())) {
        return std::nullopt;
    }
    std::size_t at = kMagic.size();
    std::uint32_t version = 0;
    std::uint16_t levels = 0;
    std::uint16_t srgb = 0;
    Hash128 stored;
    CompressedTexture t;
    if (!get(bytes, at, version) || !get(bytes, at, t.width) || !get(bytes, at, t.height) || !get(bytes, at, levels) ||
        !get(bytes, at, srgb) || !get(bytes, at, stored.lo) || !get(bytes, at, stored.hi)) {
        return std::nullopt;
    }
    if (version != kCompressedTextureVersion || !(stored == key) || t.width == 0 || t.height == 0 ||
        t.width > kMaxSide || t.height > kMaxSide || levels == 0 || levels > 15 || srgb > 1) {
        return std::nullopt;
    }
    t.srgb = srgb == 1;
    for (std::uint32_t i = 0; i < levels; ++i) {
        const std::uint64_t n = astcLevelBytes(std::max(1u, t.width >> i), std::max(1u, t.height >> i));
        if (at + n > bytes.size()) {
            return std::nullopt;
        }
        t.levels.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                              bytes.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
    }
    if (at != bytes.size()) {
        return std::nullopt;
    }
    return t;
}

fs::path projectTextureCacheDir(const fs::path& projectFolder) {
    return projectFolder.empty() ? fs::path{} : projectFolder / ".avgen" / "gpu-textures";
}

// ---- TextureCompressor -----------------------------------------------------------------------------------------------

TextureCompressor::TextureCompressor(Options options) : options_(std::move(options)) {
    if (options_.encoderThreads == 0) {
        options_.encoderThreads = std::max(1u, std::thread::hardware_concurrency() / 2);
    }
    worker_ = std::thread([this] { run(); });
}

TextureCompressor::~TextureCompressor() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

fs::path TextureCompressor::cacheDir() const {
    std::lock_guard lock(mutex_);
    return options_.cacheDir;
}

void TextureCompressor::setCacheDir(const fs::path& dir) {
    std::lock_guard lock(mutex_);
    options_.cacheDir = dir;
}

void TextureCompressor::setEncodingAllowed(bool allowed) {
    {
        std::lock_guard lock(mutex_);
        if (allowed_ == allowed) {
            return;
        }
        allowed_ = allowed;
        if (allowed_) {
            for (Job& j : deferred_) {
                queue_.push_back(std::move(j));
            }
            deferred_.clear();
        }
    }
    wake_.notify_all();
}

bool TextureCompressor::encodingAllowed() const {
    std::lock_guard lock(mutex_);
    return allowed_;
}

std::shared_ptr<const CompressedTexture> TextureCompressor::find(const Hash128& key) const {
    std::lock_guard lock(mutex_);
    const auto it = ready_.find(key);
    return it != ready_.end() ? it->second : nullptr;
}

bool TextureCompressor::failed(const Hash128& key) const {
    std::lock_guard lock(mutex_);
    return failed_.contains(key);
}

std::shared_ptr<const CompressedTexture> TextureCompressor::request(const Hash128& key,
                                                                    std::shared_ptr<const scene::TextureData> image,
                                                                    TextureRole role) {
    {
        std::lock_guard lock(mutex_);
        if (const auto it = ready_.find(key); it != ready_.end()) {
            return it->second;
        }
        if (queued_.contains(key) || failed_.contains(key) || image == nullptr) {
            return nullptr;
        }
        queued_.insert(key);
        queue_.push_back(Job{key, std::move(image), role});
    }
    wake_.notify_all();
    return nullptr;
}

void TextureCompressor::retain(const std::vector<Hash128>& keys) {
    const std::unordered_set<Hash128, Hash128Hasher> keep(keys.begin(), keys.end());
    std::lock_guard lock(mutex_);
    std::erase_if(ready_, [&](const auto& kv) { return !keep.contains(kv.first); });
}

void TextureCompressor::waitIdle() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return stop_ || (queue_.empty() && !running_); });
}

TextureCompressor::Stats TextureCompressor::stats() const {
    std::lock_guard lock(mutex_);
    Stats s = stats_;
    s.pending = queued_.size();
    s.deferred = deferred_.size();
    return s;
}

void TextureCompressor::run() {
    for (;;) {
        Job job;
        fs::path dir;
        CompressionQuality quality;
        {
            std::unique_lock lock(mutex_);
            idle_.notify_all();
            wake_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (stop_) {
                return;
            }
            job = std::move(queue_.front());
            queue_.pop_front();
            running_ = true;
            dir = options_.cacheDir;
            quality = options_.quality;
        }
        std::shared_ptr<const CompressedTexture> result;
        bool fromDisk = false;
        bool deferred = false;
        bool wrote = false;
        std::string error;
        if (!dir.empty()) {
            if (auto t = readCompressedTexture(compressedTexturePath(dir, job.key), job.key)) {
                result = std::make_shared<const CompressedTexture>(std::move(*t));
                fromDisk = true;
                noteTextureUsed(compressedTexturePath(dir, job.key));
            }
        }
        if (!result) {
            bool allowed;
            {
                std::lock_guard lock(mutex_);
                allowed = allowed_;
            }
            if (!allowed) {
                deferred = true;
            } else {
                auto encoded = encodeAstc(*job.image, CompressionSettings{job.role, quality}, options_.encoderThreads);
                if (encoded) {
                    if (!dir.empty()) {
                        const auto w = writeCompressedTexture(compressedTexturePath(dir, job.key), job.key, *encoded);
                        if (!w) {
                            log::warn("compressed texture cache: {}", w.error().message);
                        }
                        wrote = w.has_value();
                    }
                    result = std::make_shared<const CompressedTexture>(std::move(*encoded));
                } else {
                    error = encoded.error().message;
                }
            }
        }
        {
            std::lock_guard lock(mutex_);
            running_ = false;
            if (deferred) {
                // Encoding was turned off while it waited: hold it until it is allowed again (or run it now if it was).
                if (allowed_) {
                    queue_.push_back(std::move(job));
                } else {
                    deferred_.push_back(std::move(job));
                }
                continue;
            }
            queued_.erase(job.key);
            if (result) {
                ready_[job.key] = result;
                stats_.encoded += fromDisk ? 0 : 1;
                stats_.loadedFromDisk += fromDisk ? 1 : 0;
                stats_.written += wrote ? 1 : 0;
            } else {
                failed_.insert(job.key);
                ++stats_.failed;
            }
        }
        if (!error.empty()) {
            log::warn("texture '{}' not compressed: {}", job.image->name, error);
        }
        generation_.fetch_add(1, std::memory_order_acq_rel);
    }
}

} // namespace avgen::assets
