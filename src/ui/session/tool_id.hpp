#pragma once

// A Session tool, named at compile time (ADR-2261; Studio UI overhaul plan section 8 rule 1).
//
// Studio's panels never spell a tool name. They name a `ToolId` from `tool_ids.gen.hpp`, which `tools/gen_api.sh`
// writes from the engine's own registry, so a misspelt or retired tool is a compile error, and
// `tests/unit/test_ui_tool_ids.cpp` fails when the committed header drifts from the catalogue.
//
// The annotations copied here are the ones the access layer decides with: the execution class (inline or deferred,
// `SessionClient`), whether a call changes the project (the poller's fast window), and the catalogue facts the gates
// read, the show tier among them (ADR-2418, F-12). The full contract stays in `schemas/tool-catalogue.json`.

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

// ADR-2411/2418: what a tool does to a running show, copied from the catalogue's `liveShow` (tool_api.hpp, `LiveShow`).
//   Safe     never stalls a frame
//   Paused   changes the picture and costs a whole-document snapshot at the start of a gesture
//   Never    structural, job, project-lifecycle, seek, import, and the reads that serialise the whole document
// Studio's own session is exempt from the engine's live policy, so while a show runs the UI gates its controls itself,
// from this tier: it holds no table of its own.
enum class LiveTier : std::uint8_t { Safe, Paused, Never };
[[nodiscard]] constexpr const char* liveTierName(LiveTier t) {
    switch (t) {
    case LiveTier::Safe: return "safe";
    case LiveTier::Paused: return "paused";
    case LiveTier::Never: return "never";
    }
    return "safe";
}

// The catalogue's `liveShowWhen` clause (ADR-2418): the tier a call has when its string argument `argument` equals
// `equals` ("safe when scope is values"). `argument` is empty when the tool has none.
struct LiveWhen {
    std::string_view argument;
    std::string_view equals;
    LiveTier tier = LiveTier::Never;
    std::string_view why;
};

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
    LiveTier liveShow = LiveTier::Safe; // the catalogue's `liveShow`
    std::string_view liveShowWhy;       // why it is held back during a show (empty when Safe)
    LiveWhen liveWhen;                  // the per-argument override, if any

    // The tier of a call. `argumentValue` is the value of `liveWhen.argument` in the call's arguments ("" when the call
    // does not carry it): the call gets the clause's tier when it matches, the tool's own tier otherwise.
    [[nodiscard]] constexpr LiveTier tierFor(std::string_view argumentValue = {}) const {
        return !liveWhen.argument.empty() && argumentValue == liveWhen.equals ? liveWhen.tier : liveShow;
    }
    [[nodiscard]] constexpr std::string_view whyFor(std::string_view argumentValue = {}) const {
        return !liveWhen.argument.empty() && argumentValue == liveWhen.equals ? liveWhen.why : liveShowWhy;
    }

    friend constexpr bool operator==(const ToolId& a, const ToolId& b) { return a.name == b.name; }
};

} // namespace avgen::ui::session
