#pragma once

// The Show setup page's decisions (ADR-2426; plan Phase F, piece F-8). ImGui-free.
//
// Show setup is the development side of a show: the devices, the outputs and shares, the projection, the live quality,
// the set list, and the way into Perform. It is a page, not a mode: reached from the Perform button's menu and the
// palette, never from inside a show (Perform is left only on purpose, ADR-2416).
//
// Its controls are tier X (plan section "Live-safety tiers"): not during a show. Two things stay reachable while a show
// runs, because they are the way out of one the page itself started: closing an output or a share, and stopping the
// projection. Opening either STARTS a show (`session.info.show` reads "SHOW · output"); the buttons that do it say so in
// their tooltips.

#include <cstddef>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

enum class SetupSection : unsigned char { Devices, Outputs, Projection, Quality, SetList };

struct SetupFacts {
    bool projectOpen = false;
    bool liveEditor = true;           // the live engine: devices and live quality exist only there
    bool showActive = false;          // session.info.show.active, read verbatim
    bool performanceMode = false;
    std::vector<std::string> showReasons; // "output", "projection", "performance"
    std::size_t outputsOpen = 0;
    bool shareOpen = false;
    bool projectionRunning = false;
    std::size_t setListEntries = 0;
    std::size_t setListMissing = 0;
};

// Whether a section's controls take input.
//   Devices, Quality, SetList: not during a show (tier X).
//   Outputs, Projection: always, because they are how an output-made show ends.
[[nodiscard]] bool sectionEditable(SetupSection section, const SetupFacts& facts);

// The line under the page's bar: why cards are locked. "" when none is.
[[nodiscard]] std::string pageNote(const SetupFacts& facts);

// What starting the projection, opening an output or sharing the picture does.
inline constexpr const char* kStartsShow = "This starts a show. Renders and the assistant's work wait until it ends.";
inline constexpr const char* kShowRunningNote =
    "A show is running. Sound, MIDI, live quality and the set list can be changed once it stops.";

// Go live, in the page's bar.
struct GoLiveRow {
    bool enabled = false;
    std::string reason;   // why not, when disabled
    std::string summary;  // what the show will have: the set list's size
};
[[nodiscard]] GoLiveRow goLiveRow(const SetupFacts& facts);

[[nodiscard]] std::string setListSummary(const SetupFacts& facts);

} // namespace avgen::ui::workspace
