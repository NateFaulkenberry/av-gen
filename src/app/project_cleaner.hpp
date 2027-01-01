#pragma once

// When the automatic clean-up runs (ADR-3385). It becomes due when a round of the assistant's has ended, waits until the
// project is saved and nothing goes on, and then works on a thread of its own: read the folder, plan, carry the plan out.
// Anything that starts -- a request, a render, playback, an edit, a key press -- stops it between two files, and it starts
// over from the beginning when things are quiet again. So does another copy of AV Gen that opens the same project. Switching it off stops it and forgets it was due.
//
// It also moves the prepared textures an older Studio kept in the project into the shared folder, and keeps that folder
// within its size.

#include "core/project_folder.hpp"
#include "app/project_cleanup.hpp"
#include "app/project_cleanup_run.hpp"
#include "app/project_cleanup_scan.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace avgen::app::cleanup {

// The texts that name what the open project holds. Taken on the thread that owns the project; `texts` runs on the
// cleaner's own, so the project is turned to text there.
struct OpenState {
    std::function<std::vector<std::string>()> texts;
};

class ProjectCleaner {
public:
    static constexpr double kQuietSeconds = 10.0;

    struct Conditions {
        bool enabled = false;
        Level level = Level::Balanced;
        double now = 0.0;              // seconds, steady
        double quietSeconds = kQuietSeconds; // how long nothing must have gone on
        std::filesystem::path project; // the open project's folder; empty: none
        bool writable = false;         // ... which this session may write, and which is no example
        bool quiet = false;            // no request, render, show, recording, playback, edit or input
        std::string_view busyWith;     // what goes on, for the log, when it is more than a key press or the pointer
        bool saved = false;            // nothing unsaved, and no save being written
        std::array<std::uint64_t, 5> state{}; // moves with every change to the project or its undo steps
    };
    struct Hooks {
        // None: the project holds something whose files cannot be told. The clean-up waits.
        std::function<std::optional<OpenState>()> openState;
        // For one run on a project's folder: whether another copy of AV Gen uses it now. Made and asked on the cleaner's
        // thread, before each file.
        std::function<std::function<bool()>(const std::filesystem::path& project)> usedElsewhere;
        RunHooks files;                  // the picture writers; its `stop` is replaced
        std::filesystem::path textures;  // the shared texture folder; empty: left alone
    };

    explicit ProjectCleaner(Hooks hooks);
    ~ProjectCleaner(); // stops the work and waits for the file it is at
    ProjectCleaner(const ProjectCleaner&) = delete;
    ProjectCleaner& operator=(const ProjectCleaner&) = delete;

    void roundEnded() { due_ = true; }
    // The open project's folder was renamed or moved while it was open: what is due stays due, in its new place.
    void moved(const FolderMove& move);
    void service(const Conditions& c); // every frame
    [[nodiscard]] bool due() const { return due_; }
    [[nodiscard]] bool running() const { return work_ != nullptr; }
    // Why the clean-up cannot work on the open project, in words for the person; empty when nothing is in its way. It is
    // looked for when a project is opened, and at every run.
    [[nodiscard]] const std::string& paused() const { return paused_; }
    // Why a clean-up that is due has not begun, as last written to the log; empty when none is due.
    [[nodiscard]] const std::string& waiting() const { return waiting_; }
    // How many runs have removed files.
    [[nodiscard]] std::uint64_t removals() const { return removals_; }
    // What the last whole run did, once.
    [[nodiscard]] std::optional<RunReport> takeReport();

private:
    struct Work {
        std::atomic<bool> stop{false};
        std::atomic<bool> done{false};
        std::filesystem::path project;
        bool textures = false; // the texture folder and the first look, not a clean-up
        std::optional<std::string> paused; // set when the project was read
        bool finished = false; // it ran to its end, or found it has nothing to do
        std::optional<RunReport> report;
        std::string problem;
        LinkCache links;
        std::jthread thread; // last: joined before the rest goes
    };
    void collect(const Conditions& c);
    void note(std::string_view reason); // why a clean-up that is due has not begun: a line in the log when it changes
    void start(const Conditions& c, std::optional<OpenState> state);

    Hooks hooks_;
    bool due_ = false;
    bool texturesDue_ = false;
    bool assetsDue_ = false; // an asset list may hold entries of files that went
    double quietSince_ = -1.0;
    double notBefore_ = 0.0; // after a run that could not be done
    std::filesystem::path project_;
    bool loose_ = false; // its file lies in a folder that holds far more than the project (ADR-3457)
    std::array<std::uint64_t, 5> startedAt_{}; // the state the work was planned for
    LinkCache links_;
    std::unique_ptr<Work> work_;
    std::optional<RunReport> report_;
    std::uint64_t removals_ = 0;
    std::string paused_;
    std::string waiting_; // the last reason written to the log
};

// The picture writers: a JPEG no wider or taller than 1280 pixels.
[[nodiscard]] Result<void> writeSmallCopy(const std::filesystem::path& picture, const std::filesystem::path& to);
[[nodiscard]] Result<void> writeClipFrame(const std::filesystem::path& clip, double seconds, const std::filesystem::path& to);

} // namespace avgen::app::cleanup
