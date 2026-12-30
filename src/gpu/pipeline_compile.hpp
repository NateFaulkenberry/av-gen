#pragma once

// ADR-1562: pipelines compile on Dawn's workers, and the thread that waits for them stays responsive.
//
// A pipeline's creation is where Metal compiles its shaders. Cold, that is seconds per pipeline (minutes, before
// ADR-1561), and the editor creates about 130 of them at startup. Two things follow:
//   * Every pipeline, including the ones created through the synchronous `gpu::createRenderPipeline` and
//     `gpu::createComputePipeline`, is compiled with Dawn's async creation, and the waiting thread calls the wait hook
//     about every 30 ms. The editor's hook pumps the window and draws a "Compiling shaders" screen, so a cold launch
//     is a progress screen, not a blank window the system marks as not responding. What the caller gets back is the
//     same pipeline it always got; a creation that fails is retried synchronously, so its error object and its error
//     scope are what they were.
//   * The heavy pipelines are *started* (`startRenderPipeline`, `startComputePipeline`): their compiles run in
//     parallel while the rest of initialisation goes on, and `finishPipelines` waits for every one started. A
//     renderer that starts a pipeline must not use it before `finishPipelines` returns.
//
// The waiting thread does nothing else: offline renders and tests block exactly where they blocked before, and the
// pipelines they get are identical.

#include "core/error.hpp"

#include <webgpu/webgpu_cpp.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace avgen::gpu {

struct PipelineCompileProgress {
    std::uint64_t started = 0; // pipeline creations begun since the process started
    std::uint64_t landed = 0;  // of those, finished (successfully or not)
    std::string waitingFor;    // the label of a pipeline being waited on, when known
};
[[nodiscard]] PipelineCompileProgress pipelineCompileProgress();

// The labels of render pipelines in the order their compiles began (synchronous ones, background ones and a
// compiled-materials variant's), for the first 4096 since the last clear. A test reads it to check the order a frame
// starts them in: a synchronous compile queued behind background ones waits for all of them.
void notePipelineStart(const std::string& label);
[[nodiscard]] std::vector<std::string> pipelineStartLog();
void clearPipelineStartLog();

// Diagnosis (AVGEN_PIPELINE_TIMING=1): each creation or wait is logged with the phase its caller named, how long it took
// and whether it ran on the calling thread. `setPipelinePhase` takes a string literal.
[[nodiscard]] bool pipelineTimingEnabled();
void setPipelinePhase(const char* phase);
void notePipelineWait(const char* kind, const std::string& what, double ms);

// Called, on the thread that installed it only, about every 30 ms while that thread waits for a pipeline. Not called
// re-entrantly. An empty function removes it.
void setPipelineWaitHook(std::function<void(const PipelineCompileProgress&)> hook);
// The hook installed now (empty when none), so a caller that installs its own for a while can put it back.
[[nodiscard]] std::function<void(const PipelineCompileProgress&)> pipelineWaitHook();

// While one is alive (on the creating thread), start*Pipeline begins compiles on Dawn's workers; with none, it creates
// synchronously, so a renderer initialised on its own (a test, a tool) behaves exactly as before. The destructor waits
// for anything still in flight, so an early return cannot leave a callback pointing at a dead member.
class PipelineBatch {
public:
    explicit PipelineBatch(const wgpu::Device& device);
    ~PipelineBatch();
    PipelineBatch(const PipelineBatch&) = delete;
    PipelineBatch& operator=(const PipelineBatch&) = delete;
    // Waits for every started pipeline; fails, naming them, if any failed.
    [[nodiscard]] Result<void> finish();

private:
    wgpu::Device device_;
};

// Begin a compile; `*out` is set when it lands (null if it failed: finishPipelines reports it). `out` must stay valid
// until finishPipelines returns.
void startRenderPipeline(const wgpu::Device& device, const wgpu::RenderPipelineDescriptor* desc,
                         wgpu::RenderPipeline* out);
