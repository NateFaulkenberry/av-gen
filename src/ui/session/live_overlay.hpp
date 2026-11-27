#pragma once

// The UI's live-show rules, in ONE table (ADR-2264; orchestrator decision O8, plan section 8 rule 7).
//
// Studio's own sessions are exempt from the engine's live policy (`api::Session::livePolicyRefusal` returns nothing for
// `ClientKind::Studio`), so while a show runs the UI gates its own controls itself, here and nowhere else. The rule is
// the engine's rule for other clients, driven by the same catalogue annotations, plus the imports:
//
//   - execution class `structural` or `job`          a rebuild stalls the live frame; a job competes for the GPU
//   - domain `project`, not read-only                 a project call replaces or rewrites the show's project
//   - by name: the seek and the clock step, imports   a seek moves the show's clock; an import changes what plays
//
// While `show.active`, each of these is gated Busy with the reason; reads and instant edits stay Enabled. The table
// is deleted, with no shim, when the engine publishes a per-tool live policy (E6) and puts the assistant under it (E5).

#include "ui/session/gates.hpp"
#include "ui/session/tool_id.hpp"

#include <array>
#include <optional>
#include <string_view>

namespace avgen::ui::session {

// The tools gated by name, with why. Everything else is decided by class and domain.
struct LiveRefusal {
    std::string_view tool;
    std::string_view why;
};
inline constexpr std::array<LiveRefusal, 5> kLiveRefusedByName = {{
    {"sequencer.set_playhead", "a seek moves the show's own clock"},
    {"transport.step", "a step moves the show's own clock"},
    {"asset.import_audio", "it replaces what the audience is hearing"},
    {"asset.import", "an import changes the show's project"},
    {"audio.import_stem", "it changes what the audience is hearing"},
}};

// The overlay's verdict for one tool: nullopt when the show does not gate it (or no show is running).
[[nodiscard]] std::optional<Gate> liveOverlay(const ToolId& tool, bool showActive);

// Whether the overlay would gate this tool during a show (the table's membership, for tests and the palette).
[[nodiscard]] bool gatedDuringShow(const ToolId& tool);

} // namespace avgen::ui::session
