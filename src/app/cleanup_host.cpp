#include "app/cleanup_host.hpp"

#include "ai/agent_task.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/project_export.hpp"
#include "ui/undo_files.hpp"

#include <utility>

namespace avgen::app::cleanup {

namespace {

// What the project holds now, saved or not, and what Undo and Redo can bring back.
std::optional<OpenState> openStateOf(Engine& engine, EditSystem& edits) {
    ui::UndoFiles undo = ui::undoFiles(edits.history());
    if (!undo.whole) {
        return std::nullopt;
    }
    auto snapshot = std::make_shared<Engine::AutosaveSnapshot>(engine.recoveryDocument(engine.projectPath()));
    return OpenState{[snapshot, texts = std::move(undo.texts)] {
        std::vector<std::string> all = texts;
        all.push_back(Engine::snapshotText(std::move(*snapshot)));
        return all;
    }};
}

ProjectCleaner::Hooks hooksFor(Engine& engine, EditSystem& edits, std::filesystem::path textures,
                               CleanupHost::UsedElsewhere usedElsewhere) {
    ProjectCleaner::Hooks hooks;
    hooks.openState = [&engine, &edits] { return openStateOf(engine, edits); };
    hooks.usedElsewhere = std::move(usedElsewhere);
    hooks.files.smallCopy = writeSmallCopy;
    hooks.files.clipFrame = writeClipFrame;
    hooks.textures = std::move(textures);
    return hooks;
}

} // namespace

CleanupHost::CleanupHost(Engine& engine, EditSystem& edits, std::filesystem::path textures, UsedElsewhere usedElsewhere)
    : engine_(engine), edits_(edits), cleaner_(hooksFor(engine, edits, std::move(textures), std::move(usedElsewhere))) {}

void CleanupHost::moved(const FolderMove& move) {
    cleaner_.moved(move);
    (void)move.apply(project_);
}

void CleanupHost::frame(const Frame& f) {
    const bool request = f.task != nullptr && !f.task->finished();
    if (!std::exchange(following_, true)) {
        seen_ = f.task; // one that ended before this was first asked
    } else if (!request && f.task != nullptr && f.task != seen_) {
        seen_ = f.task;
        cleaner_.roundEnded();
    }
    ProjectCleaner::Conditions c;
    c.enabled = f.enabled;
    c.level = f.level;
    c.now = f.now;
    c.quietSeconds = f.quietSeconds;
    if (!f.away) { // else still the person's: a clean-up that is due stays due while a take is watched
        project_ = engine_.projectPath().empty() ? std::filesystem::path{} : engine_.projectPath().parent_path();
    }
    c.project = project_;
    c.writable = f.writable;
    // An export reads the project's files (ADR-3413); a renamed project is not under the name known here until it is followed.
    c.busyWith = request ? "a request is running" : f.away ? "a take is being watched" : !f.busyWith.empty() ? f.busyWith
                 : engine_.isPlaying()                           ? "the project is playing"
                 : exporting::Exporter::shared().state().running ? "a copy is being exported"
                 : engine_.renamePending()                       ? "the project was renamed"
                                                                 : std::string_view{};
    c.quiet = c.busyWith.empty() && !f.input;
    c.saved = !engine_.revisions().dirty() && !engine_.savePending();
    // Anything that could make the project name another file moves one of these.
    c.state = {engine_.projectGeneration(), engine_.revisions().project, engine_.transactionEdits(), engine_.unrecordedEpoch(),
               edits_.history().revision()};
    cleaner_.service(c);
}

} // namespace avgen::app::cleanup
