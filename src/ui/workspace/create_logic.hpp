#pragma once

// The Create workspace's decisions, without a window (ADR-2278, ADR-2279; plan section 5.2, A2 report section 4).
//
// An ITERATION is one request: one control-plane task. Phase B builds the frame on today's single-agent loop
// (`ai::ControlPlane`, `ai::AgentTask`): the rail of iterations, the task card, the composer, Steps behind a
// disclosure, Undo iteration, the not-configured state and the reset on a project switch. Results, notes and the
// result viewer are Phase C1.
//
// `IterationLog` is the rail's model. It folds two sources into one list, oldest first:
//   - the project's journal (`app/workspace_journal`), which is what survives a restart; and
//   - the control plane's live tasks from this run, which add what only the running session has: the steps, the
//     elapsed time, the state while working, and the history token Undo iteration needs.
// It writes the journal's `iteration` record when it first sees a task, and the `outcome` record when the task
// reaches a terminal state, copying every value from `ai::TaskOutcome`.
//
// The gates (Send, Stop, Undo iteration) are pure functions of the facts, so the composer, the card's buttons, the
// palette and Cmd+Enter all answer the same way with the same reason.

#include "ai/agent_task.hpp"
#include "app/workspace_journal.hpp"
#include "ui/ai_panel_logic.hpp"
#include "ui/session/gates.hpp"
#include "ui/studio/store.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {
class ControlPlane;
} // namespace avgen::ai

namespace avgen::ui::workspace {

// The command ids the workspace registers (the palette, Cmd+Enter, the card's buttons).
namespace cmd {
inline constexpr const char* kSend = "create.send";
inline constexpr const char* kStop = "create.stop";
inline constexpr const char* kUndoIteration = "create.undo_iteration";
inline constexpr const char* kToggleSteps = "create.toggle_steps";
} // namespace cmd

// ---- an iteration's status ---------------------------------------------------------------------------------------

enum class IterationStatus : std::uint8_t {
    Working,          // the task is running (any non-terminal state but AwaitingApproval)
    NeedsDecision,    // a proposed plan waits for the person (AwaitingApproval); nothing has changed yet
    Done,             // completed
    Failed,           // failed; what it did is rolled back when `rolledBack`
    Stopped,          // cancelled by the person; rolled back
    Declined,         // the person rejected the proposal; nothing changed
    NoOutcome,        // the journal started it but holds no outcome: the run that made it ended first
};

[[nodiscard]] IterationStatus statusOf(ai::TaskState state, const ai::TaskOutcome& outcome);
// From the journal's terminal state name; NoOutcome when there is no outcome.
[[nodiscard]] IterationStatus statusFromJournal(const std::optional<app::JournalOutcome>& outcome);
// The journal's terminal state name for a terminal status ("completed", "failed", "cancelled", "rejected").
[[nodiscard]] std::string_view journalStateName(IterationStatus status);
// What the rail and the card say: "Working", "Needs your decision", "Done", "Failed", "Stopped", "Declined", ...
[[nodiscard]] std::string_view statusLabel(IterationStatus status, bool rolledBack);
// The store's `agents` vocabulary (store.cpp's AgentsSlice::active treats done, rolled back, failed and cancelled as
// finished).
[[nodiscard]] std::string_view agentStateName(IterationStatus status, bool rolledBack);
[[nodiscard]] bool isTerminal(IterationStatus status);

// ---- the journal's outcome, copied from the control plane ---------------------------------------------------------

[[nodiscard]] app::JournalOutcome outcomeFrom(std::string iterationId, IterationStatus status,
                                              const ai::TaskOutcome& outcome, std::string at);

// ---- the rail's model --------------------------------------------------------------------------------------------

struct Iteration {
    std::string id;      // `<run token>/<task id>`
    int n = 0;
    std::string request;
    std::string at;
    std::shared_ptr<ai::AgentTask> task; // this run's task; null for an iteration read from the journal
    std::optional<app::JournalOutcome> outcome; // read from the journal, or written by this run
    [[nodiscard]] bool live() const { return task != nullptr; }
};

class IterationLog {
public:
    // A project's journal becomes the log (or nothing, for no project). `runToken` prefixes this run's ids. Task ids in
    // `foreign` belong to another project's log and are never adopted into this one.
    void reset(app::JournalState journal, std::string runToken, std::set<std::string> foreign = {});

    // Adopts the plane's tasks this log has not seen (oldest first) and notices the ones that finished. Returns the
    // journal records to append, in order: an `iteration` record per new task, an `outcome` record per finished one.
    [[nodiscard]] std::vector<nlohmann::json> sync(const std::vector<std::shared_ptr<ai::AgentTask>>& tasks,
                                                   std::string_view at);

