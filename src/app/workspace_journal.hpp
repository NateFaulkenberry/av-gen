#pragma once

// The Create workspace's journal (ADR-2277; plan sections 7.3 and 14 Q7, A2 report section 5.4).
//
// Studio's own record of a project's iterations: `<project>/.avgen/studio/journal.jsonl`, beside the project and never
// inside the project document. It is a log of engine identities, not a second project format:
//
//   - **Append only.** One JSON object per line, never rewritten. The current state is the fold of every record: a
//     later record supersedes an earlier one with the same key.
//   - **Read tolerantly.** A torn last line (a crash mid-write), a line that is not JSON, a record of a newer version
//     or of a type this build does not know is skipped and counted, never fatal. The reader never refuses a journal.
//   - **Computes nothing.** Every value in an `outcome` record is copied from the engine's or the control plane's
//     result (`ai::TaskOutcome`, whose `changedTargets` and counts come from `transaction.commit`). The journal adds
//     only its own bookkeeping: the record type, the id, the iteration number and the wall-clock time it was written.
//
// Records in this build (version 1):
//
//   {"v":1,"type":"iteration","id":"s-20261127T101500Z-4711/task-3","n":3,"request":"...","at":"2026-11-27T10:15:02Z"}
//   {"v":1,"type":"outcome","iteration":"s-.../task-3","state":"completed","summary":"...","error":"",
//    "toolCalls":4,"modelTurns":2,"rolledBack":false,"transaction":{"changedTargets":["scene/volumeDensity"]},
//    "usage":{"in":1200,"out":310},"at":"..."}
//   {"v":1,"type":"reviewset","enabled":true,"moments":[{"name":"chorus","time":62.5}],"at":"..."}
//   {"v":1,"type":"review","iteration":"s-.../task-3","jobs":[{"moment":"chorus","time":62.5,"job":"s-.../job-4",
//    "path":"renders/review/it3-chorus.png"}],"at":"..."}
//   {"v":1,"type":"message","id":"s-.../task-3/p1","iteration":"s-.../task-3","role":"person","text":"...","at":"..."}
//   {"v":1,"type":"delegation", ...}   (ADR-2420; see JournalDelegation)
//
// A `message` (ADR-2360, C0.3) is one row of the Create thread: what the person typed, or what the session returned
// (the orchestrator's closing words), verbatim. `role` is "person", "orchestrator" or "agent" (an agent's closing words, with
// `agent` and `delegation`; ADR-2420); `iteration` names the iteration
// the message went with (a person's) or came from (the orchestrator's). Ids are `<iteration id>/p<k>` and
// `<iteration id>/o` (the closing reply; `<iteration id>/o<k>` for each before it, ADR-3272) (an agent's: `<iteration id>/a/<tool_use id>`), so a message is written once per iteration and a restated one supersedes.
//
// A `note` (C1, ADR-2277 amendment) is a person's mark on the picture: a pin, a region or a moment, with its words, the
// node it snapped to and the iteration it was made on. A later `note` record with the same id restates it (its text,
// its node, its status), so the fold keeps the last; "deleted" is a status, never a rewrite:
//
//   {"v":1,"type":"note","id":"s-.../n3","author":"person","kind":"pin|region|time","text":"too white",
//    "anchor":{"source":"viewport|result","x":0.42,"y":0.31,"x2":0.6,"y2":0.5,"time":12.0,"timeEnd":14.0,
//              "output":{"job":"job-5","file":"renders/it3/onKick.png","sha256":"...","current":false}},
//    "node":"Snare_Glow","iteration":"s-.../task-3","status":"open|sent|resolved|deleted","sentIn":"s-.../task-4",
//    "sentMessage":"s-.../task-4/p2",
//    "at":"..."}
//
// Ids are per Studio run for now: a run token (`s-<UTC start>-<pid>`) and the control plane's task id. Unique job ids,
// provenance and the transaction's whole `affected` block arrive with API level 3 and the control-plane change U-8;
// the fold keeps any field it does not know (`raw`), so a newer writer's record still reads here.
//
// ImGui-free and engine-free: tested in tests/unit/test_workspace_journal.cpp.

#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::app {

inline constexpr int kJournalVersion = 1;

// `<project folder>/.avgen/studio/journal.jsonl`. Empty for an empty folder.
[[nodiscard]] std::filesystem::path journalPath(const std::filesystem::path& projectFolder);

