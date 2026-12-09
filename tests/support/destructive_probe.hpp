#pragma once

// A destructive tool a transaction cannot undo, for the tests of the confirmation the runner asks before it
// (`needsConfirmation`, tool_runner.cpp). The engine's catalogue has none left since ADR-2431 made
// `audio.remove_stem` an undoable edit, so the tests bring their own: a session write (`mutatesSession`), `destructive`,
// not `undoable`, that does nothing when it runs.

#include "ai/tool_api.hpp"

namespace avgen::testsupport {

inline ai::Tool destructiveProbeTool() {
    ai::Tool t;
    t.definition.name = "test.discard_work";
    t.definition.title = "Discard work";
    t.definition.description = "A test probe: destructive, and outside what a rollback restores.";
    t.definition.inputSchema = ai::schema::object(nlohmann::json::object());
    ai::ToolAnnotations a;
    a.mutatesSession = true;
    a.destructive = true;
    a.undoable = false;
    a.requiresMainThread = true;
    a.liveShow = ai::LiveShow::Never;
    a.liveShowWhy = "a test probe";
    t.definition.annotations = std::move(a);
    t.execute = [](const nlohmann::json&, ai::ToolContext&) { return ai::ToolResult::ok(nlohmann::json::object(), "discarded"); };
    return t;
}

} // namespace avgen::testsupport
