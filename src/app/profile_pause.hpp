#pragma once

// A speed measurement times the GPU, so Studio stops drawing the world while one runs. This is what Studio's frame and
// its profile runs tell each other. Studio still draws during a show, while anything outside the canvas shows the
// world, or after the person moved the camera; the answer then says the numbers were shared.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

namespace avgen::app {

class ProfilePause {
public:
    [[nodiscard]] bool running() const { return running_.load() > 0; }
    void began(const std::filesystem::path& progressFile) {
        std::lock_guard lock(mutex_);
        progress_.push_back(progressFile);
        ++running_;
    }
    void ended(const std::filesystem::path& progressFile, bool shared) {
        std::lock_guard lock(mutex_);
        lastShared_ = shared;
        if (const auto it = std::find(progress_.begin(), progress_.end(), progressFile); it != progress_.end()) {
            progress_.erase(it);
            --running_;
        }
    }
    // Whether the last run to finish had to share the GPU.
    [[nodiscard]] bool lastShared() const { return lastShared_.load(); }
    // World frames Studio drew while a run was on. A run whose count moved did not have the GPU to itself.
    void drewWhileMeasuring() { ++drawn_; }
    [[nodiscard]] std::uint64_t drawn() const { return drawn_.load(); }
    // The measured runs finished so far, over the runs that are on: a change is the moment for one fresh picture.
    [[nodiscard]] std::uint64_t measuredRuns() const {
        std::lock_guard lock(mutex_);
        std::uint64_t total = 0;
        for (const auto& path : progress_) {
            std::ifstream in(path);
            std::uint64_t n = 0;
            if (in >> n) {
                total += n;
            }
        }
        return total;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::filesystem::path> progress_;
    std::atomic<int> running_{0};
    std::atomic<bool> lastShared_{false};
    std::atomic<std::uint64_t> drawn_{0};
};

// What else is true of this frame.
struct ViewportUse {
    bool show = false;         // a show is being performed
    bool outputOpen = false;   // an output window
    bool sharing = false;      // the texture share
    bool projecting = false;   // the projector window
    bool movedCamera = false;  // the person moved the camera since the run began
};

[[nodiscard]] constexpr bool pausesForProfile(bool running, const ViewportUse& use) {
    return running && !use.show && !use.outputOpen && !use.sharing && !use.projecting && !use.movedCamera;
}

} // namespace avgen::app
