#pragma once

// The kit's one image and texture cache (ADR-2360; Phase A plan decision O4: A4 owns it; readiness section 9).
//
// A panel asks for an image file by path and gets back where it is in ONE texture pool: a fixed atlas created once and
// written in place (the render preview's rule, ADR-320: a texture per image would make ImGui cache a bind group per
// image). Each image is decoded on the cache's own worker thread with the engine's image loader (`assets::loadImage`),
// box-filtered down to fit one slot, and uploaded on the UI thread by `pump`. Nothing is written to disk: this is a
// display of an existing file, not a preview store. When the pool is full the least recently drawn slot is reused, never one drawn in the last frame (a request that finds
// none waits).
//
//   ┌ atlas (2048 x 2048, RGBA8) ───────────────┐
//   │ slot 0 │ slot 1 │ ...  320 x 180 each     │   an image is letterboxed into its slot's top-left corner;
//   │ ...                                        │   `Image` gives its UV rectangle and its own aspect
//   └────────────────────────────────────────────┘
//
// The GPU half is a `TextureSink` (image_cache_gpu.cpp writes a WebGPU texture); the cache itself is GPU-free and
// ImGui-free, so the CPU suite drives it with a recording sink (tests/unit/test_image_cache.cpp).
//
// UI thread: `get`, `pump`, `stats`. The worker only decodes.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace avgen::ui::kit {

// Where the pool's pixels go. `create` is called once, before the first `write`.
class TextureSink {
public:
    virtual ~TextureSink() = default;
    // The pool's texture; returns its ImTextureID (0: no texture could be made).
    [[nodiscard]] virtual std::uint64_t create(std::uint32_t width, std::uint32_t height) = 0;
    // `rgba` holds width * height * 4 bytes, tightly packed.
    virtual void write(std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height,
                       const std::uint8_t* rgba) = 0;
};

// Downscales RGBA8 `src` (sw x sh) to fit within maxW x maxH, keeping its aspect (never upscales). A box filter: each
// output pixel is the mean of the source pixels it covers.
struct Pixels {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
};
[[nodiscard]] Pixels fitWithin(const std::uint8_t* src, std::uint32_t sw, std::uint32_t sh, std::uint32_t maxW,
                               std::uint32_t maxH);

// A file as a small picture: an image, or a video's frame a third of the way in (the first is often black, a fade or a
// title). Reads the whole file: never on the UI thread.
struct LoadedPicture {
    Pixels pixels;
    std::uint32_t sourceWidth = 0;
    std::uint32_t sourceHeight = 0;
    std::string error; // why there is none
};
[[nodiscard]] LoadedPicture loadPicture(const std::filesystem::path& file, std::uint32_t maxW, std::uint32_t maxH);

class ImageCache {
public:
    struct Options {
        std::uint32_t atlas = 2048;
        std::uint32_t slotWidth = 320;
        std::uint32_t slotHeight = 180;
        std::size_t uploadsPerFrame = 4; // `pump` writes at most this many slots a frame
    };

    struct Image {
        std::uint64_t texture = 0; // 0: not ready (decoding, waiting for a slot, or failed)
        float u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;
        std::uint32_t width = 0;   // the thumbnail's size in the slot
        std::uint32_t height = 0;
        std::uint32_t sourceWidth = 0; // the file's own size
        std::uint32_t sourceHeight = 0;
        bool pending = false;      // decoding or queued for upload
        std::string error;         // why it cannot be shown ("" when fine)
        [[nodiscard]] bool ready() const { return texture != 0 && width > 0 && height > 0; }
    };

    struct Stats {
        std::size_t capacity = 0;
        std::size_t resident = 0;  // slots holding an image
        std::size_t decoding = 0;
        std::size_t failed = 0;
        std::uint64_t decodes = 0; // finished decodes since the start
        std::uint64_t uploads = 0;
        std::uint64_t evictions = 0;
    };

    ImageCache(Options options, std::unique_ptr<TextureSink> sink);
    explicit ImageCache(std::unique_ptr<TextureSink> sink) : ImageCache(Options{}, std::move(sink)) {}
    ~ImageCache();
    ImageCache(const ImageCache&) = delete;
    ImageCache& operator=(const ImageCache&) = delete;

    // The image at `file`, by `version` (its content hash, or anything that changes when the file does: the same path
    // with another version is another image). A miss starts a decode and answers pending.
    [[nodiscard]] Image get(const std::filesystem::path& file, const std::string& version = {});
    // Once a frame: uploads finished decodes into slots (reusing the least recently drawn one when the pool is full).
    void pump();
    // Forgets every image (the slots are reused; the texture stays).
    void clear();
    [[nodiscard]] Stats stats() const;
    [[nodiscard]] const Options& options() const { return options_; }
    // Blocks until no decode is queued or running (tests).
    bool waitIdle(std::chrono::milliseconds timeout);

private:
    struct Entry {
        int slot = -1;
        std::uint32_t width = 0, height = 0, sourceWidth = 0, sourceHeight = 0;
        std::uint64_t lastUsed = 0;
        bool decoding = false;
        std::string error;
    };
    struct Decoded {
        std::string key;
        Pixels pixels;
        std::uint32_t sourceWidth = 0, sourceHeight = 0;
        std::string error;
    };
    [[nodiscard]] std::size_t capacity() const;
    [[nodiscard]] int freeSlot();
    void worker();

    Options options_;
    std::unique_ptr<TextureSink> sink_;
    std::uint64_t texture_ = 0;
    bool textureTried_ = false;
    std::map<std::string, Entry> entries_;
    std::vector<std::string> slots_; // slot -> key ("" free)
    std::uint64_t frame_ = 0;
    Stats counters_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable idle_;
    std::deque<std::pair<std::string, std::filesystem::path>> queue_;
    std::deque<Decoded> done_;
    std::size_t busy_ = 0;
    std::uint64_t decodes_ = 0;
    bool stopping_ = false;
    std::thread thread_;
};

} // namespace avgen::ui::kit