// What an `outcome` record holds, as read back. The terminal state names are the journal's own vocabulary:
// "completed", "failed", "cancelled", "rejected".
struct JournalOutcome {
    std::string iteration;
    std::string state;
    std::string summary;
    std::string error;
    bool rolledBack = false;
    int toolCalls = 0;
    int modelTurns = 0;
    std::vector<std::string> changedTargets; // transaction.changedTargets, verbatim
    nlohmann::json affected;                 // transaction.affected (U-8): the engine's whole block, null when absent
    std::optional<std::uint64_t> tokensIn;
    std::optional<std::uint64_t> tokensOut;
    // ADR-2420: per agent role ("avgen" = the orchestrator, "engine", "art"): {toolCalls, changedTargets, jobs,
    // tokens{in,out,cached}, seconds}, copied from `ai::TaskOutcome::byAgent`. Null when the iteration ran without agents.
    nlohmann::json byAgent;
    // ADR-2450: the account's weekly utilisation (0..1) as Claude Code last reported it when the iteration began and when it
    // ended, so the Usage section can say how much of the week it spent. Absent when no weekly report was seen.
    std::optional<double> weeklyBefore;
    std::optional<double> weeklyAfter;
    std::string at;
    nlohmann::json raw; // the record as written, unknown fields included
};

struct JournalIteration {
    std::string id;
    int n = 0;              // the iteration number in this project (#1, #2, ...)
    std::string parent;     // the iteration this one revises; empty in this build (revisions are Phase C)
    std::string request;    // the person's words
    std::string assistant;  // ADR-3400: "gemini"; empty: Claude (no field is written)
    std::string at;
    std::optional<JournalOutcome> outcome;
    nlohmann::json raw;
};

// U-20: a `session` record, the Claude Code conversation the project's assistant continues (the Claude accounts
// plan, section 2.5): its session id and the account it last ran on. Never a credential.
struct JournalSession {
    std::string claudeSession;
    std::string account;
    std::string at;
};

// One row of the Create thread (C0.3): a person's message, the orchestrator's or an agent's, verbatim. An agent's
// (ADR-2420, `role` "agent") names the agent that said it (`agent`: "engine" or "art") and its delegation.
struct JournalMessage {
    std::string id;
    std::string iteration; // the iteration it went with (person) or came from (orchestrator, agent); may be empty
    std::string role;      // "person", "orchestrator" or "agent"
    std::string text;
    std::string agent;      // role "agent": the agent's role name
    std::string delegation; // role "agent": the delegation's id (a `delegation` record's id)
    std::string at;
    nlohmann::json raw;
};
[[nodiscard]] bool knownMessageRole(std::string_view role);

