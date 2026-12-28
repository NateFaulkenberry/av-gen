#include "app/hybrid_trace.hpp"

#include "core/log.hpp"
#include "pathtrace/denoise.hpp"
#include "pathtrace/hybrid_frame.hpp"
#include "pathtrace/trace_job.hpp"
#include "rendering/scene_renderer.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

namespace avgen::app {

namespace {

double secondsSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

std::string stageName(pathtrace::TraceJobState s) { return std::string(pathtrace::traceJobStateName(s)); }

} // namespace

Result<pathtrace::TraceSettings> hybridTraceSettings(const PathTraceSettings& settings, std::uint32_t width,
                                                    std::uint32_t height) {
    pathtrace::TraceSettings t = traceSettingsFrom(settings, width, height);
    t.captureFeatures = true;
    t.holdout = true;
    if (auto ok = t.validate(); !ok) {
        return std::unexpected(ok.error());
    }
    return t;
}

HybridFrameTracer::HybridFrameTracer(pathtrace::TraceSettings trace, bool denoise)
    : trace_(std::move(trace)), denoise_(denoise) {
    snapshotOptions_.rasterOwnedPassThrough = true;
    tracer_.setStageCallback([this](std::string_view stage) {
        if (stage == "acceleration") {
            setStage(stageName(pathtrace::TraceJobState::BuildingAcceleration));
        } else if (stage == "rendering") {
            setStage(stageName(pathtrace::TraceJobState::Rendering));
        }
    });
}

HybridFrameTracer::~HybridFrameTracer() {
    cancel();
    join();
}

void HybridFrameTracer::join() {
    if (worker_.joinable()) {
        worker_.join();
    }
}

void HybridFrameTracer::cancel() { cancel_.store(true, std::memory_order_release); }

void HybridFrameTracer::interrupt() {
    if (busy_.load(std::memory_order_acquire)) {
        interrupt_.store(true, std::memory_order_release);
    }
}

void HybridFrameTracer::setStage(std::string stage) {
    std::lock_guard lock(mutex_);
    stage_ = std::move(stage);
}

HybridTraceProgress HybridFrameTracer::progress() const {
    HybridTraceProgress p;
    p.tracing = busy_.load(std::memory_order_acquire);
    p.samplesDone = samplesDone_.load(std::memory_order_relaxed);
    p.samplesTotal = trace_.samplesPerPixel;
    std::lock_guard lock(mutex_);
    p.stage = p.tracing ? stage_ : std::string{};
    p.framesTraced = framesTraced_;
    p.traceSeconds = traceSeconds_;
    p.denoiseSeconds = denoiseSeconds_;
    p.interruptions = interruptions_;
    return p;
}

std::optional<pathtrace::CapabilityReport> HybridFrameTracer::firstReport() const {
    std::lock_guard lock(mutex_);
    return report_;
}

std::vector<std::string> HybridFrameTracer::drawnPlain() const {
    std::lock_guard lock(mutex_);
    return drawnPlain_;
}

Result<std::shared_ptr<const rendering::TracedFrame>> HybridFrameTracer::trace(const Engine& engine, double seconds) {
    const auto t0 = std::chrono::steady_clock::now();
    samplesDone_.store(0, std::memory_order_relaxed);
    setStage(stageName(pathtrace::TraceJobState::BuildingScene));
    const pathtrace::Snapshot snapshot = pathtrace::buildSnapshot(engine.scene(), nullptr, seconds, snapshotOptions_);
    const double snapshotSeconds = secondsSince(t0);
    bool first = false;
    {
        std::lock_guard lock(mutex_);
        if (!report_) {
            report_ = snapshot.capabilities;
            first = true;
        }
        for (const std::string& name : snapshot.drawnPlain) {
            if (std::find(drawnPlain_.begin(), drawnPlain_.end(), name) == drawnPlain_.end()) {
                drawnPlain_.push_back(name);
            }
        }
    }
    if (first) {
        pathtrace::logCapabilities(snapshot);
    }
    if (snapshot.empty()) {
        return fail("hybrid: the scene at {:.3f}s has no geometry the tracer can see", seconds);
    }
    pathtrace::Framebuffer fb;
    auto rendered = tracer_.render(
        snapshot, trace_, fb,
        [this] { return cancel_.load(std::memory_order_acquire) || interrupt_.load(std::memory_order_acquire); },
        [this](std::uint32_t done, std::uint32_t /*total*/) { samplesDone_.store(done, std::memory_order_relaxed); });
    if (!rendered) {
        return std::unexpected(rendered.error());
    }
    if (cancel_.load(std::memory_order_acquire)) {
        return fail("hybrid: the trace at {:.3f}s was cancelled", seconds);
    }
    if (interrupt_.load(std::memory_order_acquire)) {
        return fail("hybrid: the trace at {:.3f}s was interrupted", seconds);
    }
    double denoiseSeconds = 0.0;
    if (denoise_) {
        setStage(stageName(pathtrace::TraceJobState::Denoising));
        const auto d0 = std::chrono::steady_clock::now();
        if (auto r = pathtrace::denoiseHoldout(fb); !r) {
            return std::unexpected(r.error());
        }
        denoiseSeconds = secondsSince(d0);
    }
    auto frame = std::make_shared<const rendering::TracedFrame>(pathtrace::tracedFrameFrom(fb));
    const double traced = secondsSince(t0);
    {
        std::lock_guard lock(mutex_);
        ++framesTraced_;
        traceSeconds_ += traced;
        denoiseSeconds_ += denoiseSeconds;
    }
    const pathtrace::TraceStats& st = tracer_.stats();
    log::info("hybrid: t={:.4f}s traced in {:.2f}s (snapshot {:.0f} ms, bvh {:.0f} ms, render {:.0f} ms, denoise {:.0f} ms)",
              seconds, traced, snapshotSeconds * 1000.0, st.buildSeconds * 1000.0, st.renderSeconds * 1000.0,
              denoiseSeconds * 1000.0);
    // ADR-2343: what the frame cost in rays and what the acceleration update rebuilt, for the evaluation's tables.
    log::info("hybrid: rays primary {}, shadow {}; bvh objects {} (built {}), triangles built {} reused {}, "
              "instances {} (moved {}), top level {}; embree memory held {:.1f} MB, peak {:.1f} MB",
              st.primaryRays, st.shadowRays, st.bvh.objects, st.bvh.objectsBuilt, st.bvh.trianglesBuilt,
              st.bvh.trianglesReused, st.bvh.topLevelInstances, st.bvh.transformsChanged,
              st.bvh.topLevelBuilt ? "rebuilt" : "kept", static_cast<double>(st.bvh.heldBytes) / 1.0e6,
              static_cast<double>(st.bvh.peakBytes) / 1.0e6);
    return frame;
}

Result<FrameHookStatus> HybridFrameTracer::frameHook(RenderJob& job, Engine& engine, const FrameTime& time,
                                                     rendering::SceneRenderer& renderer) {
    if (busy_.load(std::memory_order_acquire)) {
        return FrameHookStatus::Pending;
    }
    if (answer_ && interrupt_.load(std::memory_order_acquire) && !cancel_.load(std::memory_order_acquire)) {
        // A show stopped the trace (ADR-2167): its work is dropped and the frame is traced again from the start.
        join();
        answer_.reset();
        std::lock_guard lock(mutex_);
        ++interruptions_;
    }
    if (answer_) {
        // The frame's trace has finished: hand it over and let the job encode the frame.
        join();
        auto answer = std::move(*answer_);
        answer_.reset();
        if (!answer) {
            return std::unexpected(answer.error());
        }
        if (auto r = renderer.setTracedFrame(std::move(*answer)); !r) {
            return std::unexpected(r.error());
        }
        return FrameHookStatus::Ready;
    }
    if (cancel_.load(std::memory_order_acquire)) {
        return fail("hybrid: cancelled");
    }
    // A new frame: nothing of the job's may still be running on the device while the CPU traces.
    if (auto r = job.settleGpu(); !r) {
        return std::unexpected(r.error());
    }
    join();
    interrupt_.store(false, std::memory_order_release);
    busy_.store(true, std::memory_order_release);
    const double seconds = time.renderTime;
    worker_ = std::thread([this, &engine, seconds] {
        auto r = trace(engine, seconds);
        answer_ = std::move(r);
        busy_.store(false, std::memory_order_release);
    });
    return FrameHookStatus::Pending;
}

} // namespace avgen::app
