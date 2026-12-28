#pragma once

#include <string>

namespace avgen::app {

// A Save that is written off the frame (Engine::beginSave): finished once Engine::finishSave has seen it through.
struct SaveTicket {
    bool finished = false;
    std::string error; // empty once finished: saved
};

} // namespace avgen::app