// C1 (ADR-2360, the result viewer): the review set. `reviewset` is the project's list of named moments every iteration
// renders (and the switch that turns the auto-render off); the last record wins. `review` is one iteration's renders
// of it: one entry per moment with the render job's id, so the results stay attached to the iteration after a restart.
// A later `review` record for the same iteration supersedes the earlier one.
struct JournalMoment {
    std::string name;
    double time = 0.0; // seconds
};
struct JournalReviewSet {
    bool enabled = true;
    std::vector<JournalMoment> moments;
    std::string at;
};
struct JournalReviewJob {
    std::string moment;
    double time = 0.0;
    std::string job;    // the engine's job id ("" when the render was refused)
    std::string path;   // the image the render writes
    std::string error;  // why it was not rendered ("" when it was)
};
struct JournalReview {
    std::string iteration;
    std::vector<JournalReviewJob> jobs;
    std::string at;
};
// A note's mark on the picture. Coordinates are normalised to the image rectangle (0..1 from the top-left): a pin is
// (x, y), a region the box (x, y)-(x2, y2). `time` is the moment the picture shows (the viewport's playhead when the
// note was made, or the result's own time); a "time" note has no point and may carry a range (`timeEnd`).
struct JournalNote {
    std::string id;
    std::string author = "person"; // "person" or an agent role
    std::string kind;              // "pin", "region", "time" or "drawing"
    std::string text;
    std::string source;            // "viewport" or "result"
    std::string outputJob;         // result notes: the output's job id
    std::string outputFile;
    std::string outputSha;
    std::optional<bool> outputCurrent; // whether the result showed the scene as it was
    // ADR-2730: a note on a clip frame says which frame of the clip it was made on, and how far into the clip that is
    // (`time` stays the project moment, as for any result). It shows only while the playhead is on that frame.
    std::optional<std::int64_t> outputFrame;
    std::optional<double> outputClipTime;
    // A note on the 3D scene (Inspect): the world point it marks. `node` (when set) is the object it was made on, and
    // `x`, `y` are where it was on the screen when made. It shows while the point is in view.
    std::optional<std::array<double, 3>> world;
    double x = 0.0, y = 0.0, x2 = 0.0, y2 = 0.0;
    // ADR-3271: a "drawing" is one pencil stroke on a result: its shape ("line" or "arrow") and its points (x0, y0, x1,
    // y1, ... in the picture's 0..1 coordinates); `marked` is the picture with the drawing on it, written when it is sent.
    std::string shape;
    std::vector<float> points;
    std::string marked;
    std::optional<double> time;
    std::optional<double> timeEnd;
    std::string node;      // the node it snapped to; empty: none (unsnapped, or nothing was under it)
    std::string iteration; // the iteration it was made on; empty: none yet
    std::string status = "open"; // open, sent, resolved, deleted
    std::string sentIn;    // the iteration it was sent with, once sent
    std::string sentMessage; // the message it went with, when that was one sent while the iteration ran (ADR-3272)
    std::string at;
    nlohmann::json raw;
};
[[nodiscard]] bool knownNoteKind(std::string_view kind);
[[nodiscard]] bool knownNoteStatus(std::string_view status);
// U-4 (decision gates): a `decision` record, one question the engine asked the person and how it was closed. The
// engine does not write the journal; Studio appends the control plane's `DecisionRecord` as one of these. Superseded by
// id like a message.
//   {"v":1,"type":"decision","id":"<iteration>/d1","iteration":"...","kind":"save_discard_cancel","prompt":"...",
//    "tool":"project.close","options":[{"id":"save","label":"...","destructive":false},...],"default":"cancel",
//    "answer":"cancel","answeredBy":"person","applied":false,"note":"","at":"..."}
struct JournalDecisionOption {
    std::string id;
    std::string label;
    bool destructive = false;
};
struct JournalDecision {
    std::string id;
    std::string iteration;
    std::string kind;   // "save_discard_cancel" | "yes_no"
    std::string prompt;
    std::string tool;
    std::string agent; // ADR-2450: the role whose call raised it ("avgen", "engine", "art"); "" in an older journal
    std::vector<JournalDecisionOption> options;
    std::string defaultOption;
    std::string answer;     // an option id, or "stopped" / "cancelled"
    std::string answeredBy; // "person" | "stop" | "engine"
    bool applied = false;
    std::string note;
    std::string at;
    nlohmann::json raw;
};

// ADR-2420 (C2 Piece 4): a `delegation` record, one piece of work the orchestrator handed to an agent, as the control
// plane's ledger reported it when the iteration ended (`ai::TaskOutcome::delegations`). Superseded by id like a message.
//   {"v":1,"type":"delegation","id":"<iteration>/<toolu id>","iteration":"...","agent":"art","description":"...",
//    "state":"completed","startedAt":2.5,"endedAt":44.1,"toolCalls":3,"tokens":18000,
//    "produced":[{"path":"art/preview/obelisk.png","bytes":48213,"sha256":"..."}],"at":"..."}
// `startedAt` and `endedAt` are seconds since the iteration began. `produced` is what the agent's calls wrote under the
// project's `art/` folder (the art lane, Piece 3), paths relative to the project; it is empty until that lane reports.
struct JournalProduced {
    std::string path;
    std::uint64_t bytes = 0;
    std::string sha256;
};
struct JournalDelegation {
    std::string id;
    std::string iteration;
    std::string agent;       // "engine" or "art" (an unknown role is kept as written)
    std::string description; // the orchestrator's one-line brief
    std::string state;       // "running", "completed", "failed", "stopped"
    double startedAt = 0.0;
    double endedAt = 0.0;
    int toolCalls = 0;
    std::uint64_t tokens = 0;
    std::vector<JournalProduced> produced;
    std::string at;
    nlohmann::json raw;
};
// The delegation's own id (the Agent tool_use block's), i.e. `id` after the iteration's prefix.
[[nodiscard]] std::string delegationToolUseId(const JournalDelegation& d);
[[nodiscard]] std::string delegationJournalId(std::string_view iteration, std::string_view toolUseId);
[[nodiscard]] bool knownDelegationState(std::string_view state);

struct JournalReadReport {
    std::size_t lines = 0;          // non-empty lines seen
    std::size_t records = 0;        // records folded in
    std::size_t torn = 0;           // an unparseable LAST line with no newline: a write cut short
    std::size_t invalid = 0;        // an unparseable line elsewhere, or a known type missing its key fields
    std::size_t newerVersion = 0;   // "v" above kJournalVersion
    std::size_t unknownType = 0;    // a type this build does not read
    std::size_t orphanOutcomes = 0; // an outcome for an iteration the journal never started
    [[nodiscard]] std::size_t skipped() const { return torn + invalid + newerVersion + unknownType + orphanOutcomes; }
};

