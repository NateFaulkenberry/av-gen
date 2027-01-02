#pragma once

// Compressed GPU textures (ADR-3124, roadmap E2): 8-bit texture maps encoded to ASTC 4x4 with ARM's astc-encoder, kept
// as a derived, disposable cache beside the project, and uploaded in place of the RGBA8 image once they exist.
//
//   * The image file stays the source. A compressed texture is identified by a content key: a hash of the decoded
//     pixels, the size and colour space, the role, the quality, and the encoder and file-format versions. A changed
//     source has different pixels and so a different key; nothing is invalidated by hand, a stale file is simply never
//     asked for again.
//   * Every level of the uncompressed upload's own mip chain (core/image_mips) is encoded, so a compressed texture is
//     the uncompressed texture's chain, compressed.
//   * Encoding is the background `TextureCompressor`'s job, never the caller's thread. Until a key is ready the caller
//     draws the uncompressed image; while encoding is paused (a live show) only files already on disk are read.
//
// ASTC 4x4 is 16 bytes a 4x4 block: 8 bits a texel against RGBA8's 32, a quarter of the memory and the bandwidth.

#include "core/error.hpp"
#include "core/hash.hpp"
#include "scene/scene_types.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace avgen::assets {

// What a map holds, which decides its colour space and how its error is weighed.
enum class TextureRole : std::uint8_t {
    Color,  // sRGB colour (baseColor, emissive): ASTC 4x4 sRGB, perceptual error
    Linear, // linear data (occlusion/roughness/metallic, height, masks): ASTC 4x4 unorm
    Normal, // a tangent-space normal map, linear, three channels: unorm, more search effort (normals show error first)
};
[[nodiscard]] const char* textureRoleName(TextureRole role);

enum class CompressionQuality : std::uint8_t { Fastest, Fast, Medium, Thorough };

struct CompressionSettings {
    TextureRole role = TextureRole::Color;
    CompressionQuality quality = CompressionQuality::Medium;
};

inline constexpr std::uint32_t kAstcBlockSize = 4;   // 4x4 texels a block
inline constexpr std::uint32_t kAstcBlockBytes = 16; // every ASTC block is 128 bits
// Bump when anything that changes the encoded bytes changes (the mip filter, a flag, the file layout): it is in the key.
inline constexpr std::uint32_t kCompressedTextureVersion = 1;

// One texture, every level encoded. Level i is ceil(w_i / 4) x ceil(h_i / 4) blocks, w_i = max(1, width >> i).
struct CompressedTexture {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool srgb = false;
    std::vector<std::vector<std::uint8_t>> levels;
    [[nodiscard]] std::uint64_t bytes() const;
    [[nodiscard]] std::uint32_t levelCount() const { return static_cast<std::uint32_t>(levels.size()); }
};

[[nodiscard]] std::uint32_t astcBlocksAcross(std::uint32_t texels);           // ceil(texels / 4)
[[nodiscard]] std::uint64_t astcLevelBytes(std::uint32_t w, std::uint32_t h); // blocks x 16

// Whether an image can be compressed: 8-bit RGBA, both sides a multiple of 4 (WebGPU wants a compressed texture's
// level 0 block-aligned), at most 16384. Anything else keeps its uncompressed upload.
[[nodiscard]] bool compressible(const scene::TextureData& image);
// The role an image takes when nothing says otherwise: sRGB data is Color, anything else Linear.
[[nodiscard]] TextureRole defaultRole(const scene::TextureData& image);

// The content key of (image, settings). Two images with the same pixels, size and format share a key whatever their
// names or files; one changed byte gives another. Settings and the versions above are in it.
[[nodiscard]] Hash128 compressionKey(const scene::TextureData& image, const CompressionSettings& settings);

// Encodes level 0 and the whole mip chain below it. `threads` astc-encoder workers (at least 1), all on the calling
// thread's behalf (the call returns when the encode is done). Errors: not compressible, an encoder error.
[[nodiscard]] Result<CompressedTexture> encodeAstc(const scene::TextureData& image, const CompressionSettings& settings,
                                                   unsigned threads = 1);
// Decodes one level back to RGBA8 (for tests and measurements; the GPU decodes in hardware).
[[nodiscard]] Result<std::vector<std::uint8_t>> decodeAstcLevel(const CompressedTexture& texture, std::uint32_t level);

