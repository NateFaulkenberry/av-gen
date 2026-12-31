#pragma once

// The Create workspace's decisions, without a window (ADR-2278, ADR-2279, ADR-2360; plan section 5.2, A2 report
// section 4; the create-layout design note, D8).
//
// An ITERATION is one request: one control-plane task. The frame (C0.3, D8) is a header row, a thread of messages and
// system cards with the composer under it on the left, and the results grouped by iteration on the right; Steps and
// the change set are behind Details. This file holds the iteration log the thread and the results are built from, the
// journal it writes, the gates and the project-switch reset; `create_thread_logic` and `create_results_logic` hold the
// rest.
//
// `IterationLog` folds two sources into one list, oldest first:
//   - the project's journal (`app/workspace_journal`), which is what survives a restart; and
//   - the control plane's live tasks from this run, which add what only the running session has: the steps, the
//     elapsed time, the state while working, and the history token Undo iteration needs.
// It writes the journal's `iteration` record and the person's `message` records when it first sees a task, and the
// `outcome` record and the orchestrator's `message` when the task reaches a terminal state, copying every value from
// `ai::TaskOutcome`.
//
// The gates (Send, Stop, Undo iteration) are pure functions of the facts, so the composer, the header's buttons, the
// palette and Cmd+Enter all answer the same way with the same reason.

#include "ai/agent_task.hpp"
#include "assets/archive_extract.hpp"
#include "platform/pasteboard.hpp"
#include "app/workspace_journal.hpp"
#include "ui/ai_panel_logic.hpp"
#include "ui/workspace/review_set_logic.hpp"
#include "ui/session/gates.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/notes_model.hpp"

#include <array>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {
class ControlPlane;
} // namespace avgen::ai

namespace avgen::ui {
class EditHistory;
} // namespace avgen::ui

namespace avgen::ai {
struct FileAccessEnv;
}

