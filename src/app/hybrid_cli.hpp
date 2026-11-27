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
// The machine's GPU lock (tools/gpu-lock.sh's protocol, api::GpuLock) is held only while the GPU works: the device,
// the pipelines and the warm-up, then each frame's raster. Before each trace the job's GPU work is settled and the
// lock released; the minutes of tracing hold nothing. Run under tools/gpu-lock.sh the lock is the wrapper's, and is
// held throughout.
//
// Runs before the Application, like --pathtrace: no window, one project load.

#include <filesystem>

namespace avgen::app {

struct AppOptions;

// Exit codes: 0 written; 2 no project, an unreadable project or an invalid request; 4 the render failed; 3 the GPU
// lock was not acquired within AVGEN_GPU_LOCK_TIMEOUT seconds.
int runHybridCommand(const AppOptions& options, const std::filesystem::path& executable);

} // namespace avgen::app
