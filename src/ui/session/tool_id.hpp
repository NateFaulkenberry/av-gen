#pragma once

// A Session tool, named at compile time (ADR-2261; Studio UI overhaul plan section 8 rule 1).
//
// Studio's panels never spell a tool name. They name a `ToolId` from `tool_ids.gen.hpp`, which `tools/gen_api.sh`
// writes from the engine's own registry, so a misspelt or retired tool is a compile error, and
// `tests/unit/test_ui_tool_ids.cpp` fails when the committed header drifts from the catalogue.
//
// The annotations copied here are the ones the access layer decides with: the execution class (inline or deferred,
// `SessionClient`), whether a call changes the project (the poller's fast window, the live overlay), and the
// catalogue facts the gates and the live overlay read. The full contract stays in `schemas/tool-catalogue.json`.

#include <cstdint>
#include <string_view>

namespace avgen::ui::session {

// The catalogue's `executionClass` (docs/api/tools.md): what the call costs and where it may run.
enum class ExecClass : std::uint8_t { Read, Instant, Rebind, Structural, Session, Job };
[[nodiscard]] constexpr std::string_view execClassName(ExecClass c) {
    switch (c) {
    case ExecClass::Read: return "read";
    case ExecClass::Instant: return "instant";
    case ExecClass::Rebind: return "rebind";
    case ExecClass::Structural: return "structural";
    case ExecClass::Session: return "session";
    case ExecClass::Job: return "job";
    }
    return "read";
}

struct ToolId {
    std::string_view name;   // "parameter.set": the wire name, exactly
    std::string_view domain; // "parameter"
    ExecClass execClass = ExecClass::Read;
    bool readOnly = false;
    bool mutatesProject = false;
    bool mutatesSession = false;
    bool destructive = false;
    bool expensive = false;
    bool undoable = false;
    bool supportsProgress = false;
    bool supportsCancellation = false;
    bool requiresApproval = false;
    bool hasOutputSchema = false; // a typed view may bind it (views.hpp); without one it binds as untyped JSON
    int since = 1;                // the API level the tool appeared at

    friend constexpr bool operator==(const ToolId& a, const ToolId& b) { return a.name == b.name; }
};

} // namespace avgen::ui::session