    [[nodiscard]] const std::vector<Iteration>& iterations() const { return iterations_; }
    [[nodiscard]] const Iteration* find(std::string_view id) const;
    [[nodiscard]] const Iteration* newest() const { return iterations_.empty() ? nullptr : &iterations_.back(); }
    // This run's task ids in the log, for `foreign` when the project changes.
    [[nodiscard]] std::set<std::string> taskIds() const;
    // Live iterations whose outcome is not written yet (running, or waiting for a decision).
    [[nodiscard]] std::vector<const Iteration*> unfinished() const;
    [[nodiscard]] const app::JournalReadReport& readReport() const { return report_; }
    [[nodiscard]] const std::string& runToken() const { return runToken_; }

private:
    std::vector<Iteration> iterations_;
    std::set<std::string> foreign_;
    std::string runToken_;
    app::JournalReadReport report_;
};

[[nodiscard]] IterationStatus statusOf(const Iteration& it);
[[nodiscard]] bool rolledBack(const Iteration& it);

// The store's `agents` projection: this run's iterations, newest first.
[[nodiscard]] std::vector<studio::AgentTask> agentsProjection(const IterationLog& log);

// ---- the gates ---------------------------------------------------------------------------------------------------

struct ComposerFacts {
    bool hasPlane = true;     // this build and this session have a control plane
    bool configured = false;  // a provider is connected
    bool projectOpen = false;
    bool taskRunning = false; // a task is running or waits for a decision (the plane runs one at a time)
    bool hasText = false;
};
[[nodiscard]] session::Gate sendGate(const ComposerFacts& f);
[[nodiscard]] session::Gate stopGate(const ComposerFacts& f);

// Undo iteration (ADR-752's rule, `taskUndoState`): offered only while the iteration's edit is the newest on the one
// history, so it is exactly one Cmd+Z. `historyState`/`historyCanUndo` are the edit history's now.
[[nodiscard]] session::Gate undoIterationGate(const Iteration* it, std::uint64_t historyState, bool historyCanUndo);

// ---- Steps -------------------------------------------------------------------------------------------------------

// The transcript behind the Steps disclosure: every activity except the bookkeeping (state changes, the start line).
[[nodiscard]] std::vector<ai::Activity> visibleSteps(const std::vector<ai::Activity>& activities);

// Where the journal stands, in one line for the rail's foot ("" when it is being written normally).
struct JournalFacts {
    bool projectOpen = false;
    bool hasFolder = false;
    bool writable = false;
    std::string lastError;
    app::JournalReadReport read;
};
[[nodiscard]] std::string journalNote(const JournalFacts& f);

// ---- the workspace's model, once a frame ---------------------------------------------------------------------------

// What the Create workspace knows between frames, without a window: the log, the journal it writes, and the reset on a
// project switch. The view (create_workspace.cpp) keeps only panel-local state and clears it when `resets()` moves.
class CreateModel {
public:
    ai::ControlPlane* plane = nullptr;   // null: no assistant in this build or session
    studio::StudioStore* store = nullptr;

    explicit CreateModel(std::string runToken);

    // Every frame. When the store's project generation moves: the first project this run sees is adopted together
    // with any task that ran before it was known (a command-line --ai-script); every later move first writes the old
    // project's news to its journal, then clears the plane's finished history (it used never to be cleared), reads
    // the new project's journal and rebuilds the rail from it. Then: journal records for new and finished tasks, and
    // the store's `agents` projection.
    void update(std::chrono::system_clock::time_point now);
    // Submits a request to the plane; writes its iteration record at once. False when the plane refused (one task at
    // a time) or there is no plane.
    bool submit(std::string request, std::chrono::system_clock::time_point now);

    [[nodiscard]] const IterationLog& log() const { return log_; }
    [[nodiscard]] const std::filesystem::path& journalFile() const { return journalFile_; }
    [[nodiscard]] JournalFacts journalFacts() const;
    [[nodiscard]] ComposerFacts composerFacts(bool hasText) const;
    // Bumps on every project reset.
    [[nodiscard]] std::uint64_t resets() const { return resets_; }

private:
    void adoptProject(std::set<std::string> foreign);
    void write(const std::vector<nlohmann::json>& records, const std::filesystem::path& file, bool writable);

    std::string runToken_;
    IterationLog log_;
    std::uint64_t generation_ = 0;
    bool sawProject_ = false;
    std::uint64_t resets_ = 0;
    std::filesystem::path journalFile_;
    bool journalWritable_ = false;
    std::string journalError_;
    // Iterations of a project no longer open, still running: their outcome goes to their own journal.
    struct Pending {
        std::shared_ptr<ai::AgentTask> task;
        std::string iterationId;
        std::filesystem::path journal;
        bool writable = false;
    };
    std::vector<Pending> pending_;
    // U-20: the last `session` record this project's journal holds ("<session>\n<account>"), and the plane's
    // conversation generation when it was adopted (a record is written only for a change made since).
    std::string lastSession_;
    std::uint64_t sessionGeneration_ = 0;
};

} // namespace avgen::ui::workspace
