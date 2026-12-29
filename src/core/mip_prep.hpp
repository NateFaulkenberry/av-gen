#pragma once

// The mip chains of many textures, built away from the thread that draws the window (ADR-3374). A few worker threads
// below the window's priority each build one chain at a time with `downsampleRgba8`, so the bytes are
// `mipChainRgba8`'s own. The owner of the prep asks `ready()` between frames and goes on drawing until it is.
//
// The level 0 bytes are not copied: each source's `level0` must stay where it is, unchanged, until `ready()` or until
// the prep is destroyed. Destroying it stops the workers at their next level and waits for them.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

namespace avgen::image {

struct MipSource {
    const std::vector<std::uint8_t>* level0 = nullptr; // null: nothing to build for this slot
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool srgb = false;
};

class MipPrep {
public:
    using Chain = std::vector<std::vector<std::uint8_t>>; // levels 1.. (`mipChainRgba8`)

    // `threads` 0: at most four, leaving cores for the window and the rest of the machine.
    explicit MipPrep(std::vector<MipSource> sources, unsigned threads = 0);
    ~MipPrep();
    MipPrep(const MipPrep&) = delete;
    MipPrep& operator=(const MipPrep&) = delete;

    [[nodiscard]] bool ready() const { return left_.load(std::memory_order_acquire) == 0; }
    void wait() const;
    // Only once `ready()`. Empty for a slot with no source. The caller may take it (move) to free it early.
    [[nodiscard]] Chain& chain(std::size_t slot) { return chains_[slot]; }
    [[nodiscard]] std::size_t size() const { return chains_.size(); }

private:
    void work();

    std::vector<MipSource> sources_;
    std::vector<Chain> chains_;
    std::atomic<std::size_t> next_{0};
    std::atomic<std::size_t> left_{0};
    std::atomic<bool> stop_{false};
    std::vector<std::thread> workers_;
};

} // namespace avgen::image
