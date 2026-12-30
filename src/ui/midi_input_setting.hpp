#pragma once

// ADR-3419: which MIDI device is listened to is this machine's setting, kept when the person chooses one: in Show
// setup's input box, with "Listen to all inputs" in the MIDI panel, or in the Control tab's filter field.

#include "app/settings.hpp"
#include "ui/control_panel.hpp"

#include <functional>

namespace avgen::ui {

// `settings` must outlive the panel; `save` writes it.
void keepMidiInput(ControlPanel& panel, app::AppSettings& settings, std::function<void()> save);

} // namespace avgen::ui
