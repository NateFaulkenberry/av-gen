#pragma once

// `avgen --project <file.json> --hybrid <out> [--range a:b | --pt-seconds t] [--pt-* ...] [--size WxH] [--format ...]`
// (ADR-2256): the hybrid renderer, traced-opaque mode.
//
// One offline engine is walked through the range by an ordinary `app::RenderJob`. For each frame, after the engine
// has been updated to its FrameTime, the job's frame hook builds a path-tracer snapshot of THAT scene (the raster's
// own surfaces -- blend, water, grid, refraction -- passed through, ADR-2252), traces it on the CPU, and hands the
// traced frame to the job's renderer (ADR-2254), which then draws everything else around it and writes the frame
// through the existing writers (PNG, EXR, video). So the trace and the raster see one instant of one scene.
//
// The machine's GPU lock (tools/gpu-lock.sh's protocol, api::GpuLock) is held for the whole run, the CPU traces
// included (ADR-2342, as an API hybrid job holds it, ADR-2341). Run under tools/gpu-lock.sh the lock is the wrapper's.
//
// Runs before the Application, like --pathtrace: no window, one project load.

#include "app/render_settings.hpp"

#include <filesystem>

namespace avgen::app {

struct AppOptions;

// ADR-2881: the render settings a --hybrid run uses: the project's render block with the command line on top, the
// camera included (as --render puts it, ADR-2231). `traceSeconds` is the project's trace block's time, used when neither
// --range nor --pt-seconds is given.
[[nodiscard]] RenderSettings hybridRenderSettings(const AppOptions& options, RenderSettings settings,
                                                  double traceSeconds);

// Exit codes: 0 written; 2 no project, an unreadable project or an invalid request; 4 the render failed; 5 the render
// failed because the GPU did not run its commands (ADR-2701: `--resume` goes on from the first missing frame); 3 the GPU
// lock was not acquired within AVGEN_GPU_LOCK_TIMEOUT seconds.
int runHybridCommand(const AppOptions& options, const std::filesystem::path& executable);

} // namespace avgen::app