// ---- the cache files -------------------------------------------------------------------------------------------------
// `<dir>/<key hex>.astc`: a 32-byte header (magic "AVGASTC1", version, width, height, levels, sRGB, the key) and the
// levels' blocks back to back. Written to a temporary beside it and renamed, so a reader never sees half a file.

[[nodiscard]] std::filesystem::path compressedTexturePath(const std::filesystem::path& dir, const Hash128& key);
[[nodiscard]] Result<void> writeCompressedTexture(const std::filesystem::path& path, const Hash128& key,
                                                  const CompressedTexture& texture);
// nullopt when the file is missing, truncated, of another version, or holds another key.
[[nodiscard]] std::optional<CompressedTexture> readCompressedTexture(const std::filesystem::path& path,
                                                                     const Hash128& key);

// The cache folder inside a project folder: hidden, so Save As (which copies assets/, art/, references/ and the files
// the scene names) never carries it, and a project's git ignores it with its other dot-folders.
[[nodiscard]] std::filesystem::path projectTextureCacheDir(const std::filesystem::path& projectFolder);

// ---- the background service ------------------------------------------------------------------------------------------

struct Hash128Hasher {
    std::size_t operator()(const Hash128& h) const noexcept { return static_cast<std::size_t>(h.lo ^ (h.hi * 31)); }
};

class TextureCompressor {
public:
    struct Options {
        std::filesystem::path cacheDir; // empty: nothing is read from or written to disk (results stay in memory)
        CompressionQuality quality = CompressionQuality::Medium;
        unsigned encoderThreads = 0;    // 0: half the hardware threads, at least 1
    };
    struct Stats {
        std::uint64_t encoded = 0;       // encodes finished
        std::uint64_t loadedFromDisk = 0;
        std::uint64_t failed = 0;
        std::uint64_t written = 0;       // cache files written
        std::size_t pending = 0;         // queued or deferred, not yet ready
        std::size_t deferred = 0;        // waiting for encoding to be allowed again
    };

    explicit TextureCompressor(Options options);
    ~TextureCompressor(); // stops after the job in hand
    TextureCompressor(const TextureCompressor&) = delete;
    TextureCompressor& operator=(const TextureCompressor&) = delete;

    [[nodiscard]] CompressionQuality quality() const { return options_.quality; }
    [[nodiscard]] std::filesystem::path cacheDir() const;
    // A different folder (another project): later jobs read and write there; ready results stay in memory.
    void setCacheDir(const std::filesystem::path& dir);
    // False during a live show: no encode starts (a job whose file is on disk is still read); jobs wait, then run when
    // it is allowed again. An encode already running finishes.
    void setEncodingAllowed(bool allowed);
    [[nodiscard]] bool encodingAllowed() const;

    // The ready texture for `key`, or nullptr. Never blocks on work.
    [[nodiscard]] std::shared_ptr<const CompressedTexture> find(const Hash128& key) const;
    // An encode of `key` failed; it is not tried again.
    [[nodiscard]] bool failed(const Hash128& key) const;
    // find(), and when absent queues the job once (a key already queued is not queued again). `image` is kept until
    // the job runs.
    std::shared_ptr<const CompressedTexture> request(const Hash128& key, std::shared_ptr<const scene::TextureData> image,
                                                     TextureRole role);
    // Ready results not in `keys` are dropped from memory (their files stay); queued jobs are not touched.
    void retain(const std::vector<Hash128>& keys);
    // Bumps each time a job finishes (ready or failed): a caller compares it to skip work on frames where nothing did.
    [[nodiscard]] std::uint64_t generation() const { return generation_.load(std::memory_order_acquire); }
    // Blocks until nothing is queued or running (deferred jobs do not count). For tests and offline callers.
    void waitIdle();
    [[nodiscard]] Stats stats() const;

private:
    struct Job {
        Hash128 key;
        std::shared_ptr<const scene::TextureData> image;
        TextureRole role;
    };
    void run();

    Options options_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable idle_;
    std::deque<Job> queue_;
    std::vector<Job> deferred_;
    std::unordered_set<Hash128, Hash128Hasher> queued_; // queued, deferred or running
    std::unordered_map<Hash128, std::shared_ptr<const CompressedTexture>, Hash128Hasher> ready_;
    std::unordered_set<Hash128, Hash128Hasher> failed_; // never retried in this process
    bool running_ = false; // the worker holds a job
    bool allowed_ = true;
    bool stop_ = false;
    Stats stats_;
    std::atomic<std::uint64_t> generation_{0};
    std::thread worker_;
};

} // namespace avgen::assets
