#pragma once

// ADR-3413: what the Export for Sharing sheet knows between frames, and what the status bar says while a copy is made.
// ImGui-free. The sheet opens at once; what goes in and how large it is are read from the disk on a thread and appear when
// they are known.

#include "app/project_export.hpp"

#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace avgen::ui::studio {

class ExportModel {
public:
    ExportModel() = default;
    ~ExportModel();
    ExportModel(const ExportModel&) = delete;
    ExportModel& operator=(const ExportModel&) = delete;

    // The sheet for the open project: all boxes off, the copy beside the project. `elsewhere` is the place for a project that
    // was never saved.
    void open(app::exporting::Used used, const std::filesystem::path& elsewhere);
    void close(); // the reading is told to stop

    bool wanted = false; // the sheet opens on the next frame
    bool focusName = false;
    std::array<char, 128> name{};
    std::filesystem::path location;
    std::string error; // the last try's
    [[nodiscard]] const app::exporting::Boxes& boxes() const { return boxes_; }
    void setBoxes(const app::exporting::Boxes& boxes); // the sources are looked for when their box is first turned on

    // <location>/<name>.avgen; empty without a name or a location.
    [[nodiscard]] std::filesystem::path target() const;
    [[nodiscard]] std::string problem() const; // why it cannot be made there
    // Something is at that place, and the person has not said yet that it may go. Another name or place asks again.
    [[nodiscard]] bool asksToReplace() const;
    void askToReplace() { asked_ = target(); }
    [[nodiscard]] bool replacing() const { return !asked_.empty() && asked_ == target(); }

    [[nodiscard]] std::optional<app::exporting::Contents> contents() const; // none while they are being read
    [[nodiscard]] bool lookingForSources() const;

private:
    void read(bool sources);

    app::exporting::Used used_;
    app::exporting::Boxes boxes_;
    std::filesystem::path asked_;
    // One reading of the disk. A newer one, or closing the sheet, stops it without waiting for it: it may be in the middle of
    // a large file.
    struct Reading {
        std::atomic<bool> stop{false};
        std::atomic<bool> ended{false};
        bool sources = false;
        std::mutex mutex;
        std::optional<app::exporting::Contents> contents;
        std::thread thread;
    };
    std::vector<std::shared_ptr<Reading>> readings_; // those still going, the newest last
    std::optional<app::exporting::Contents> before_; // what the one before the newest found
};

// "812 KB", "24 MB", "1.3 GB".
[[nodiscard]] std::string sizeWords(std::uint64_t bytes);
// The status bar's item: "Exporting Tide 42%"; empty when no export runs.
[[nodiscard]] std::string exportStatus(const app::exporting::State& state);
// What the notification says when an export ended; an empty title when there is nothing to say (none yet, or stopped).
struct ExportEnd {
    bool ok = false;
    std::string title;
    std::string body;
};
[[nodiscard]] ExportEnd exportEnd(const app::exporting::State& state);

} // namespace avgen::ui::studio
