#pragma once

// What the project bar and the status bar say (ADR-2293; plan section 3, A4 section 4.4). Engine facts only: every
// string here is built from the store's slices, which come from `session.info` and the job tables. Nothing is coloured
// or worded by the UI's own inference: a playing transport is not called live, and a held job is not called failed.
// ImGui-free; the shell draws these.

#include "ui/shell/workspaces.hpp"
#include "ui/studio/store.hpp"

#include <cstddef>
#include <optional>
#include <string>

namespace avgen::ui::shell {

// "Tide Garden" from ".../Tide Garden/tide-garden.json"'s stem; "No project" when none; "Scratch" for unsaved work.
[[nodiscard]] std::string projectTitle(const studio::SessionSlice& s, bool scratch);
// "Unsaved changes", "Saved", "Scratch: not saved", "No project".
[[nodiscard]] std::string saveStateText(const studio::SessionSlice& s, bool scratch);
// "Loading effects: 5 left" while the effects of a project from someone else are tried one by one (ADR-3500).
[[nodiscard]] std::string loadingEffectsText(std::size_t left);
// "SHOW · output, share" while a show runs; empty otherwise.
[[nodiscard]] std::string showChipText(const studio::ShowSlice& show);
// "Waiting for the GPU: another render is using it" while another process holds the lock this Studio wants (no agent
// name, no pid); empty when this Studio holds it, and when no show holds or wants it.
[[nodiscard]] std::string gpuLockText(const studio::ShowSlice& show);
// "Jobs 2 · rendering 34%", "Jobs 1 · held: show active"; empty when nothing is unfinished.
[[nodiscard]] std::string jobsText(const studio::JobsSlice& jobs);
// The agent item (C1; the owner's "Working / Paused / Held"), from the task's phase: "Claude working: <step>" (the
// step it is on, else the request), "Claude paused", "Claude held: <request>", "Claude: needs your decision". Empty
// when no task is unfinished. Compact: a long step or request is cut at 36 characters. A phase this build does not
// name is shown as Held, never as working.
[[nodiscard]] std::string agentText(const studio::AgentsSlice& agents);
// Its tooltip: the request in full, what it is doing, and what the lock means for editing.
[[nodiscard]] std::string agentTip(const studio::AgentsSlice& agents);
// The jobs item's tooltip: up to `maxLines` unfinished jobs, one line each ("Assistant: render 34%", "You: queued"),
// and "+N more". Empty when nothing is unfinished.
[[nodiscard]] std::string jobsTip(const studio::JobsSlice& jobs, std::size_t maxLines = 5);

// Where a click on a status item goes. The agent item opens Create; a job opens where its output is: the assistant's
// jobs in Create (its results come from `output.list`), the others in the Render workspace (ADR-2398). `panel` is empty when the workspace is the whole answer.
struct StatusTarget {
    WorkspaceId workspace = WorkspaceId::Create;
    std::string panel;
};
[[nodiscard]] StatusTarget agentTarget();
[[nodiscard]] StatusTarget jobTarget(const session::JobEntry& job);

// The project's asset state (the owner's 2026-11-27 direction: projects carry their own assets). The engine does not
// report it yet (programme 115's asset-root contract: `assetRoot`, `unresolved[]`); until it does, both are unknown and
// the chip is not drawn. Never computed by the UI.
struct AssetRootFacts {
    std::optional<int> external;   // files referenced from outside the project
    std::optional<int> unresolved; // files that do not resolve
};
// "3 missing" (degraded) or "2 external"; empty when unknown or nothing to say.
[[nodiscard]] std::string assetChipText(const AssetRootFacts& facts);

} // namespace avgen::ui::shell
