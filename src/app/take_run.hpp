#pragma once

// ADR-3337: what the engine is told about the frame of a take it is drawing. Set only by app::TakePlayer. While it is
// set the engine takes its live input, its MIDI and OSC and its clocks from the take, never from this machine.

#include "control/midi.hpp"
#include "control/osc.hpp"

#include <cstdint>
#include <vector>

namespace avgen::app {

struct TakeRun {
    std::int64_t nanos = 0;    // the take's time at this frame
    double position = 0.0;     // the transport position at this frame, from the take's transport lines
    std::vector<control::MidiMessage> midi; // this frame's, in the order they arrived
    std::vector<control::OscMessage> osc;
};

} // namespace avgen::app
