#include "control/midi_source_choice.hpp"

#include "control/midi_backend.hpp"

#include <algorithm>

namespace avgen::control {

MidiSourceChoice chooseMidiSources(const std::string& chosen, const std::vector<std::string>& connected, bool strict) {
    if (detail::midiFilterIsWildcard(chosen)) {
        return {};
    }
    const bool there = std::any_of(connected.begin(), connected.end(),
                                   [&](const std::string& name) { return detail::midiFilterMatches(chosen, name); });
    if (there || strict) {
        return {chosen, false};
    }
    return {"*", true};
}

MidiInputBox midiInputBox(const std::string& chosen, const std::vector<std::string>& devices) {
    MidiInputBox box;
    box.items.push_back({"All MIDI inputs", "*"});
    const bool all = detail::midiFilterIsWildcard(chosen);
    for (const std::string& name : devices) {
        if (!all && box.current == 0 && name == chosen) {
            box.current = static_cast<int>(box.items.size());
        }
        box.items.push_back({name, name});
    }
    if (!all && box.current == 0) {
        box.chosenAbsent = chooseMidiSources(chosen, devices).chosenAbsent;
        box.current = static_cast<int>(box.items.size());
        box.items.push_back(
            {box.chosenAbsent ? chosen + " (not connected)" : "Inputs matching \"" + chosen + "\"", chosen});
    }
    return box;
}

std::string midiAbsentNotice(const std::string& chosen) {
    return "\"" + chosen + "\" is not connected, so AV Gen is listening to all MIDI inputs until it is back.";
}

} // namespace avgen::control
