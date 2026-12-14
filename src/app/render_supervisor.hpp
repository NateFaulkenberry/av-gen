#pragma once

// ADR-2701: a sequence render that goes on by itself after a GPU failure.
//
// A GPU hang (or watchdog abort) discards a command buffer; the renderer notices (ADR-2700) and the render ends with exit
// code 5 after the frames before the failed one are on disk. Inside that process the device is not to be trusted again (macOS
// ignores a process's later submissions after a second abort), and the temporal history is gone, so recovery is a new
// process that resumes at the first missing frame (`--resume`, ADR-2701), which reproduces the frames it would have drawn
// (a range starting mid-film replays its history, ADR-2239).
//
// `avgen --render <dir>` and `avgen --hybrid <dir>` to a png/exr sequence therefore run as two processes: this supervisor,
// which touches no GPU and takes no lock (the child does, or inherits the wrapper's), and the render itself. A child that
// exits 5 is started again with `--resume` after a pause, until it succeeds, fails another way, makes no progress three
// times running, or AVGEN_MAX_GPU_RESTARTS (default 30) is used up.

#include "app/render_settings.hpp"

#include <filesystem>
#include <optional>

namespace avgen::app {

// What the supervisor needs of the command line (application.hpp pulls in the GPU headers; this does not).
struct SupervisedRun {
    std::optional<std::filesystem::path> render;  // --render <out>
    std::optional<std::filesystem::path> hybrid;  // --hybrid <out>
    std::optional<std::filesystem::path> project; // --project
    std::optional<RenderOutput> output;           // --format
    bool queue = false;                           // --queue: not supervised
    bool noSupervise = false;                     // --no-supervise
    bool resume = false;                          // --resume already given
};

// The exit code when this process supervised the render; nullopt when it is not a supervised kind of run (not a sequence
// render, `--no-supervise`, or already the child), in which case the caller renders as before.
std::optional<int> superviseSequenceRender(const SupervisedRun& options, int argc, char** argv);

} // namespace avgen::app