namespace avgen::ui::workspace {

// The command ids the workspace registers (the palette, Cmd+Enter, the card's buttons).
namespace cmd {
inline constexpr const char* kSend = "create.send";
inline constexpr const char* kStop = "create.stop";
inline constexpr const char* kUndoIteration = "create.undo_iteration";
inline constexpr const char* kToggleDetails = "create.toggle_details";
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
    Paused,           // Claude Code stopped at a usage limit, a needed sign-in or an error; its transaction is still open
    // U-4 (ADR-2391): the task is Held, which is the project's, not the account's. Nothing writes; its transaction is open.
    HeldDecision,     // the engine asks the person a question ("Waiting for you")
    HeldShow,         // a show is running ("Held while the show runs")
    ShowEnded,        // the show ended and the task waits to be resumed ("Show ended: Resume?")
};

[[nodiscard]] IterationStatus statusOf(ai::TaskState state, const ai::TaskOutcome& outcome);
// From the journal's terminal state name; NoOutcome when there is no outcome.
[[nodiscard]] IterationStatus statusFromJournal(const std::optional<app::JournalOutcome>& outcome);
// The journal's terminal state name for a terminal status ("completed", "failed", "cancelled", "rejected").
[[nodiscard]] std::string_view journalStateName(IterationStatus status);
// What the header and the thread say: "Working", "Needs your decision", "Done", "Failed", "Stopped", "Declined", ...
[[nodiscard]] std::string_view statusLabel(IterationStatus status, bool rolledBack);
// The store's `agents` vocabulary (store.cpp's AgentsSlice::active treats done, rolled back, failed and cancelled as
// finished).
[[nodiscard]] std::string_view agentStateName(IterationStatus status, bool rolledBack);
[[nodiscard]] bool isTerminal(IterationStatus status);
// True for the three Held statuses.
[[nodiscard]] bool isHeld(IterationStatus status);

// ---- the journal's outcome, copied from the control plane ---------------------------------------------------------

[[nodiscard]] app::JournalOutcome outcomeFrom(std::string iterationId, IterationStatus status,
                                              const ai::TaskOutcome& outcome, std::string at);

// ---- the iteration log --------------------------------------------------------------------------------------------

struct Iteration {
    std::string id;      // `<run token>/<task id>`
    int n = 0;
    std::string request;
    std::string at;
    std::shared_ptr<ai::AgentTask> task; // this run's task; null for an iteration read from the journal
    std::optional<app::JournalOutcome> outcome; // read from the journal, or written by this run
    std::vector<app::JournalDecision> decisions; // closed decisions read from the journal (an iteration of an earlier run)
    std::vector<app::JournalDelegation> delegations; // ADR-2420: the agents' work read from the journal (an earlier run)
    ai::AssistantKind assistant = ai::AssistantKind::Claude; // ADR-3400: who was asked
    std::string account; // the Claude account it started on (this run only; "" when unknown)
    // ADR-2450: the account's weekly utilisation (0..1) as Claude Code last reported it when the log first saw the task and
    // when it ended (this run); an earlier run's are read from the journal's outcome.
    std::optional<double> weeklyBefore;
    std::optional<double> weeklyAfter;
    // ADR-3272: the conversation inside a running iteration, this run. The first messages are the ones it was started with.
    struct Said {
        std::size_t first = 0;   // messages it was started with
        std::size_t persons = 0; // person's message ids given so far
        std::map<std::string, std::string> ids; // the plane's message id -> the journal's
        std::size_t messages = 0; // of the task's, already recorded or returned
        std::size_t replies = 0;  // of the task's, already recorded
        std::set<std::string> returned; // already handed back
    } said;
    [[nodiscard]] bool live() const { return task != nullptr; }
};

// The journal's message ids: `<iteration>/p<k>` (the person's k-th, from 1), `<iteration>/o` (the orchestrator's closing
// words) and `<iteration>/o<k>` (what it said before those, ADR-3272).
[[nodiscard]] std::string personMessageId(std::string_view iteration, std::size_t k);
[[nodiscard]] std::string orchestratorMessageId(std::string_view iteration);
[[nodiscard]] std::string orchestratorReplyId(std::string_view iteration, std::size_t k);
// An agent's closing message: `<iteration>/a/<tool_use id>` (ADR-2420).
[[nodiscard]] std::string agentMessageId(std::string_view iteration, std::string_view toolUseId);
// The prompt a turn sends for the person's messages: each verbatim, separated by a blank line.
[[nodiscard]] std::string joinMessages(const std::vector<std::string>& messages);

// ---- agents (ADR-2420, C2 Piece 4) ----------------------------------------------------------------------------------

// The orchestrator's role name in the stream, the outcome's `byAgent` and an actor ("avgen"); the journal's own word for
// it is "orchestrator". Neither is a delegation.
[[nodiscard]] bool isOrchestratorRole(std::string_view role);
// "Orchestrator", "Engine", "Art"; an unknown role is capitalised as written. "" is the orchestrator.
[[nodiscard]] std::string agentLabel(std::string_view role);
// The chip word: "ORCH", "ENGINE", "ART" (a role the build does not know: upper-cased).
[[nodiscard]] std::string agentChip(std::string_view role);
// "Orchestrator", "Engine agent", "Art agent": how a result card names who made it.
[[nodiscard]] std::string agentAuthor(std::string_view role);

// One delegation as the thread shows it, whichever way it was learned: from the live task's activities (running),
// from the control plane's outcome (finished this run) or from the journal (an earlier run). Every value is copied.
struct DelegationView {
    std::string id;        // the journal's id: `<iteration id>/<tool_use id>`
    std::string toolUseId; // the stream's id, which the task's activities carry
    std::string agent;     // "engine" or "art"
    std::string description;
    std::string state;     // "running", "completed", "failed", "stopped"
    double startedAt = 0.0; // seconds since the iteration began
    double endedAt = 0.0;   // 0 while running
    int toolCalls = 0;
    std::uint64_t tokens = 0;
    std::vector<app::JournalProduced> produced;
    std::string summary;   // the agent's closing words
    [[nodiscard]] bool running() const { return state == "running"; }
};
// The iteration's delegations, in the order they began. `agentMessages` (the journal's `role: "agent"` messages) supply
// the closing words of an iteration read from the journal.
[[nodiscard]] std::vector<DelegationView> delegationViews(const Iteration& it,
                                                          const std::vector<app::JournalMessage>& agentMessages = {});
// The journal's record of one view, and the agent's closing message, for `IterationLog::sync` and the tests.
[[nodiscard]] app::JournalDelegation delegationOf(const DelegationView& view, std::string_view iteration, std::string at);
// What one call's activity says about its agent: the role (empty: the orchestrator).
[[nodiscard]] std::string activityAgent(const ai::Activity& a);

class IterationLog {
public:
    // A project's journal becomes the log (or nothing, for no project). `runToken` prefixes this run's ids. Task ids in
    // `foreign` belong to another project's log and are never adopted into this one.
    void reset(app::JournalState journal, std::string runToken, std::set<std::string> foreign = {});

