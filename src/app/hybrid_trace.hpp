#pragma once

// The hybrid renderer's per-frame trace (ADR-2256, ADR-2341): one object per job, shared by `avgen --hybrid` and the
// API's `renderer: "hybrid"` jobs, so the two cannot trace a frame differently.
//
// For a frame, it builds a path-tracer snapshot of the job's engine as the frame left it (the raster's own surfaces
// -- blend, water, grid, refraction -- passed through, ADR-2252), traces it as a holdout trace, denoises it when asked
// (ADR-2259) and makes the traced frame the raster composites around (ADR-2254). One PathTracer for the job: its BVH
// is kept and only what moved is rebuilt (ADR-583).
//
// Two ways to run it:
//   - `trace` traces on the calling thread (the CLI, which settles the GPU and lets the machine lock go around it);
//   - `frameHook` is a RenderJob frame hook that traces on the object's own thread and answers Pending until the
//     frame is ready (the API host, whose thread must keep answering calls -- job.status, job.cancel -- while a
//     frame traces for minutes). Between the hook's first call for a frame and its Ready answer the job's engine is
//     not touched by anybody but the trace: RenderJob holds the frame (FrameHookStatus).

#include "app/render_job.hpp"
#include "core/error.hpp"
#include "pathtrace/path_tracer.hpp"
#include "pathtrace/snapshot.hpp"
#include "rendering/traced_frame.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace avgen::app {

struct HybridTraceProgress {
    bool tracing = false;           // a frame's trace is running on the object's thread
    std::string stage;              // TraceJob's stage names: building scene, building acceleration, rendering, denoising
    std::uint64_t framesTraced = 0; // frames whose traced frame has been handed to the raster
    std::uint32_t samplesDone = 0;  // of the frame being traced
    std::uint32_t samplesTotal = 0;
    double traceSeconds = 0.0;      // wall time tracing (snapshot, BVH, samples, denoise), summed over the frames
    double denoiseSeconds = 0.0;    // of which denoising
    std::uint64_t interruptions = 0; // traces stopped by a show and redone
};

// The trace a hybrid frame takes: `settings` (the project's "pathtrace" block with the request's on top) at the job's
// size, as a holdout trace with feature capture (ADR-2254), validated.
[[nodiscard]] Result<pathtrace::TraceSettings> hybridTraceSettings(const PathTraceSettings& settings,
                                                                   std::uint32_t width, std::uint32_t height);

class HybridFrameTracer {
public:
    // `trace` must already be a holdout trace with feature capture (the caller validates it).
    HybridFrameTracer(pathtrace::TraceSettings trace, bool denoise);
    ~HybridFrameTracer(); // cancels a running trace and joins its thread
    HybridFrameTracer(const HybridFrameTracer&) = delete;
    HybridFrameTracer& operator=(const HybridFrameTracer&) = delete;

    // On the calling thread: the traced frame of `engine`'s scene at `seconds`.
    [[nodiscard]] Result<std::shared_ptr<const rendering::TracedFrame>> trace(const Engine& engine, double seconds);

    // A RenderJob frame hook (async). `job` is settled (RenderJob::settleGpu) before the trace starts, so the job has
    // no GPU work running while it traces.
    [[nodiscard]] Result<FrameHookStatus> frameHook(RenderJob& job, Engine& engine, const FrameTime& time,
                                                    rendering::SceneRenderer& renderer);

    // Any thread. A running trace stops between sample batches; the hook then fails the frame as cancelled.
    void cancel();
    // Any thread (a show started, ADR-2167). A running trace stops between sample batches, by the check `cancel` uses,
    // and its work is dropped; the hook's next call for the frame traces it again from the start. A no-op when no
    // trace runs.
    void interrupt();
    [[nodiscard]] HybridTraceProgress progress() const; // any thread
    [[nodiscard]] bool busy() const { return busy_.load(std::memory_order_acquire); }
    // The capability report of the first frame traced: what the trace drew, approximated, dropped or left to the
    // raster (render.coverage's rows, for this job). Empty before a frame has been traced.
    [[nodiscard]] std::optional<pathtrace::CapabilityReport> firstReport() const;
    // ADR-3345: every surface traced so far, over all the frames, that a surface shader draws in the raster and the trace
    // drew with the model's own material.
    [[nodiscard]] std::vector<std::string> drawnPlain() const;
    [[nodiscard]] const pathtrace::TraceSettings& settings() const { return trace_; }
    [[nodiscard]] bool denoise() const { return denoise_; }

private:
    void setStage(std::string stage);
    void join();

    pathtrace::TraceSettings trace_;
    bool denoise_ = false;
    pathtrace::PathTracer tracer_;
    pathtrace::SnapshotOptions snapshotOptions_;
    std::atomic<bool> cancel_{false};
    std::atomic<bool> interrupt_{false};
    std::uint64_t interruptions_ = 0; // traces dropped by interrupt (hook thread)
    std::atomic<bool> busy_{false};
    std::atomic<std::uint32_t> samplesDone_{0};
    std::thread worker_;
    // The worker's answer, read by the hook once `busy_` is false.
    std::optional<Result<std::shared_ptr<const rendering::TracedFrame>>> answer_;
    mutable std::mutex mutex_; // stage_, report_, the counters below
    std::string stage_;
    std::optional<pathtrace::CapabilityReport> report_;
    std::vector<std::string> drawnPlain_;
    std::uint64_t framesTraced_ = 0;
    double traceSeconds_ = 0.0;
    double denoiseSeconds_ = 0.0;
};

} // namespace avgen::app
