#pragma once

// The Create workspace's decision cards and show-hold card, without a window (ADR-2360, amended for C1; the engine's
// contract is ADR-2391; the A2 report, section 4, has the card designs).
//
// A Held task (U-4) is the project's, not the account's (Paused is the account's): the engine needs the person's choice
// (a decision), or an audience output is on (a show). This file maps what the control plane reports -- `task->hold()`,
// the open `Decision` -- to the words and buttons a card shows, and a closed decision to the compact row a reopened
// project's thread shows. It computes nothing: every option, label, prompt and default is the engine's, copied.
//
//   - a decision card shows the prompt and the options with the engine's labels; a destructive option is marked and
//     never the default; there is no timeout, so no countdown;
//   - a show-hold card says writes are held while the show runs; when the show ends it stays held, with Resume;
//   - both offer Stop: "Stop and keep", or "Stop and undo" (during a show: "the audience may see a stall").
//
// The journal's `decision` record (app/workspace_journal) is the closed decision; `journalDecisionFrom` builds it from the
// control plane's `DecisionRecord`, which the engine does not write itself.
//
// ImGui-free: tests/unit/test_create_decisions.cpp.

#include "ai/agent_task.hpp"
#include "app/workspace_journal.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::workspace {

enum class HeldKind : std::uint8_t {
    Decision,  // the engine asks the person
    Show,      // a show is running; writes are refused
    ShowEnded, // the show ended; the task waits for the person to resume it
};

struct HeldOption {
    std::string id;
    std::string label;
    bool destructive = false; // drawn as destructive; never the default
    bool dataLoss = false;    // destructive in a save/discard question: the person's own unsaved work goes (drawn red)
    bool isDefault = false;   // the engine's default (cancel / no): drawn first-focus, never destructive
};

struct HeldCard {
    HeldKind kind = HeldKind::Show;
    std::string title;      // "Waiting for you" | "Art agent asks" (ADR-2450) | "Held while the show runs" | "Show ended: Resume?"
    std::string agent;      // ADR-2450: a decision raised by a delegated agent's call: its role ("art", "engine"); "" for the orchestrator
    std::string prompt;     // the decision's own question, or what a show hold means
    std::string detail;     // what was held ("Held: parameter.set, parameter.set"), or the tool that asked
    std::string note;       // a caution that applies now ("A show is running: an answer is recorded but not applied")
    std::string decisionId; // the open decision's id ("" for a show hold)
    std::vector<HeldOption> options; // a decision's, in the engine's order
    bool canResume = false; // ShowEnded: Resume is offered
    std::string resumeLabel = "Resume";
    bool showRunning = false; // a show is on right now (the stop-undo warning applies)
    std::string stopKeepLabel = "Stop and keep";
    std::string stopUndoLabel; // "Stop and undo" or "Stop and undo (the audience may see a stall)"
    [[nodiscard]] bool hasDecision() const { return kind == HeldKind::Decision; }
};

// The card for a hold. A decision's wins when both hold. Nullopt for no hold.
[[nodiscard]] std::optional<HeldCard> heldCardFor(const std::optional<ai::TaskHold>& hold);
// The card for a task: its hold while it is Held and not finished.
[[nodiscard]] std::optional<HeldCard> heldCardFor(const ai::AgentTask& task);

// ADR-2450: "Art agent", "Engine agent" for a delegated role; "" for the orchestrator (or no role).
[[nodiscard]] std::string askingAgentName(std::string_view role);

// "Waiting for you", "Held while the show runs", "Show ended: Resume?": the status wording for each (the chip, the
// section marker).
[[nodiscard]] std::string heldChip(const std::optional<ai::TaskHold>& hold);

// ---- closed decisions ----------------------------------------------------------------------------------------------

// The control plane's closed decision, as the journal's record. `iteration` is the Create iteration id; `runToken`
// makes the id unique across runs (the engine's ids restart each run).
[[nodiscard]] app::JournalDecision journalDecisionFrom(const ai::DecisionRecord& record, const std::string& iteration,
                                                       const std::string& runToken, std::string at);

// The compact row a closed decision is: "Discard your unsaved changes? You chose Cancel." / "... Stopped before you
// answered." / "... You chose Discard, but it was not applied: a show is running."
[[nodiscard]] std::string closedDecisionText(const app::JournalDecision& decision);

} // namespace avgen::ui::workspace