    // Adopts the plane's tasks this log has not seen (oldest first) and notices the ones that finished. Returns the
    // journal records to append, in order: an `iteration` record per new task, an `outcome` record per finished one.
    // `now`, when given, dates a newly seen task's iteration from the task's own start (`now` less its elapsed time):
    // a task that ran before the log saw it (a command-line `--ai-prompt`) is not dated by when it was seen.
    [[nodiscard]] std::vector<nlohmann::json> sync(const std::vector<std::shared_ptr<ai::AgentTask>>& tasks,
                                                   std::string_view at,
                                                   std::optional<std::chrono::system_clock::time_point> now = {});
    // The person's messages a task was submitted with (verbatim, in order), written as `message` records when `sync`
    // first sees the task. A task with none (started elsewhere: the Director, `--ai-prompt`) gets its prompt as one.
    void expectMessages(std::string taskId, std::vector<std::string> messages);
    // ADR-3272: the journal's id for a message delivered into a running task. `sync` writes the message once it was read, and
    // each reply once it is known not to be the closing one, in the order of the conversation.
    std::string messageId(std::string_view iteration, const std::string& deliveredId);
    // The delivered messages that came back unread since the last call: (journal id, the person's words), oldest first.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> takeReturned();
    // The Claude account `sync` stamps on the iterations it adopts from now on.
    void setAccount(std::string account) { account_ = std::move(account); }
    // ADR-2450: reads the account's weekly utilisation now (0..1; nothing when Claude Code reported no weekly figure).
    // `sync` stamps it on an iteration when it adopts it and again when it ends, and writes both in the outcome.
    void setWeeklyProbe(std::function<std::optional<double>()> probe) { weeklyProbe_ = std::move(probe); }
    [[nodiscard]] std::optional<double> weeklyNow() const { return weeklyProbe_ ? weeklyProbe_() : std::nullopt; }
    [[nodiscard]] const std::vector<app::JournalMessage>& messages() const { return messages_; }
    // Moves when an iteration or a message of the log changes (a live task's own changes are `AgentTask::changes`).
    [[nodiscard]] std::uint64_t revision() const { return revision_; }
    // U-4: a decision the control plane closed, as the journal's record. Kept on its iteration (a live one reads its
    // task's own list; this is what the reopened project's thread shows, and what a closed decision is). Not found: false.
    bool addDecision(const app::JournalDecision& decision);

