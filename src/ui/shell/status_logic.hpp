#pragma once

// What the project bar and the status bar say (ADR-2293; plan section 3, A4 section 4.4). Engine facts only: every
// string here is built from the store's slices, which come from `session.info` and the job tables. Nothing is coloured
// or worded by the UI's own inference: a playing transport is not called live, and a held job is not called failed.
// ImGui-free; the shell draws these.

#include "ui/studio/store.hpp"

#include <optional>
#include <string>

namespace avgen::ui::shell {

// "Tide Garden" from ".../Tide Garden/tide-garden.json"'s stem; "No project" when none; "Scratch" for unsaved work.
[[nodiscard]] std::string projectTitle(const studio::SessionSlice& s, bool scratch);
// "Unsaved · rev 41", "Saved · rev 41", "Scratch: not saved", "No project".
[[nodiscard]] std::string saveStateText(const studio::SessionSlice& s, bool scratch);
// "SHOW · output, share" while a show runs; empty otherwise.
[[nodiscard]] std::string showChipText(const studio::ShowSlice& show);
// "GPU lock: held by this Studio" / "GPU lock: waiting for gv3-test (pid 4121)"; empty when no show holds or wants it.
[[nodiscard]] std::string gpuLockText(const studio::ShowSlice& show);
// "Jobs 2 · rendering 34%", "Jobs 1 · held: show active"; empty when nothing is unfinished.
[[nodiscard]] std::string jobsText(const studio::JobsSlice& jobs);
// "Agent: brighter fog" while a task runs; empty otherwise.
[[nodiscard]] std::string agentText(const studio::AgentsSlice& agents);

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
