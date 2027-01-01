#include "spatial/grid_frames.hpp"
#include "core/file_fence.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>

namespace avgen::spatial {

namespace {

// One frame from the file, checked again (the file may have changed since it was opened).
Result<GridFrames::Frame> readFrame(const std::filesystem::path& path, std::size_t floats, int index,
                                    const std::string& grid) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return fail("grid '{}': cannot open its frames file '{}'", grid, path.string());
    }
    auto values = std::make_shared<std::vector<float>>(floats);
    in.seekg(static_cast<std::streamoff>(static_cast<std::uint64_t>(index) * floats * sizeof(float)));
    if (!in.read(reinterpret_cast<char*>(values->data()), static_cast<std::streamsize>(floats * sizeof(float)))) {
        return fail("grid '{}': cannot read frame {} of '{}'", grid, index, path.string());
    }
    for (const float v : *values) {
        if (!std::isfinite(v)) {
            return fail("grid '{}': frame {} of '{}' holds a value that is not a finite number", grid, index,
                        path.string());
        }
    }
    return GridFrames::Frame(std::move(values));
}

} // namespace

GridFrames::GridFrames(std::filesystem::path path, std::size_t floatsPerFrame, int frameCount, std::string grid)
    : path_(std::move(path)), floatsPerFrame_(floatsPerFrame), frameCount_(frameCount), grid_(std::move(grid)) {}

GridFrames::~GridFrames() {
    // Reads in flight capture only values, never `this`; waiting here keeps the thread from outliving the scene.
    std::lock_guard lock(mutex_);
    for (auto& [index, entry] : cache_) {
        entry.value.wait();
    }
}

Result<std::shared_ptr<GridFrames>> GridFrames::open(const std::filesystem::path& file, std::size_t floatsPerFrame,
                                                     int frameCount, const std::string& grid) {
    if (auto may = fence::admit(file); !may) { // ADR-3500
        return std::unexpected(may.error());
    }
    static_assert(std::endian::native == std::endian::little, "frames files are little-endian float32");
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) {
        return fail("grid '{}': its framesFile '{}' is not there", grid, file.string());
    }
    if (frameCount < 1 || frameCount > kMaxFrames || floatsPerFrame == 0) {
        return fail("grid '{}': frameCount must be in [1, {}]", grid, kMaxFrames);
    }
    const std::uint64_t expected = static_cast<std::uint64_t>(frameCount) * floatsPerFrame * sizeof(float);
    const std::uintmax_t bytes = std::filesystem::file_size(file, ec);
    if (ec || bytes != expected) {
        return fail("grid '{}': '{}' holds {} bytes; {} frames of {} float32 values need {} bytes", grid,
                    file.string(), ec ? 0 : bytes, frameCount, floatsPerFrame, expected);
    }
    // Every value once, a megabyte at a time.
    std::ifstream in(file, std::ios::binary);
    std::vector<float> chunk(256 * 1024);
    std::uint64_t remaining = expected / sizeof(float);
    std::uint64_t at = 0;
    while (remaining > 0) {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, chunk.size()));
        if (!in.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(n * sizeof(float)))) {
            return fail("grid '{}': cannot read '{}'", grid, file.string());
        }
        for (std::size_t i = 0; i < n; ++i) {
            if (!std::isfinite(chunk[i])) {
                const std::uint64_t value = at + i;
                return fail("grid '{}': '{}' frame {} value {} is not a finite number", grid, file.string(),
                            value / floatsPerFrame, value % floatsPerFrame);
            }
        }
        remaining -= n;
        at += n;
    }
    return std::shared_ptr<GridFrames>(new GridFrames(file, floatsPerFrame, frameCount, grid));
}

GridFrames::Pending GridFrames::startLocked(int index) {
    Entry& e = cache_[index];
    e.lastUse = ++clock_;
    if (!e.value.valid()) {
        e.value = std::async(std::launch::async, readFrame, path_, floatsPerFrame_, index, grid_).share();
        ++stats_.reads;
    }
    return e.value;
}

void GridFrames::evictLocked(int keep) {
    const std::uint64_t frameBytes = floatsPerFrame_ * sizeof(float);
    const std::uint64_t limit = std::max<std::uint64_t>(budget_, 3 * frameBytes);
    while (cache_.size() * frameBytes > limit) {
        // The least recently used frame whose read has finished (a read in flight is never dropped: that would wait).
        auto victim = cache_.end();
        for (auto it = cache_.begin(); it != cache_.end(); ++it) {
            if (it->first == keep ||
                it->second.value.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                continue;
            }
            if (victim == cache_.end() || it->second.lastUse < victim->second.lastUse) {
                victim = it;
            }
        }
        if (victim == cache_.end()) {
            break;
        }
        cache_.erase(victim);
    }
}

Result<GridFrames::Frame> GridFrames::frame(int index) {
    if (index < 0 || index >= frameCount_) {
        return fail("grid '{}': frame {} is outside its {} frames", grid_, index, frameCount_);
    }
    Pending pending;
    {
        std::lock_guard lock(mutex_);
        if (auto it = cache_.find(index); it != cache_.end() && it->second.value.valid()) {
            ++stats_.hits;
        }
        pending = startLocked(index);
        evictLocked(index);
    }
    Result<Frame> out = pending.get();
    if (!out) {
        std::lock_guard lock(mutex_);
        cache_.erase(index); // a failed read is tried again next time
    }
    return out;
}

void GridFrames::prefetch(int index) {
    if (index < 0 || index >= frameCount_) {
        return;
    }
    std::lock_guard lock(mutex_);
    if (cache_.contains(index)) {
        return;
    }
    startLocked(index);
    evictLocked(index);
}

void GridFrames::setBudget(std::uint64_t bytes) {
    std::lock_guard lock(mutex_);
    budget_ = bytes;
    evictLocked(-1);
}

GridFrames::Stats GridFrames::stats() const {
    std::lock_guard lock(mutex_);
    Stats s = stats_;
    s.held = static_cast<int>(cache_.size());
    s.heldBytes = cache_.size() * floatsPerFrame_ * sizeof(float);
    return s;
}

} // namespace avgen::spatial