    [[nodiscard]] const std::vector<Iteration>& iterations() const { return iterations_; }
    [[nodiscard]] const Iteration* find(std::string_view id) const;
    [[nodiscard]] const Iteration* newest() const { return iterations_.empty() ? nullptr : &iterations_.back(); }
    // ADR-2651: the newest turn that is an iteration (not conversation): what notes are made on, what a revision follows,
    // what the review set renders.
    [[nodiscard]] const Iteration* newestWork() const;
    // This run's task ids in the log, for `foreign` when the project changes.
    [[nodiscard]] std::set<std::string> taskIds() const;
    // Live iterations whose outcome is not written yet (running, or waiting for a decision).
    [[nodiscard]] std::vector<const Iteration*> unfinished() const;
    [[nodiscard]] const app::JournalReadReport& readReport() const { return report_; }
    [[nodiscard]] const std::string& runToken() const { return runToken_; }

private:
    void syncSaid(Iteration& it, std::string_view at, std::vector<nlohmann::json>& records);
    [[nodiscard]] Iteration* mutableFind(std::string_view id);
    std::uint64_t revision_ = 1;
    std::vector<Iteration> iterations_;
    std::vector<app::JournalMessage> messages_;
    std::map<std::string, std::vector<std::string>> expected_; // task id -> the person's messages
    std::set<std::string> foreign_;
    std::string runToken_;
    std::string account_;
    std::function<std::optional<double>()> weeklyProbe_;
    app::JournalReadReport report_;
};

[[nodiscard]] IterationStatus statusOf(const Iteration& it);
[[nodiscard]] bool rolledBack(const Iteration& it);

// ADR-2651: a CONVERSATION turn, not an iteration. Every message goes to the orchestrator, as in AV Agent; what makes a turn
// an iteration is what it did, as AV Agent's orchestrator opens one only when it starts work (`new_iteration`). A turn is
// conversation while it runs without starting a change, an agent or a render, and stays one when it ends Done having
// changed nothing (no changed target, no affected nodes, routes or files, no render job, no delegation). It has no number
// of its own and no section in the thread: the person's words and the reply are chat. Anything else (a change, a render, a
// delegation, a failure, a stop, a pause, a hold, a pending plan) is an iteration. Read from the journal the same way, so
// an older project's question-only turns read as chat too.
[[nodiscard]] bool isConversation(const Iteration& it);

// The store's `agents` projection: this run's iterations, newest first.
// The newest tool the task started, for the status bar ("scene.set_parameter"); empty before its first one.
[[nodiscard]] std::string currentStep(const ai::AgentTask& task);
// ADR-2450: what the running iteration's agents have spent so far (`ControlPlane::liveByAgent`) and the orchestrator's model.
struct LiveAgents {
    nlohmann::json byAgent;
    std::string orchestratorModel;
    std::map<std::string, std::string> agentModels; // ADR-2451: each delegated role's model as Settings has it now
};
// ADR-2451: the models the next launch gives the delegated roles, by role name.
[[nodiscard]] std::map<std::string, std::string> agentModelsOf(const ai::ControlPlane* plane);
// The whole seconds the running task has run (its rows show durations), or -1 with none running.
[[nodiscard]] std::int64_t liveSecond(const IterationLog& log);
// ADR-2450: the active account's weekly utilisation (0..1) as Claude Code last reported it; nothing when it reported a
// different window or none.
[[nodiscard]] std::optional<double> weeklyUtilisation(const ai::ControlPlane* plane);
// ADR-2451: the weekly guard. Before a message starts an iteration, an account at or above this share of its weekly limit
// (Claude Code's own utilisation, 0..1) is asked about first.
inline constexpr double kWeeklyGuardAt = 0.90;
// "This account is at 91% of its weekly limit." when `weekly` is at or above the guard; "" when it is below it or unknown
// (no reading: nothing to warn about). The percentage is rounded to a whole number.
[[nodiscard]] std::string weeklyGuardText(std::optional<double> weekly);
// ADR-2450: the lines of the status bar's tooltip for one iteration, orchestrator first, then each delegated agent in the
// plan's order. Empty when no agent was delegated to. `elapsed` is the task's seconds so far (a delegation's `startedAt` is
// on the same clock).
[[nodiscard]] std::vector<studio::AgentLine> agentLines(const Iteration& it, const LiveAgents& live, double elapsed);
// `live`, when given, is for the newest unfinished iteration (the plane runs one at a time).
[[nodiscard]] std::vector<studio::AgentTask> agentsProjection(const IterationLog& log, const LiveAgents* live = nullptr);

// ---- the gates ---------------------------------------------------------------------------------------------------

// ADR-3400: what the assistant still needs from the person, in this order.
enum class AssistantStep : std::uint8_t {
    None,
    Choose,  // Claude or Gemini
    SetUp,   // Gemini: agy is missing, too old or signed out (`ComposerFacts::problem`)
    Notice,  // Gemini: what goes to Google
    Project, // Gemini: this project went to Claude until now
};
// What Create cannot see itself: the settings, and the person's agy.
struct AssistantFacts {
    bool ask = false;     // the person has not chosen, and both are possible
    std::string problem;  // why Gemini cannot work now, as a sentence
    bool canSignIn = false; // ... and signing in is what it needs
    bool claudeToo = false; // there is a Claude account to go back to
};

struct ComposerFacts {
    ai::AssistantKind assistant = ai::AssistantKind::Claude;
    AssistantStep step = AssistantStep::None;
    AssistantFacts about; // the step's
    bool hasPlane = true;     // this build and this session have a control plane
    bool configured = false;  // the assistant can run (signed in)
    bool projectOpen = false;
    bool taskRunning = false; // a task is running, paused or waits for a decision (the plane runs one at a time)
    bool hasText = false;
    bool takesMessages = false; // ADR-3272: the running request is this project's and reads a message now
    std::size_t waiting = 0;  // messages Studio holds: the running request takes none, or gave them back unread
    std::size_t openNotes = 0; // notes that go with the next message (Send carries them)
    bool showActive = false;  // a show is running: nothing is sent on its own
    std::string blocked;      // ADR-3422: why the agents can't work in this project's folder ("": they can)
};
// ADR-3422: what stands between the agents and the open project, as the application sees it.
struct ProjectAccessFacts {
    bool gone = false;       // renamed, moved or deleted while open (ADR-3414)
    std::string followsWhen; // gone, and AV Gen goes on in its new place when this is so ("the render ends")
    bool closed = false;     // the folder is, or is inside, a place no agent may read (ai/file_access.hpp)
    bool readOnly = false;   // the folder cannot be written
};
// What the message box shows about it.
struct AgentAccess {
    std::string blocked;      // the line when nothing can be sent ("": it can)
    bool offerSaveCopy = false;
    std::size_t outside = 0;  // files the project uses that are outside it and that the agents cannot read anyway
    bool importable = false;  // ... and Import into Project would bring at least one of them in
};
[[nodiscard]] AgentAccess agentAccessFor(const ProjectAccessFacts& facts);
// Whether `folder`, links followed, is or is inside a place no agent may read (`env`: whose Mac this is).
[[nodiscard]] bool folderClosedToAgents(const std::filesystem::path& folder, const ai::FileAccessEnv& env);
// "3 files are outside this project, so the agents may not be able to open them." ("" for none).
[[nodiscard]] std::string outsideFilesLine(std::size_t files);
// Of the project's outside files, those the agents cannot read anyway. `listed` is the first of them (absolute paths, with
// whether Import into Project takes that kind), `total` how many there are; those not listed are counted. A file under one
// of `readable` (the readable folders, and the files that come with the app) does not count.
struct OutsideFile {
    std::filesystem::path path;
    bool importable = false;
};
[[nodiscard]] AgentAccess withOutsideFiles(AgentAccess access, const std::vector<OutsideFile>& listed, std::size_t total,
                                           const std::vector<std::filesystem::path>& readable);
// Send: while an iteration runs, Send delivers the message into it (ADR-3272), or keeps it ("N waiting") when it takes none
// now; otherwise it starts one with the waiting messages and the draft. (During a show the registry holds Send: it is not live-safe.)
[[nodiscard]] session::Gate sendGate(const ComposerFacts& f);
[[nodiscard]] session::Gate stopGate(const ComposerFacts& f);
// What Send does now.
enum class SendAction : std::uint8_t { Start, Deliver, Queue };
[[nodiscard]] SendAction sendAction(const ComposerFacts& f);
// The waiting messages go on their own when the iteration they waited for ends Done or Failed. After a Stop, a
// decline or a pause they stay until the person sends (they may no longer want them).
[[nodiscard]] bool flushWaiting(const ComposerFacts& f, std::optional<IterationStatus> last);

// Undo iteration (ADR-752's rule, `taskUndoState`): offered only while the iteration's edit is the newest on the one
// history, so it is exactly one Cmd+Z. `historyState`/`historyCanUndo` are the edit history's now.
[[nodiscard]] session::Gate undoIterationGate(const Iteration* it, std::uint64_t historyState, bool historyCanUndo);
// ADR-2973: the history state an iteration's Undo compares with its own (`taskEditState`). An agent request's timeline
// organising is an entry of its own ("Organised the timeline") pushed just above the request's; the iteration is still
// the newest thing when only that entry is above it, and its Undo takes both. `entries` says how many undos that is.
[[nodiscard]] std::uint64_t iterationHistoryState(const EditHistory& history, std::uint64_t taskEditState,
                                                  int* entries = nullptr);

// Names the history entry of each finished iteration "Iteration N: <request>" (once its number is known), so Edit > Undo
// says which iteration it takes back. `done` holds the iterations already named or with nothing to name.
void nameIterationEdits(const IterationLog& log, EditHistory& history, std::set<std::string>& done);

// What a Send puts in the log: the draft with its trailing blanks cut (a newline typed before the send, or a draft of
// blanks, is not part of the message). Enter and Cmd+Enter both send this.
[[nodiscard]] std::string composerSendText(std::string_view draft);

// Attached files. A name safe to write into the project: no path separators or "..", control characters out, the
// readable rest kept ("my mood board.png" stays as it is). Never empty.
[[nodiscard]] std::string attachmentFileName(std::string_view name);
// `<dir>/<name>`, or `<name>-2`, `-3`... before the extension when that exists already.
[[nodiscard]] std::filesystem::path uniqueAttachmentPath(const std::filesystem::path& dir, const std::string& name);
// Copies `source` into `<folder>/references/` (bytes, never a link) under a safe, unused name. Returns the path made;
// on a failure `error` says why and the path is empty.
[[nodiscard]] std::filesystem::path copyReference(const std::filesystem::path& source, const std::filesystem::path& folder,
                                                  std::string& error);
// ADR-3423: what Cmd+V does with what is on the clipboard.
enum class PasteKind : std::uint8_t { Text, Files, Picture };
// Copied picture files are attached. A picture with no words of its own is attached (a screenshot, a browser's Copy Image,
// also when it brings only the picture's address); where there are words, the words are pasted.
[[nodiscard]] PasteKind pasteKind(const platform::PasteboardContents& contents);
// The files of `files` that are pictures, by their name.
[[nodiscard]] std::vector<std::filesystem::path> pictureFiles(const std::vector<std::filesystem::path>& files);
// Writes a pasted picture as `<folder>/references/Pasted picture N.<ext>`, the first N not in use. On a refusal (too large,
// not a picture, the folder cannot be written) nothing is left and `error` says why.
inline constexpr std::size_t kPastedPictureBytes = 100u * 1024u * 1024u;
inline constexpr std::uint64_t kPastedPicturePixels = 8192ull * 8192ull; // what AV Gen decodes of a reference picture
[[nodiscard]] std::filesystem::path writePastedPicture(const platform::PasteboardPicture& picture,
                                                       const std::filesystem::path& folder, std::string& error);
// ADR-3088: an attached archive (assets::isArchiveFile). Copied into `<folder>/references/` as copyReference does, then
// unpacked from that copy into `references/<archive name>/` (`-2`, `-3`... when taken; never over anything). On a
// refusal (a zip bomb, zip-slip, too many files...) neither the copy nor a folder is left and the message says why.
struct UnpackedReference {
    std::filesystem::path archiveCopy;  // references/<name>.zip
    std::filesystem::path folder;       // references/<name>/
    std::vector<std::string> files;     // project-relative, "/" separators, in archive order
    std::size_t skipped = 0;            // links, devices and macOS metadata left out
    std::string told;                   // when set, what the orchestrator is told instead (a video: its length, size and rate)
};
[[nodiscard]] Result<UnpackedReference> unpackReference(const std::filesystem::path& source,
                                                        const std::filesystem::path& folder,
                                                        const assets::ArchiveLimits& limits = {},
                                                        const std::atomic<bool>* cancel = nullptr);
// What the orchestrator is told about one: "references/x.zip, unpacked into references/x/: <file>, <file>, ... and N more
// in references/x/" (the first 40 files).
[[nodiscard]] std::string archiveAttachmentText(const UnpackedReference& unpacked, const std::filesystem::path& folder);
// ADR-3296: an attached video, copied into references/ and looked at: `told` says how long it is, its size and its rate, or
// that this Mac cannot read it. A phone's take is gigabytes, so this runs off the main thread, as an archive's unpacking does.
[[nodiscard]] bool isVideoAttachment(const std::filesystem::path& file);
[[nodiscard]] Result<UnpackedReference> videoReference(const std::filesystem::path& source, const std::filesystem::path& folder);
// The text the orchestrator gets: the person's words, then one line naming the attached files by project-relative path.
[[nodiscard]] std::string withAttachments(std::string_view text, const std::vector<std::string>& relativePaths);

// ---- Steps -------------------------------------------------------------------------------------------------------

// The transcript behind Details > Steps: every activity except the bookkeeping (state changes, the start line).
[[nodiscard]] std::vector<ai::Activity> visibleSteps(const std::vector<ai::Activity>& activities);

// ADR-2420: the Steps filter. A step belongs to the agent whose connection made it (`Activity::agent`); an iteration with
// no delegation offers no filter. `role` is "" for All, "avgen" for the orchestrator, or a delegated role.
struct StepFilterChip {
    std::string role;  // "" = All
    std::string label; // "All", "Orchestrator", "Art"
    std::size_t count = 0;
};
[[nodiscard]] std::vector<StepFilterChip> stepFilterChips(const std::vector<ai::Activity>& steps);
[[nodiscard]] std::vector<ai::Activity> filterSteps(const std::vector<ai::Activity>& steps, std::string_view role);

// Where the journal stands, in one line under the thread ("" when it is being written normally).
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
    // the new project's journal and rebuilds the log from it. Then: journal records for new and finished tasks, and
    // the store's `agents` projection.
    void update(std::chrono::system_clock::time_point now);
    // Submits the person's messages to the plane as one request (their texts joined); writes its iteration record and
    // a `message` record per text at once. False when the plane refused (one task at a time) or there is no plane.
    bool submit(std::vector<std::string> messages, std::chrono::system_clock::time_point now);
    bool submit(std::string request, std::chrono::system_clock::time_point now) {
        return submit(std::vector<std::string>{std::move(request)}, now);
    }

