#pragma once

// The automatic clean-up of the open project (ADR-3385), as whoever runs the engine drives it: once a frame, with what only
// the host knows. It hears that a round of the assistant's has ended, reads from the engine and its edit history whether
// anything goes on, and hands both to the ProjectCleaner. Nothing here needs a window.

#include "app/project_cleaner.hpp"

#include <functional>
#include <memory>

namespace avgen::ai {
class AgentTask;
}
namespace avgen::app {
class EditSystem;
class Engine;
} // namespace avgen::app

namespace avgen::app::cleanup {

class CleanupHost {
public:
    using UsedElsewhere = decltype(ProjectCleaner::Hooks::usedElsewhere);
    struct Frame {
        bool enabled = false;
        Level level = Level::Balanced;
        double now = 0.0;                    // seconds, steady
        double quietSeconds = ProjectCleaner::kQuietSeconds;
        bool away = false;                   // a take is being watched: the engine holds the take's project, not the person's
        bool writable = false;               // this session may write the open project, and it is no example
        std::string_view busyWith;           // "a render is running", a show, a recording, an open edit; empty: nothing
        bool input = false;                  // the person types, moves the pointer or holds something, or has just now
        std::shared_ptr<ai::AgentTask> task; // the assistant's last request; may be null
    };
    // `textures`: the shared texture folder. `usedElsewhere`: ProjectCleaner::Hooks.
    CleanupHost(Engine& engine, EditSystem& edits, std::filesystem::path textures, UsedElsewhere usedElsewhere);
    void frame(const Frame& f);
    // The open project was followed to a new name or place (ADR-3414).
    void moved(const FolderMove& move);
    [[nodiscard]] ProjectCleaner& cleaner() { return cleaner_; }

private:
    Engine& engine_;
    EditSystem& edits_;
    ProjectCleaner cleaner_;
    std::shared_ptr<ai::AgentTask> seen_; // the last request whose end was heard of
    bool following_ = false;
    std::filesystem::path project_; // the person's
};

} // namespace avgen::app::cleanup
