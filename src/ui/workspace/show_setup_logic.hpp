#pragma once

// The Show setup page's decisions (ADR-2426; plan Phase F, piece F-8). ImGui-free.
//
// Show setup is the development side of a show: the devices, the outputs and shares, the projection, the live quality,
// the set list, and the way into Perform. It is a page, not a mode: reached from the Perform button's menu and the
// palette, never from inside a show (Perform is left only on purpose, ADR-2416).
//
// Its controls are tier X (plan section "Live-safety tiers"): not during a show. Two things stay reachable while a show
// runs, because they are the way out of one the page itself started: closing an output or a share, and stopping the
// projection. Opening either STARTS a show (`session.info.show` reads "SHOW · output"), and the page says so before the
// button is pressed, not after.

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
    std::size_t setListCold = 0;
    std::size_t setListMissing = 0;
};

struct SectionState {
    bool editable = true; // its controls take input
    std::string note;     // one line under the heading; "" when there is nothing to say
};

// Which sections are editable, and the note each carries.
//   Devices, Quality, SetList: not during a show (tier X).
//   Outputs, Projection: always, because they are how an output-made show ends; the note says what opening one does.
[[nodiscard]] SectionState sectionState(SetupSection section, const SetupFacts& facts);

// The Outputs section's banner line: what opening an output or a share does, or what is keeping the show up.
[[nodiscard]] std::string showStartsNote(const SetupFacts& facts);

inline constexpr const char* kShowRunningNote =
    "A show is running. Devices, quality and the set list can be changed once it stops.";

// The Go-live row at the foot of the page.
struct GoLiveRow {
    bool enabled = false;
    std::string reason;   // why not, when disabled
    std::string summary;  // what the show will have: set list size, cold and missing entries
};
[[nodiscard]] GoLiveRow goLiveRow(const SetupFacts& facts);

[[nodiscard]] std::string setListSummary(const SetupFacts& facts);

} // namespace avgen::ui::workspace