    // What only the workspace knows, asked at the moment something is sent, also when `update` sends what was held.
    struct Host {
        std::function<BriefingFacts()> facts; // for the open notes' briefing; asked only when notes go
        std::function<bool()> typingNote;     // a note's words are being typed: what is held waits for them
        std::function<void()> notesSent;      // notes went with a message
        std::function<AssistantFacts()> assistant; // ADR-3400; unset: Claude, as it was
        std::function<void()> leaving;        // another project is about to be adopted; the journal is still the old one's
        std::function<std::string()> blocked; // ADR-3422: why the agents can't work here; what is held stays held
    };
    Host host;

    // Whatever sends, the notes open at that moment go with it: with the first message when several go one by one. Notes
    // stay open when it is refused.
    // ADR-3272: a message into the running iteration; messages held go first. With no words and notes still open the notes'
    // default request is sent. False when the iteration takes none now: nothing is lost, and the words are the caller's.
    bool deliver(std::string words);
    // Messages typed while an iteration runs that takes none (it is paused, a plan waits): kept, listed as "N waiting",
    // and delivered when it goes on, or sent as the next request when it ends (`flushWaiting`). A message delivered and not
    // read is here again. Cleared on a project switch.
    void queue(std::string text) { waiting_.push_back(std::move(text)); }
    [[nodiscard]] const std::vector<std::string>& waiting() const { return waiting_; }
    void clearWaiting() { waiting_.clear(); }
    // Starts the next iteration with the waiting messages, then `draft` when it is not empty, and the open notes (alone:
    // their default request). False when refused: the messages are still held.
    bool sendWithWaiting(std::string draft, std::chrono::system_clock::time_point now);

