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
//
// A `message` (ADR-2360, C0.3) is one row of the Create thread: what the person typed, or what the session returned
// (the orchestrator's closing words), verbatim. `role` is "person" or "orchestrator"; `iteration` names the iteration
// the message went with (a person's) or came from (the orchestrator's). Ids are `<iteration id>/p<k>` and
// `<iteration id>/o`, so a message is written once per iteration and a restated one supersedes.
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
    std::string at;
    nlohmann::json raw; // the record as written, unknown fields included
};

struct JournalIteration {
    std::string id;
    int n = 0;              // the iteration number in this project (#1, #2, ...)
    std::string parent;     // the iteration this one revises; empty in this build (revisions are Phase C)
    std::string request;    // the person's words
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

// One row of the Create thread (C0.3): a person's message or the orchestrator's, verbatim.
struct JournalMessage {
    std::string id;
    std::string iteration; // the iteration it went with (person) or came from (orchestrator); may be empty
    std::string role;      // "person" or "orchestrator"
    std::string text;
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

struct JournalReadReport {
    std::size_t lines = 0;          // non-empty lines seen
    std::size_t records = 0;        // records folded in
    std::size_t torn = 0;           // an unparseable LAST line with no newline: a write cut short
    std::size_t invalid = 0;        // an unparseable line elsewhere, or a known type missing its key fields
    std::size_t newerVersion = 0;   // "v" above kJournalVersion
    std::size_t unknownType = 0;    // a type this build does not read (notes, delegations, the review set: Phase C)
    std::size_t orphanOutcomes = 0; // an outcome for an iteration the journal never started
    [[nodiscard]] std::size_t skipped() const { return torn + invalid + newerVersion + unknownType + orphanOutcomes; }
};

struct JournalState {
    std::vector<JournalIteration> iterations; // in the order each id first appeared (oldest first)
    std::optional<JournalSession> session;    // the last `session` record
    JournalReadReport report;
    std::vector<JournalMessage> messages;     // C0.3: the thread's messages, in the order each id first appeared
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
// U-20 (OQ6): the journal as a brief for a new Claude session whose predecessor's transcript is lost -- each
// iteration's request and outcome (state, summary, error, what changed), oldest first, at most `cap` bytes: the oldest
// are dropped first. Plain text; never a credential (the journal holds none).
[[nodiscard]] std::string journalPrimer(const JournalState& journal, std::size_t cap = 8000);

[[nodiscard]] nlohmann::json messageRecord(const JournalMessage& message);
[[nodiscard]] std::optional<JournalMessage> parseMessage(const nlohmann::json& record);

[[nodiscard]] nlohmann::json reviewSetRecord(const JournalReviewSet& set);
[[nodiscard]] nlohmann::json reviewRecord(const JournalReview& review);

[[nodiscard]] std::string journalTime(std::chrono::system_clock::time_point t);
// The run token ids are prefixed with: `s-<UTC yyyymmddThhmmssZ>-<pid>`.
[[nodiscard]] std::string journalRunToken(std::chrono::system_clock::time_point started, long pid);

} // namespace avgen::app
