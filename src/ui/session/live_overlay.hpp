#pragma once

// The UI's live-show rules, in ONE table (ADR-2264, ADR-2406; orchestrator decision O8, plan section 8 rule 7).
//
// Studio's own sessions are exempt from the engine's live policy (`api::Session::livePolicyRefusal` returns nothing for
// `ClientKind::Studio`), so while a show runs the UI gates its own controls itself, here and nowhere else. Every tool
// has one of three tiers (the plan's Phase E live-safety tiers), decided by the catalogue's annotations and the rows
// below:
//
//   Safe     never stalls a frame: reads, play and pause, closing an open gesture, cancelling a job
//   Paused   changes the picture, and costs a whole-document snapshot at the start of every gesture until the engine's
//            values-only transaction (E40) lands: `parameter.set`, `environment.set`, `camera.set`, a node's transform,
//            additive rebinds, `transaction.begin`. Allowed during a show again once E40 measures under 2 ms
//   Never    structural, job, project-lifecycle, seek, import, and the reads that serialise the whole document
//
// While `show.active`, Paused and Never are gated Busy with the reason ("Waits for the show to stop"); a refused call
// is never queued. The table is deleted, with no shim, when the engine publishes a per-tool live policy (E6) and puts
// the assistant under it (E5).

#include "ui/session/gates.hpp"
#include "ui/session/tool_id.hpp"

#include <array>
#include <optional>
#include <string_view>

namespace avgen::ui::session {

enum class LiveTier : std::uint8_t { Safe, Paused, Never };
[[nodiscard]] constexpr const char* liveTierName(LiveTier t) {
    switch (t) {
    case LiveTier::Safe: return "safe";
    case LiveTier::Paused: return "paused";
    case LiveTier::Never: return "never";
    }
    return "safe";
}

// The tiers decided by name, with why. Everything else is decided by class and domain (`liveTier`).
struct LiveTierRow {
    std::string_view tool;
    LiveTier tier;
    std::string_view why;
};
inline constexpr std::array<LiveTierRow, 13> kLiveTierByName = {{
    {"sequencer.set_playhead", LiveTier::Never, "a seek moves the show's own clock"},
    {"transport.step", LiveTier::Never, "a step moves the show's own clock"},
    {"sequencer.move_key", LiveTier::Never, "a key edit rewrites the timeline the show is playing"},
    {"sequencer.delete_key", LiveTier::Never, "a key edit rewrites the timeline the show is playing"},
    {"asset.import_audio", LiveTier::Never, "it replaces what the audience is hearing"},
    {"asset.import", LiveTier::Never, "an import changes the show's project"},
    {"audio.import_stem", LiveTier::Never, "it changes what the audience is hearing"},
    {"audio.remove_stem", LiveTier::Never, "it changes what the audience is hearing"},
    {"performance.set_live_quality", LiveTier::Never, "it changes the show's quality ladder"},
    {"document.get", LiveTier::Never, "it serialises the whole document"},
    {"project.diff_saved", LiveTier::Never, "it serialises the whole document"},
    {"project.create_snapshot", LiveTier::Never, "it serialises the whole document"},
    {"transaction.begin", LiveTier::Paused, "opening a gesture snapshots the whole document"},
}};

// The tier of one tool. Order: the by-name rows; reads are Safe; a job, a structural edit or a non-read project call
// is Never; an instant or rebind edit of the project is Paused; everything else is Safe.
[[nodiscard]] LiveTier liveTier(const ToolId& tool);
// Why the tool is not Safe (empty when it is).
[[nodiscard]] std::string_view liveTierWhy(const ToolId& tool);

// The overlay's verdict for one tool: nullopt when the show does not gate it (or no show is running).
[[nodiscard]] std::optional<Gate> liveOverlay(const ToolId& tool, bool showActive);

// Whether the overlay would gate this tool during a show (the tier is not Safe), for tests and the palette.
[[nodiscard]] bool gatedDuringShow(const ToolId& tool);

} // namespace avgen::ui::session