    // C1: the notes. The commands change the model and return the journal record; `record` appends it (to memory only
    // when the project has no writable folder, as `journalNote` says).
    [[nodiscard]] NotesModel& notes() { return notes_; }
    [[nodiscard]] const NotesModel& notes() const { return notes_; }
    void record(const std::optional<nlohmann::json>& noteRecord);
    void record(const std::vector<nlohmann::json>& noteRecords);
    // A new note from a gesture, on the newest iteration (empty when none yet). Returns its id ("" when refused).
    std::string addNote(const NoteDraft& draft, std::chrono::system_clock::time_point now);
    // What the open notes' briefing is made with: the host's facts, and the iterations' numbers.
    [[nodiscard]] BriefingFacts briefingFacts() const;
    // Iterations whose notes the iteration addressed and the person has not settled: (iteration id, its number, notes).
    struct Addressed {
        std::string iteration;
        int n = 0;
        std::vector<std::string> notes;
    };
    [[nodiscard]] std::vector<Addressed> addressed() const;

    [[nodiscard]] const IterationLog& log() const { return log_; }
    // How many times the store's agents were made again (a test counts them over unchanged frames).
    [[nodiscard]] std::uint64_t agentProjections() const { return projections_; }
    [[nodiscard]] const std::filesystem::path& journalFile() const { return journalFile_; }
    // ADR-3414: the open project's folder was renamed or moved: the journal and the conversation go on there.
    void projectMoved(const FolderMove& move);
    // Moves with every record written or to be written (review frames among them).
    [[nodiscard]] std::uint64_t journalWrites() const { return journalWrites_; }
    [[nodiscard]] JournalFacts journalFacts() const;
    [[nodiscard]] ComposerFacts composerFacts(bool hasText) const;
    // ADR-3400: Claude had this project last and the person has not said that it may go to Google now.
    [[nodiscard]] bool projectNeedsConsent() const;
    void consentProject();
    // Bumps on every project reset.
    [[nodiscard]] std::uint64_t resets() const { return resets_; }
    // C1: the project's review set and what it has rendered (read from the journal when the project is adopted).
    [[nodiscard]] ReviewPlanner& review() { return review_; }
    [[nodiscard]] const ReviewPlanner& review() const { return review_; }
    // Appends a record to this project's journal (the review set's); a project with no folder keeps nothing.
    void append(const nlohmann::json& record);

private:
    void adoptProject(std::set<std::string> foreign);
    void setBriefings(); // plane
    [[nodiscard]] const Iteration* runningHere() const; // the plane's running task, when it is this project's
    struct NotesToSend {
        std::vector<std::string> ids;
        std::string briefing; // empty without notes
    };
    [[nodiscard]] NotesToSend notesToSend() const;
    void notesWent(const NotesToSend& notes, const std::string& iteration, const std::string& message = {});
    bool deliverOne(std::string words); // with the open notes
    bool deliverWaiting();
    // C1: notes sent with an iteration that did not finish are open again; ones whose iteration is Done wait for the
    // person (`addressed`).
    void settleNotes();
    bool submitWith(std::vector<std::string> messages, std::string briefing,
                    std::chrono::system_clock::time_point now);
    void write(const std::vector<nlohmann::json>& records, const std::filesystem::path& file, bool writable);