struct JournalState {
    std::vector<JournalIteration> iterations; // in the order each id first appeared (oldest first)
    std::optional<JournalSession> session;    // the last `session` record
    std::string geminiSession;                // ADR-3400: the last `geminiSession` record's conversation, agy's own id
    JournalReadReport report;
    std::vector<JournalNote> notes;           // C1: the notes, in the order each id first appeared (deleted ones too)
    std::vector<JournalDecision> decisions;   // U-4: the closed decisions, in the order each id first appeared
    std::vector<JournalMessage> messages;     // C0.3: the thread's messages, in the order each id first appeared
    std::vector<JournalDelegation> delegations; // ADR-2420: in the order each id first appeared
    std::optional<JournalReviewSet> reviewSet; // C1: the last `reviewset` record
    std::vector<JournalReview> reviews;        // C1: one per iteration, in the order each first appeared
    [[nodiscard]] int lastNumber() const;     // the highest `n`, 0 when none
    [[nodiscard]] const JournalIteration* find(std::string_view id) const;
};

// The fold of a journal's text. Never fails: what it cannot read is counted in `report`.
[[nodiscard]] JournalState foldJournal(std::string_view text);
// The journal at `file`. A missing file is an empty journal; an unreadable one is an error.
[[nodiscard]] Result<JournalState> readJournal(const std::filesystem::path& file);

// Appends one record as one line, creating `.avgen/studio/` when needed. When the file's last line was torn (no
// trailing newline) a newline is written first, so the new record never fuses with the torn one.
[[nodiscard]] Result<void> appendJournalRecord(const std::filesystem::path& file, const nlohmann::json& record);

// Record builders. `at` is an ISO-8601 UTC time (`journalTime`).
[[nodiscard]] nlohmann::json iterationRecord(const JournalIteration& it);
// The outcome as the journal stores it; `parseOutcome` reads it back.
[[nodiscard]] nlohmann::json outcomeRecord(const JournalOutcome& outcome);
[[nodiscard]] std::optional<JournalOutcome> parseOutcome(const nlohmann::json& record);
[[nodiscard]] nlohmann::json sessionRecord(const JournalSession& session);
//   {"v":1,"type":"geminiSession","conversation":"...","at":"..."}   (ADR-3400)
[[nodiscard]] nlohmann::json geminiSessionRecord(const std::string& conversation, const std::string& at);
// U-20 (OQ6): the journal as a brief for a new Claude session whose predecessor's transcript is lost -- each
// iteration's request and outcome (state, summary, error, what changed), oldest first, at most `cap` bytes: the oldest
// are dropped first. Plain text; never a credential (the journal holds none).
[[nodiscard]] std::string journalPrimer(const JournalState& journal, std::size_t cap = 8000);
// ADR-3400: the same, of what other assistants were asked since `assistant` ("claude" or "gemini") last did something. Empty: nothing.
[[nodiscard]] std::string journalHandover(const JournalState& journal, std::string_view assistant, std::size_t cap = 8000);

[[nodiscard]] nlohmann::json delegationRecord(const JournalDelegation& delegation);
[[nodiscard]] std::optional<JournalDelegation> parseDelegation(const nlohmann::json& record);

[[nodiscard]] nlohmann::json decisionRecord(const JournalDecision& decision);
[[nodiscard]] std::optional<JournalDecision> parseDecision(const nlohmann::json& record);

[[nodiscard]] nlohmann::json messageRecord(const JournalMessage& message);
[[nodiscard]] std::optional<JournalMessage> parseMessage(const nlohmann::json& record);

[[nodiscard]] nlohmann::json reviewSetRecord(const JournalReviewSet& set);
[[nodiscard]] nlohmann::json reviewRecord(const JournalReview& review);
[[nodiscard]] nlohmann::json noteRecord(const JournalNote& note);
[[nodiscard]] std::optional<JournalNote> parseNote(const nlohmann::json& record);

[[nodiscard]] std::string journalTime(std::chrono::system_clock::time_point t);
// The run token ids are prefixed with: `s-<UTC yyyymmddThhmmssZ>-<pid>`.
[[nodiscard]] std::string journalRunToken(std::chrono::system_clock::time_point started, long pid);

} // namespace avgen::app
