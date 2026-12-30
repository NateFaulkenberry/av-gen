#pragma once

// The last second or so of a live input in stereo (ADR-3395): written by the capture callback, read by the render
// thread for the waveform a shader layer draws. The analysis has its own mono stream and does not see this.
//
// One writer, any number of readers, no lock and no allocation after construction. A reader copies and then checks that
// the writer did not come round to what it copied (a sequence lock), so it never returns a torn window.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace avgen::audio {

class StereoHistory {
public:
    static constexpr std::size_t kCapacity = std::size_t{1} << 16; // frames: 1.4 s at 48 kHz

    StereoHistory() : cells_(std::make_unique<std::array<Cell, kCapacity>>()) {}

    // Writer (the audio callback). Real-time safe. begin, put for i in [0, frames), end.
    void begin(std::size_t frames) {
        base_ = written_.load(std::memory_order_relaxed);
        reserved_.store(base_ + frames, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
    }
    void put(std::size_t i, float left, float right) {
        Cell& c = (*cells_)[(base_ + i) % kCapacity];
        c.left.store(left, std::memory_order_relaxed);
        c.right.store(right, std::memory_order_relaxed);
    }
    void end() { written_.store(reserved_.load(std::memory_order_relaxed), std::memory_order_release); }

    // Forgets everything written. Only while no writer runs.
    void clear() {
        for (Cell& c : *cells_) {
            c.left.store(0.0f, std::memory_order_relaxed);
            c.right.store(0.0f, std::memory_order_relaxed);
        }
        reserved_.store(0);
        written_.store(0);
    }

    // Reader. Fills `left` and `right` (the same size, at most kCapacity / 2) with the frames before `written()` rounded
    // down to a multiple of `step`; frames before the first are zero. False when the writer lapped it three times over.
    [[nodiscard]] bool latest(std::span<float> left, std::span<float> right, std::size_t step = 1) const {
        const std::size_t n = left.size();
        for (int attempt = 0; attempt < 3; ++attempt) {
            const std::uint64_t written = written_.load(std::memory_order_acquire);
            const std::uint64_t end = written - written % step;
            for (std::size_t i = 0; i < n; ++i) {
                if (end + i < n) {
                    left[i] = right[i] = 0.0f;
                    continue;
                }
                const Cell& c = (*cells_)[(end + i - n) % kCapacity];
                left[i] = c.left.load(std::memory_order_relaxed);
                right[i] = c.right.load(std::memory_order_relaxed);
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (reserved_.load(std::memory_order_relaxed) + n <= end + kCapacity) {
                return true;
            }
        }
        return false;
    }
    [[nodiscard]] std::uint64_t written() const { return written_.load(std::memory_order_acquire); }

private:
    struct Cell {
        std::atomic<float> left{0.0f};
        std::atomic<float> right{0.0f};
    };
    static_assert(std::atomic<float>::is_always_lock_free);
    std::unique_ptr<std::array<Cell, kCapacity>> cells_;
    std::atomic<std::uint64_t> reserved_{0}; // frames written or being written
    std::atomic<std::uint64_t> written_{0};
    std::uint64_t base_ = 0;                 // writer only
};

// The left and right of one frame of `count` channels: channels 0, 2, .. to the left and 1, 3, .. to the right, an odd
// one out to both, weighted so that (left + right) / 2 is the average of all of them, which is what the analysis hears.
// `channel(k)` is the k-th channel's sample. One channel gives the same signal in both.
template <typename Channel>
void foldToStereo(std::size_t count, const Channel& channel, float& left, float& right) {
    float l = 0.0f;
    float r = 0.0f;
    const std::size_t pairs = count / 2;
    for (std::size_t p = 0; p < pairs; ++p) {
        l += channel(2 * p);
        r += channel(2 * p + 1);
    }
    if (count % 2 != 0) {
        const float half = 0.5f * channel(count - 1);
        l += half;
        r += half;
    }
    const float scale = count == 0 ? 0.0f : 2.0f / static_cast<float>(count);
    left = l * scale;
    right = r * scale;
}

} // namespace avgen::audio
