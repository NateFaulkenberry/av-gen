#pragma once

// ADR-3419: what to listen to, and what the input box shows, when the chosen MIDI device may be switched off.
// Pure: the caller supplies the names of the devices that are there.

#include <string>
#include <vector>

namespace avgen::control {

struct MidiSourceChoice {
    std::string listenTo = "*"; // the filter to open with
    bool chosenAbsent = false;  // the chosen name matches no connected source, so every source is listened to
};

// `chosen` is "*" (or empty) for every source, else a name substring. `strict` (the --midi filter) never falls back.
[[nodiscard]] MidiSourceChoice chooseMidiSources(const std::string& chosen, const std::vector<std::string>& connected,
                                                 bool strict = false);

struct MidiInputBoxItem {
    std::string label;
    std::string filter; // what choosing it sets
};

struct MidiInputBox {
    std::vector<MidiInputBoxItem> items; // "All MIDI inputs", each device, then the choice if it is neither
    int current = 0;                     // always the item for `chosen`
    bool chosenAbsent = false;
};

[[nodiscard]] MidiInputBox midiInputBox(const std::string& chosen, const std::vector<std::string>& devices);

// The panel's one line while the chosen device is away.
[[nodiscard]] std::string midiAbsentNotice(const std::string& chosen);

} // namespace avgen::control
