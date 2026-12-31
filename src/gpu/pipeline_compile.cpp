#include "gpu/pipeline_compile.hpp"

#include "core/log.hpp"
#include "gpu/resource_stats.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace avgen::gpu {

namespace {

std::atomic<std::uint64_t> gStarted{0};
std::atomic<std::uint64_t> gLanded{0};
int gBatchDepth = 0; // PipelineBatch scopes alive; main-thread only, like the started set

struct HookState {
    std::function<void(const PipelineCompileProgress&)> hook;
    std::thread::id thread;
    bool inside = false;
    std::string waitingFor;
};
HookState& hookState() {
    static HookState state;
    return state;
}

std::string labelOf(wgpu::StringView label) {
    if (label.data == nullptr) {
        return "(unlabelled)";
    }
    return std::string(label.data, label.length == WGPU_STRLEN ? std::strlen(label.data) : label.length);
}

bool timingAll() {
    static const bool on = [] {
        const char* v = std::getenv("AVGEN_PIPELINE_TIMING");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();
    return on;
}

double msSince(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// Calls the hook if this is its thread and it is not already running.
void tick() {
    HookState& s = hookState();
    if (!s.hook || s.inside || std::this_thread::get_id() != s.thread) {
        return;
    }
    s.inside = true;
    s.hook(pipelineCompileProgress());
    s.inside = false;
}

// AVGEN_SYNC_PIPELINES=1: every creation on the calling thread, as before ADR-1562 (an A/B switch).
bool forceSync() {
    static const bool on = [] {
        const char* v = std::getenv("AVGEN_SYNC_PIPELINES");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();
    return on;
}

wgpu::Instance instanceOf(const wgpu::Device& device) { return device.GetAdapter().GetInstance(); }

constexpr std::uint64_t kSliceNs = 30'000'000ull; // the hook's period while waiting

// Waits for `future`, ticking the hook between slices.
void waitTicking(const wgpu::Device& device, wgpu::Future future, const std::string& label) {
    const wgpu::Instance instance = instanceOf(device);
    HookState& s = hookState();
    const std::string previous = s.waitingFor;
    s.waitingFor = label;
    while (instance.WaitAny(future, kSliceNs) == wgpu::WaitStatus::TimedOut) {
        tick();
    }
    s.waitingFor = previous;
}

// The started pipelines not yet landed, and the failures among those landed.
struct Started {
    std::uint64_t outstanding = 0;
    std::vector<std::string> failures;
};
Started& started() {
    static Started s;
    return s;
}

} // namespace

PipelineCompileProgress pipelineCompileProgress() {
    PipelineCompileProgress p;
    p.started = gStarted.load(std::memory_order_relaxed);
    p.landed = gLanded.load(std::memory_order_relaxed);
    p.waitingFor = hookState().waitingFor;
    return p;
}

std::function<void(const PipelineCompileProgress&)> pipelineWaitHook() { return hookState().hook; }

void setPipelineWaitHook(std::function<void(const PipelineCompileProgress&)> hook) {
    HookState& s = hookState();
    s.hook = std::move(hook);
    s.thread = std::this_thread::get_id();
}

namespace {
std::mutex gStartLogMutex;
std::vector<std::string>& startLog() {
    static auto* log = new std::vector<std::string>(); // never destroyed: a late callback may still note
    return *log;
}
} // namespace

void notePipelineStart(const std::string& label) {
    const std::lock_guard lock(gStartLogMutex);
    auto& log = startLog();
    if (log.size() < 4096) {
        log.push_back(label);
    }
}

std::vector<std::string> pipelineStartLog() {
    const std::lock_guard lock(gStartLogMutex);
    return startLog();
}

void clearPipelineStartLog() {
    const std::lock_guard lock(gStartLogMutex);
    startLog().clear();
}

namespace {
std::atomic<const char*> gPhase{"-"};
double sinceFirstMs() {
    static const auto first = std::chrono::steady_clock::now();
    return msSince(first);
}
} // namespace

bool pipelineTimingEnabled() { return timingAll(); }

void setPipelinePhase(const char* phase) { gPhase.store(phase, std::memory_order_relaxed); }

void notePipelineWait(const char* kind, const std::string& what, double ms) {
    if (timingAll()) {
        log::info("pipeline-timing t={:.0f} phase={} {} '{}' {:.1f} ms", sinceFirstMs(), gPhase.load(), kind, what, ms);
    }
}

void notePipelineTime(const char* kind, const std::string& label, double ms) {
    if (timingAll()) {
        log::info("pipeline-timing t={:.0f} phase={} {} '{}' {:.1f} ms", sinceFirstMs(), gPhase.load(), kind, label,
                  ms);
    }
}

namespace {
std::shared_ptr<PipelinePrime> gPrime; // the live PipelinePrimeScope's
std::size_t gPrimesStarted = 0;

// What a prime compiled, kept until its device goes. Dawn hands an identical descriptor the same pipeline, so each is
// held once however often it is primed.
constexpr std::size_t kKeptPrimed = 1024;
struct Primed {
    WGPUDevice device = nullptr;
    wgpu::RenderPipeline render;
    wgpu::ComputePipeline compute;
};
std::deque<Primed>& primed() {
    static auto* list = new std::deque<Primed>(); // never destroyed, as retained()
    return *list;
}
void keepPrimed(Primed p) {
    auto& list = primed();
    std::erase_if(list, [&](const Primed& k) {
        return k.device == p.device && k.render.Get() == p.render.Get() && k.compute.Get() == p.compute.Get();
    });
    list.push_back(std::move(p));
    while (list.size() > kKeptPrimed) {
        list.pop_front();
    }
}

// The PipelinePrimeScope's side of creating a pipeline: ask, keep what lands, give the caller nothing of it.
void primeRender(const wgpu::Device& device, const wgpu::RenderPipelineDescriptor* desc) {
    const std::string label = labelOf(desc->label);
    const auto start = std::chrono::steady_clock::now();
    gStarted.fetch_add(1, std::memory_order_relaxed);
    ++gPrime->outstanding;
    ++gPrimesStarted;
    device.CreateRenderPipelineAsync(
        desc, wgpu::CallbackMode::AllowProcessEvents,
        [prime = gPrime, raw = device.Get(), label, start](wgpu::CreatePipelineAsyncStatus status,
                                                           wgpu::RenderPipeline pipeline, wgpu::StringView message) {
            gLanded.fetch_add(1, std::memory_order_relaxed);
            --prime->outstanding;
            if (status == wgpu::CreatePipelineAsyncStatus::Success && pipeline) {
                keepPrimed(Primed{raw, std::move(pipeline), nullptr});
            } else if (status != wgpu::CreatePipelineAsyncStatus::CallbackCancelled) {
                prime->failures.push_back(fmt::format("'{}': {}", label, labelOf(message)));
            }
            notePipelineTime("render (ahead)", label, msSince(start));
        });
}

void primeCompute(const wgpu::Device& device, const wgpu::ComputePipelineDescriptor* desc) {
    const std::string label = labelOf(desc->label);
    const auto start = std::chrono::steady_clock::now();
    gStarted.fetch_add(1, std::memory_order_relaxed);
    ++gPrime->outstanding;
    ++gPrimesStarted;
    device.CreateComputePipelineAsync(
        desc, wgpu::CallbackMode::AllowProcessEvents,
        [prime = gPrime, raw = device.Get(), label, start](wgpu::CreatePipelineAsyncStatus status,
                                                           wgpu::ComputePipeline pipeline, wgpu::StringView message) {
            gLanded.fetch_add(1, std::memory_order_relaxed);
            --prime->outstanding;
            if (status == wgpu::CreatePipelineAsyncStatus::Success && pipeline) {
                keepPrimed(Primed{raw, nullptr, std::move(pipeline)});
            } else if (status != wgpu::CreatePipelineAsyncStatus::CallbackCancelled) {
                prime->failures.push_back(fmt::format("'{}': {}", label, labelOf(message)));
            }
            notePipelineTime("compute (ahead)", label, msSince(start));
        });
}

// What a caller that wants a pipeline at once is given while priming. A renderer's setup checks only that it has one,
// and the renderer is thrown away without drawing. Tiny, and compiled on this thread, so it waits behind nothing.
wgpu::RenderPipeline standInRender(const wgpu::Device& device) {
    wgpu::ShaderSourceWGSL source;
    source.code = "@vertex fn vs() -> @builtin(position) vec4f { return vec4f(); }";
    wgpu::ShaderModuleDescriptor module;
    module.nextInChain = &source;
    wgpu::RenderPipelineDescriptor d;
    d.label = "stand-in while priming";
    d.vertex.module = device.CreateShaderModule(&module);
    wgpu::DepthStencilState depth;
    depth.format = wgpu::TextureFormat::Depth32Float;
    depth.depthWriteEnabled = false;
    depth.depthCompare = wgpu::CompareFunction::Always;
    d.depthStencil = &depth;
    return device.CreateRenderPipeline(&d);
}

wgpu::ComputePipeline standInCompute(const wgpu::Device& device) {
    wgpu::ShaderSourceWGSL source;
    source.code = "@compute @workgroup_size(1) fn cs() {}";
    wgpu::ShaderModuleDescriptor module;
    module.nextInChain = &source;
    wgpu::ComputePipelineDescriptor d;
    d.label = "stand-in while priming";
    d.compute.module = device.CreateShaderModule(&module);
    return device.CreateComputePipeline(&d);
}

} // namespace

wgpu::RenderPipeline compileRenderPipeline(const wgpu::Device& device, const wgpu::RenderPipelineDescriptor* desc) {
    if (gPrime && !forceSync()) {
        primeRender(device, desc);
        return standInRender(device);
    }
    const std::string label = labelOf(desc->label);
    notePipelineStart(label);
    const auto start = std::chrono::steady_clock::now();
    if (forceSync()) {
        wgpu::RenderPipeline p = device.CreateRenderPipeline(desc);
        notePipelineTime("render", label, msSince(start));
        return p;
    }
    gStarted.fetch_add(1, std::memory_order_relaxed);
    wgpu::RenderPipeline result;
    bool ok = false;
    const wgpu::Future future = device.CreateRenderPipelineAsync(
        desc, wgpu::CallbackMode::WaitAnyOnly,
        [&](wgpu::CreatePipelineAsyncStatus status, wgpu::RenderPipeline pipeline, wgpu::StringView) {
            ok = status == wgpu::CreatePipelineAsyncStatus::Success && pipeline;
            result = std::move(pipeline);
        });
    waitTicking(device, future, label);
    gLanded.fetch_add(1, std::memory_order_relaxed);
    if (!ok) {
        // The synchronous path, for what it always produced on a failure: the error object, and the error raised
        // into whatever error scope the caller pushed.
        result = device.CreateRenderPipeline(desc);
    }
    notePipelineTime("render", label, msSince(start));
    return result;
}

wgpu::ComputePipeline compileComputePipeline(const wgpu::Device& device,
                                             const wgpu::ComputePipelineDescriptor* desc) {
    if (gPrime && !forceSync()) {
        primeCompute(device, desc);
        return standInCompute(device);
    }
    const std::string label = labelOf(desc->label);
    const auto start = std::chrono::steady_clock::now();
    if (forceSync()) {
        wgpu::ComputePipeline p = device.CreateComputePipeline(desc);
        notePipelineTime("compute", label, msSince(start));
        return p;
    }
    gStarted.fetch_add(1, std::memory_order_relaxed);
    wgpu::ComputePipeline result;
    bool ok = false;
    const wgpu::Future future = device.CreateComputePipelineAsync(
        desc, wgpu::CallbackMode::WaitAnyOnly,
        [&](wgpu::CreatePipelineAsyncStatus status, wgpu::ComputePipeline pipeline, wgpu::StringView) {
            ok = status == wgpu::CreatePipelineAsyncStatus::Success && pipeline;
            result = std::move(pipeline);
        });
    waitTicking(device, future, label);
    gLanded.fetch_add(1, std::memory_order_relaxed);
    if (!ok) {
        result = device.CreateComputePipeline(desc);
    }
    notePipelineTime("compute", label, msSince(start));
    return result;
}

namespace {
std::mutex gRetainedMutex;
struct Retained {
    WGPUDevice device = nullptr;
    wgpu::RenderPipeline pipeline;
};
std::deque<Retained>& retained() {
    static auto* list = new std::deque<Retained>(); // never destroyed; each device's are let go with its Context
    return *list;
}
} // namespace


PipelinePrimeScope::PipelinePrimeScope(std::shared_ptr<PipelinePrime> prime) : previous_(std::move(gPrime)) {
    gPrime = std::move(prime);
}
PipelinePrimeScope::~PipelinePrimeScope() { gPrime = std::move(previous_); }

bool primeCompiling(const wgpu::Device& device, const PipelinePrime& prime) {
    if (prime.outstanding > 0) {
        instanceOf(device).ProcessEvents();
    }
    return prime.outstanding > 0;
}

std::size_t primesStarted() { return gPrimesStarted; }

void retainPipeline(const wgpu::Device& device, const wgpu::RenderPipeline& pipeline) {
    if (!pipeline || !device) {
        return;
    }
    const std::lock_guard lock(gRetainedMutex);
    auto& list = retained();
    // A pipeline kept again (each capture asks for the same few) moves to the newest end instead of taking a second
    // slot, so the cap counts distinct pipelines and what is still being asked for is the last to go.
    std::erase_if(list, [&](const Retained& r) { return r.device == device.Get() && r.pipeline.Get() == pipeline.Get(); });
    list.push_back(Retained{device.Get(), pipeline});
    while (list.size() > kRetainedPipelines) {
        list.pop_front();
    }
}

std::size_t retainedPipelines() {
    const std::lock_guard lock(gRetainedMutex);
    return retained().size();
}

void releaseRetainedPipelines(const wgpu::Device& device) {
    const std::lock_guard lock(gRetainedMutex);
    std::erase_if(retained(), [&](const Retained& r) { return r.device == device.Get(); });
    std::erase_if(primed(), [&](const Primed& p) { return p.device == device.Get(); });
}

void startBackgroundRenderPipeline(const wgpu::Device& device, const wgpu::RenderPipelineDescriptor* desc,
                                   std::shared_ptr<BackgroundPipeline> into) {
    const std::string label = labelOf(desc->label);
    notePipelineStart(label);
    const auto start = std::chrono::steady_clock::now();
    gStarted.fetch_add(1, std::memory_order_relaxed);
    static_cast<void>(pipelineCountersNoteAsync());
    device.CreateRenderPipelineAsync(
        desc, wgpu::CallbackMode::AllowProcessEvents,
        [into = std::move(into), label, start](wgpu::CreatePipelineAsyncStatus status, wgpu::RenderPipeline pipeline,
                                               wgpu::StringView message) {
            gLanded.fetch_add(1, std::memory_order_relaxed);
            into->done = true;
            if (status == wgpu::CreatePipelineAsyncStatus::Success && pipeline) {
                into->pipeline = std::move(pipeline);
            } else {
                into->failed = true;
                into->error = labelOf(message);
            }
            notePipelineTime("render (background)", label, msSince(start));
        });
}

void startRenderPipeline(const wgpu::Device& device, const wgpu::RenderPipelineDescriptor* desc,
                         wgpu::RenderPipeline* out) {
    if (gPrime && !forceSync()) {
        static_cast<void>(pipelineCountersNoteAsync());
        *out = nullptr;
        primeRender(device, desc);
        return;
    }
    if (gBatchDepth == 0 || forceSync()) {
        static_cast<void>(pipelineCountersNoteAsync());
        *out = compileRenderPipeline(device, desc);
        return;
    }
    const std::string label = labelOf(desc->label);
    const auto start = std::chrono::steady_clock::now();
    gStarted.fetch_add(1, std::memory_order_relaxed);
    static_cast<void>(pipelineCountersNoteAsync());
    ++started().outstanding;
    *out = nullptr;
    device.CreateRenderPipelineAsync(
        desc, wgpu::CallbackMode::AllowProcessEvents,
        [out, label, start](wgpu::CreatePipelineAsyncStatus status, wgpu::RenderPipeline pipeline,
                            wgpu::StringView message) {
            gLanded.fetch_add(1, std::memory_order_relaxed);
            --started().outstanding;
            if (status == wgpu::CreatePipelineAsyncStatus::Success && pipeline) {
                *out = std::move(pipeline);
            } else {
                started().failures.push_back(fmt::format("'{}': {}", label, labelOf(message)));
            }
            notePipelineTime("render", label, msSince(start));
        });
}

void startComputePipeline(const wgpu::Device& device, const wgpu::ComputePipelineDescriptor* desc,
                          wgpu::ComputePipeline* out) {
    if (gPrime && !forceSync()) {
        static_cast<void>(pipelineCountersNoteAsyncCompute());
        *out = nullptr;
        primeCompute(device, desc);
        return;
    }
    if (gBatchDepth == 0 || forceSync()) {
        static_cast<void>(pipelineCountersNoteAsyncCompute());
        *out = compileComputePipeline(device, desc);
        return;
    }
    const std::string label = labelOf(desc->label);
    const auto start = std::chrono::steady_clock::now();
    gStarted.fetch_add(1, std::memory_order_relaxed);
    static_cast<void>(pipelineCountersNoteAsyncCompute());
    ++started().outstanding;
    *out = nullptr;
    device.CreateComputePipelineAsync(
        desc, wgpu::CallbackMode::AllowProcessEvents,
        [out, label, start](wgpu::CreatePipelineAsyncStatus status, wgpu::ComputePipeline pipeline,
                            wgpu::StringView message) {
            gLanded.fetch_add(1, std::memory_order_relaxed);
            --started().outstanding;
            if (status == wgpu::CreatePipelineAsyncStatus::Success && pipeline) {
                *out = std::move(pipeline);
            } else {
                started().failures.push_back(fmt::format("'{}': {}", label, labelOf(message)));
            }
            notePipelineTime("compute", label, msSince(start));
        });
}

namespace {
Result<void> finishPipelines(const wgpu::Device& device) {
    const wgpu::Instance instance = instanceOf(device);
    HookState& s = hookState();
    const std::string previous = s.waitingFor;
    s.waitingFor = "the parallel compiles";
    auto lastTick = std::chrono::steady_clock::now();
    while (started().outstanding > 0) {
        instance.ProcessEvents();
        if (started().outstanding == 0) {
            break;
        }
        if (msSince(lastTick) >= 30.0) {
            tick();
            lastTick = std::chrono::steady_clock::now();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    s.waitingFor = previous;
    if (!started().failures.empty()) {
        std::string all;
        for (const std::string& f : started().failures) {
            all += (all.empty() ? "" : "; ") + f;
        }
        started().failures.clear();
        return fail("pipeline creation failed: {}", all);
    }
    return {};
}
} // namespace

PipelineBatch::PipelineBatch(const wgpu::Device& device) : device_(device) { ++gBatchDepth; }

PipelineBatch::~PipelineBatch() {
    if (started().outstanding > 0) {
        static_cast<void>(finish());
    }
    --gBatchDepth;
}

Result<void> PipelineBatch::finish() { return finishPipelines(device_); }

std::size_t pipelinesInFlight() { return static_cast<std::size_t>(started().outstanding); }

} // namespace avgen::gpu
