#pragma once

// ADR-3148: the frames of an animated volume, read from one packed file on demand.
//
// The file is `frameCount` frames back to back, each `floatsPerFrame` raw little-endian float32 values (a grid's storage
// order). `open` checks the size and scans every value once, in chunks, without keeping them: a NaN refuses the scene
// at load, never in the middle of a show. After that a frame is read when it is first asked for, and `prefetch` reads
// the next ones on a background thread, so playback rarely waits for the disk. The most recently used frames are kept
// up to a byte budget (never fewer than three): a short sequence stays whole after one pass, a long one streams.
//
// Determinism: a frame's values are the file's bytes; what is cached changes only how fast they arrive.
// Thread safety: every member may be called from any thread. A read in flight finishes before the object goes away.

#include "core/error.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace avgen::spatial {

class GridFrames {
public:
    using Frame = std::shared_ptr<const std::vector<float>>;

    static constexpr std::uint64_t kDefaultBudget = 256ull * 1024ull * 1024ull;
    static constexpr int kMaxFrames = 10000;

    // Checks that `file` holds exactly frameCount x floatsPerFrame float32 values, all finite. `grid` names the owner
    // in the messages.
    [[nodiscard]] static Result<std::shared_ptr<GridFrames>> open(const std::filesystem::path& file,
                                                                  std::size_t floatsPerFrame, int frameCount,
                                                                  const std::string& grid);
    ~GridFrames();
    GridFrames(const GridFrames&) = delete;
    GridFrames& operator=(const GridFrames&) = delete;

    // Frame `index` (0..frameCount-1), from the cache or the disk; waits for a read in flight.
    [[nodiscard]] Result<Frame> frame(int index);
    // Starts reading frame `index` in the background if it is neither held nor being read. Out of range: nothing.
    void prefetch(int index);
    // The bytes of frames the cache may hold (at least three frames' worth are always kept).
    void setBudget(std::uint64_t bytes);

    struct Stats {
        std::uint64_t reads = 0;     // frames read from the disk
        std::uint64_t hits = 0;      // frame() answered from the cache (or a read already in flight)
        std::uint64_t heldBytes = 0; // frames held or in flight
        int held = 0;
    };
    [[nodiscard]] Stats stats() const;
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }
    [[nodiscard]] int frameCount() const { return frameCount_; }
    [[nodiscard]] std::size_t floatsPerFrame() const { return floatsPerFrame_; }

private:
    GridFrames(std::filesystem::path path, std::size_t floatsPerFrame, int frameCount, std::string grid);
    using Pending = std::shared_future<Result<Frame>>;
    struct Entry {
        Pending value;
        std::uint64_t lastUse = 0;
    };
    Pending startLocked(int index); // mutex_ held
    void evictLocked(int keep);     // mutex_ held

    std::filesystem::path path_;
    std::size_t floatsPerFrame_ = 0;
    int frameCount_ = 0;
    std::string grid_;
    mutable std::mutex mutex_;
    std::map<int, Entry> cache_;
    std::uint64_t budget_ = kDefaultBudget;
    std::uint64_t clock_ = 0;
    Stats stats_;
};

} // namespace avgen::spatial
