#pragma once

// ADR-2271: an open lets go of the undo history only when it replaced the document.
//
// Studio used to clear the history (and the world editor's state) *before* every open, so a failed open -- a corrupt
// file, a project from a newer build -- left the person exactly where they were except that Undo was gone. The engine
// guarantees that a failed open changed nothing, or (ADR-2164) left an empty untitled project in place of the old
// one. So the history now goes only when the open succeeded, or when the open failed after the document was already
// replaced (the project or the scene generation moved: the history describes a world that is gone either way).
//
// On a success the clear still happens, and after the load rather than before it: the history's base state is then
// the document that arrived (EditSystem's Change::Clear records the revisions as they are), so the new project is
// clean, as ADR-092 and ADR-440 require.

#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "core/error.hpp"

#include <utility>

namespace avgen::app {

// `open` performs the load (`Engine::loadFile`, a recipe's generation); `dropDocumentState` is run with the clear,
// for what else describes the old document (the world editor's selection and gesture).
template <typename Open, typename Drop>
Result<void> openThenClearHistory(Engine& engine, EditSystem& edits, Open&& open, Drop&& dropDocumentState) {
    const auto project = engine.projectGeneration();
    const auto scene = engine.sceneGeneration();
    Result<void> r = std::forward<Open>(open)();
    const bool replaced = engine.projectGeneration() != project || engine.sceneGeneration() != scene;
    if (r || replaced) {
        std::forward<Drop>(dropDocumentState)();
        edits.clearHistory();
    }
    return r;
}

} // namespace avgen::app
