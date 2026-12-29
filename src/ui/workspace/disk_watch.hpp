#pragma once

// What the Results rail needs to know of the disk, without a look at it in a frame (ADR-3374): whether each preview file
// is there, and the project's reference pictures. A path or a project not asked about before is looked at once, when it
// first comes up; after that a thread of its own looks again about once a second, and `revision` moves when the answer
// changed (a file deleted, a picture fetched).

#include "ui/workspace/create_results_logic.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <map>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

class DiskWatch {
public:
    // Whether `path` is a file.
    [[nodiscard]] bool exists(const std::filesystem::path& path);
    // `referenceCards(folder, windows)`.
    [[nodiscard]] std::vector<ResultCard> references(const std::filesystem::path& folder,
                                                     const std::vector<IterationWindow>& windows);
    // Takes in a finished look and starts the next when it is due. Never waits.
    void poll(std::chrono::steady_clock::time_point now);
    [[nodiscard]] std::uint64_t revision() const { return revision_; }
    // Looks made on the calling thread (a test counts them over unchanged frames).
    [[nodiscard]] std::uint64_t looksHere() const { return looksHere_; }
    // For a test: looks at everything again and takes the answer, on the calling thread's time.
    void lookNow();

private:
    struct Seen {
        std::map<std::string, bool> files;
        std::filesystem::path folder;
        std::vector<ResultCard> references; // not yet given to an iteration
    };
    [[nodiscard]] static Seen look(Seen asked);
    void start();
    void take(Seen seen);

    Seen seen_;
    std::future<Seen> looking_; // destroyed first: it waits for the thread
    std::chrono::steady_clock::time_point lookedAt_{};
    std::uint64_t revision_ = 1;
    std::uint64_t looksHere_ = 0;
};

} // namespace avgen::ui::workspace