void startComputePipeline(const wgpu::Device& device, const wgpu::ComputePipelineDescriptor* desc,
                          wgpu::ComputePipeline* out);
[[nodiscard]] std::size_t pipelinesInFlight();

// The capture-freeze fix: a compiled-materials variant (ADR-1812) belongs to its renderer, and an offline render job's
// renderer -- with its variants -- is gone when the job ends, so the next capture of the same project compiled the same
// pipelines again on Dawn's workers while the frame loop waited for them (100-300 ms a capture under load). Dawn hands
// back a live pipeline for an identical descriptor at once, so the newest variants' pipelines are kept alive here (at
// most `kRetainedPipelines`, the oldest let go first). Nothing reads them: Dawn's own content cache decides what is
// identical, so a pipeline is only ever reused for exactly the descriptor it was made from. Thread-safe. A pipeline kept
// again moves to the newest end (the cap counts distinct pipelines); at the cap the one least recently kept goes first.
inline constexpr std::size_t kRetainedPipelines = 128;
void retainPipeline(const wgpu::Device& device, const wgpu::RenderPipeline& pipeline);
[[nodiscard]] std::size_t retainedPipelines();
// Lets go of the device's (gpu::Context's destructor: a retained pipeline must not keep its device alive).
void releaseRetainedPipelines(const wgpu::Device& device);

// ADR-1805: a pipeline compiled in the background with no one waiting for it. The live editor's renderers use it for
// a pipeline first needed mid-performance (the refraction pipelines took 17 s to compile cold, on the main thread,
// when a set first switched to a scene with glass): the surface draws its defined fallback until `done`. The callback
// runs inside the frame loop's ProcessEvents, on the main thread; the shared state outlives a renderer that is gone.
struct BackgroundPipeline {
    wgpu::RenderPipeline pipeline;
    bool done = false;
    bool failed = false;
    std::string error;
};
void startBackgroundRenderPipeline(const wgpu::Device& device, const wgpu::RenderPipelineDescriptor* desc,
                                   std::shared_ptr<BackgroundPipeline> into);

// The synchronous creations' implementation (resource_stats.cpp's wrappers count, then call these).
[[nodiscard]] wgpu::RenderPipeline compileRenderPipeline(const wgpu::Device& device,
                                                         const wgpu::RenderPipelineDescriptor* desc);
[[nodiscard]] wgpu::ComputePipeline compileComputePipeline(const wgpu::Device& device,
                                                           const wgpu::ComputePipelineDescriptor* desc);

// A renderer's pipelines compiled ahead of the renderer that will draw with them. While a `PipelinePrimeScope` is alive,
// start*Pipeline begins each compile on Dawn's workers and writes nothing to `out`: nothing points into the caller, so
// whoever asked can be thrown away at once (a cancelled render) while the compiles go on. Each pipeline that lands is
// kept for the device's life, so a later renderer asking for the same one has it at once. Main thread only.
struct PipelinePrime {
    int outstanding = 0;
    std::vector<std::string> failures; // "'label': the compiler's message"
};
class PipelinePrimeScope {
public:
    explicit PipelinePrimeScope(std::shared_ptr<PipelinePrime> prime);
    ~PipelinePrimeScope();
    PipelinePrimeScope(const PipelinePrimeScope&) = delete;
    PipelinePrimeScope& operator=(const PipelinePrimeScope&) = delete;

private:
    std::shared_ptr<PipelinePrime> previous_;
};
// Lands what has finished, without waiting; true while any of `prime`'s compiles is still out.
[[nodiscard]] bool primeCompiling(const wgpu::Device& device, const PipelinePrime& prime);
// How many compiles any prime has started in this process.
[[nodiscard]] std::size_t primesStarted();

// For AVGEN_PIPELINE_TIMING (ADR-1560).
void notePipelineTime(const char* kind, const std::string& label, double ms);

} // namespace avgen::gpu
