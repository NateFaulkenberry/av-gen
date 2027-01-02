#pragma once

// What Home knows about the files of the recent projects, without ever waiting for a disk (ADR-3453): whether each is
// there, and a small picture of it. ImGui-free and GPU-free.
//
// Home never reads a project. Its pictures are made while a project is open, from the newest of its results, and kept in
// Studio's own settings folder as <hash of the project's path>.png: a project that was not opened since has a plain card.

#include "app/recent_files.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace avgen::ui::studio {

class HomeFiles {
public:
    explicit HomeFiles(std::filesystem::path folder);
    ~HomeFiles();
    HomeFiles(const HomeFiles&) = delete;
    HomeFiles& operator=(const HomeFiles&) = delete;

    // Once a frame: looks again for the files that were asked about, every two seconds.
    void pump();
    // As last seen; present until the first look has answered.
    [[nodiscard]] app::RecentPresence presence(const app::RecentEntry& entry);

    struct Shown {
        std::filesystem::path file;
        std::string version; // another one after it was made again
    };
    // The project's picture; none while it is looked for, and when there is none.
    [[nodiscard]] std::optional<Shown> picture(const std::filesystem::path& project);
    // The open project's newest result, a picture or a video. Made again only when `version` is another one.
    void keep(const std::filesystem::path& project, const std::filesystem::path& result, const std::string& version);
    // The project is in another place now, and keeps its picture.
    void moved(const std::filesystem::path& from, const std::filesystem::path& to);
    void removed(const std::filesystem::path& project);
    // Throws away the pictures of every other project.
    void tidy(const std::vector<std::filesystem::path>& projects);

    [[nodiscard]] std::filesystem::path fileFor(const std::filesystem::path& project) const;
    // Blocks until nothing is queued or running (tests).
    bool waitIdle(std::chrono::milliseconds timeout);

    static constexpr std::uint32_t kWidth = 640;
    static constexpr std::uint32_t kHeight = 360;

private:
    // Looked at on a thread of its own, which nobody waits for: a drive that is away may take a minute to say so.
    struct Look {
        std::mutex mutex;
        std::map<std::filesystem::path, app::RecentPresence> seen;
        bool running = false;
    };
    struct Picture {
        bool there = false;
        std::uint64_t made = 0;
    };
    void add(std::function<void()> job);
    void worker();
    void say(const std::filesystem::path& project, bool there);

    std::filesystem::path folder_;
    std::shared_ptr<Look> look_ = std::make_shared<Look>();
    std::set<std::filesystem::path> asked_;
    std::chrono::steady_clock::time_point lookedAt_{};
    std::map<std::filesystem::path, std::string> kept_; // what each picture was last made from, in this run

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable idle_;
    std::map<std::filesystem::path, Picture> pictures_; // those looked for
    std::uint64_t made_ = 0;
    std::deque<std::function<void()>> queue_;
    bool working_ = false;
    bool stopping_ = false;
    std::thread thread_;
};

} // namespace avgen::ui::studio
