#include "ui/midi_clock_setting.hpp"

#include "app/control_hub.hpp"

#include <utility>

namespace avgen::ui {

void keepClockDevice(app::Engine& engine, MidiPanel& panel, app::AppSettings& settings, std::function<void()> save) {
    engine.control().setClockDevice(settings.live.midiClockDevice);
    panel.onClockDeviceChanged = [&settings, save = std::move(save)](const std::string& id) {
        settings.live.midiClockDevice = id;
        save();
    };
}

} // namespace avgen::ui