    std::string runToken_;
    IterationLog log_;
    ReviewPlanner review_;
    std::vector<std::string> waiting_;
    NotesModel notes_;
    std::uint64_t journalWrites_ = 0;
    // What the per-frame work was last done for (ADR-3374): each is made again only when this moved.
    std::uint64_t returnedSeen_ = 0;
    std::array<std::uint64_t, 3> settledFor_{};
    std::array<std::uint64_t, 3> projectedFor_{};
    std::int64_t projectedSecond_ = 0;
    std::uint64_t projections_ = 0;
    std::uint64_t generation_ = 0;
    bool sawProject_ = false;
    std::uint64_t resets_ = 0;
    std::filesystem::path journalFile_;
    bool journalWritable_ = false;
    std::string journalError_;
    // Iterations of a project no longer open, still running: their outcome goes to their own journal.
    // U-4: the plane's decision sink runs on any thread; it queues here and `update` writes the journal on the main one.
    struct DecisionQueue {
        std::mutex mutex;
        std::vector<ai::DecisionRecord> closed;
    };
    void installDecisionSink();
    void drainDecisions(std::string_view at);
    std::shared_ptr<DecisionQueue> decisions_ = std::make_shared<DecisionQueue>();
    const ai::ControlPlane* sinkPlane_ = nullptr;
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
    std::string lastGemini_;            // ADR-3400: as those two, for Gemini's conversation
    std::uint64_t geminiGeneration_ = 0;
    [[nodiscard]] const Iteration* lastForClaude() const; // Claude's newest iteration, when Gemini has not worked since
    std::string consentedAfter_;        // the iteration of Claude's the person agreed after
    std::uint64_t sessionGeneration_ = 0;
};

} // namespace avgen::ui::workspace
