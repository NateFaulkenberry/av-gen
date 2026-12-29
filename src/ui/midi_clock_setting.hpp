#pragma once

// ADR-3359: whose MIDI clock is followed is this machine's setting: applied to the hub now, and kept with the other
// settings when the person chooses another in the MIDI panel.

#include "app/engine.hpp"
#include "app/settings.hpp"
#include "ui/midi_panel.hpp"

#include <functional>

namespace avgen::ui {

// `settings` must outlive the panel; `save` writes it.
void keepClockDevice(app::Engine& engine, MidiPanel& panel, app::AppSettings& settings, std::function<void()> save);

} // namespace avgen::ui
