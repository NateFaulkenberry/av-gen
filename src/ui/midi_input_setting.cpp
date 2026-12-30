#include "ui/midi_input_setting.hpp"

#include <string>
#include <utility>

namespace avgen::ui {

void keepMidiInput(ControlPanel& panel, app::AppSettings& settings, std::function<void()> save) {
    // The panel has already put the filter into the hub's map and reopened MIDI; this remembers it.
    panel.onLiveMidiInput = [&settings, save = std::move(save)](const std::string& filter) {
        settings.live.midiInput = filter.empty() ? "*" : filter;
        save();
    };
    panel.midi.onInputChanged = panel.onLiveMidiInput;
}

} // namespace avgen::ui
