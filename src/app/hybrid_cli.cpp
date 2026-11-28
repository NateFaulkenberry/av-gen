#include "app/hybrid_cli.hpp"

#include "api/gpu_lock.hpp"
#include "app/application.hpp"
#include "app/engine.hpp"
#include "app/offline_render.hpp"
#include "app/render_job.hpp"
#include "app/render_settings.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "pathtrace/denoise.hpp"
#include "pathtrace/hybrid_frame.hpp"
#include "pathtrace/snapshot.hpp"
#include "rendering/scene_renderer.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <thread>

namespace avgen::app {

namespace {

[[nodiscard]] Result<PathTraceSettings> projectTraceSettings(const std::filesystem::path& file) {
    std::ifstream in(file);
    if (!in) return fail("cannot open project '{}'", file.string());
    const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
    if (!doc.is_object()) return fail("'{}' is not a project (not a JSON object)", file.string());
    if (!doc.contains("pathtrace")) return PathTraceSettings{};
    return PathTraceSettings::fromJson(doc["pathtrace"]);
}

// tools/gpu-lock.sh's wait loop: poll once a second, say who holds it once a minute, give up at the timeout
// (AVGEN_GPU_LOCK_TIMEOUT, seconds; unset: wait as long as it takes).
[[nodiscard]] bool acquire(api::GpuLock& lock, double& waitedSeconds) {
    const char* env = std::getenv("AVGEN_GPU_LOCK_TIMEOUT");
    const double timeout = env != nullptr ? std::strtod(env, nullptr) : 0.0;
    const auto begin = std::chrono::steady_clock::now();
    double lastLog = 0.0;
    for (;;) {
        if (lock.tryAcquire() != api::GpuLockAttempt::Busy) {
            waitedSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
            return true;
        }
        const double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        if (timeout > 0.0 && waited >= timeout) {
            return false;
        }
        if (waited - lastLog >= 60.0) {
            const auto& holder = lock.lastHolder();
            log::info("hybrid: waiting for the GPU lock ({:.0f}s; held by {})", waited,
                      holder ? fmt::format("{} pid {}", holder->holder, holder->pid) : std::string("?"));
            lastLog = waited;
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

} // namespace

int runHybridCommand(const AppOptions& options, const std::filesystem::path& executable) {
    if (!options.project) {
        log::error("--hybrid needs a project: pass --project <file.json>");
        return 2;
    }
    const std::filesystem::path projectFile = *options.project;
    auto authoredTrace = projectTraceSettings(projectFile);
    if (!authoredTrace) {
        log::error("hybrid: {}", authoredTrace.error().message);
        return 2;
    }
    PathTraceSettings trace = *authoredTrace;
    if (options.ptSamples) trace.samplesPerPixel = std::max(1u, *options.ptSamples);
    if (options.ptDepth) trace.maxDepth = *options.ptDepth;
    if (options.ptSeed) trace.seed = *options.ptSeed;
    if (options.ptThreads) trace.threads = *options.ptThreads;
    // ADR-2259: denoise the traced surfaces (OIDN, ADR-353) before they are handed to the raster.
    const bool denoise = options.ptDenoise ? *options.ptDenoise : trace.denoise;
    if (denoise && !pathtrace::denoiseAvailable()) {
        log::error("hybrid: denoising was asked for and this build has no denoiser; configure with "
                   "-DAVGEN_PATHTRACE_DENOISE=ON (ADR-353)");
        return 2;
    }

    // ---- the project, on an offline engine (CPU; no device yet) ------------------------------------------------
    auto engine = makeOfflineRenderEngine(projectFile);
    if (!engine) {
        log::error("hybrid: {}", engine.error().message);
        return 2;
    }
    RenderSettings settings = (*engine)->renderSettings();
    settings.outputPath = *options.hybrid;
    settings.output = RenderSettings::outputForPath(*options.hybrid);
    if (options.renderOutput) settings.output = *options.renderOutput;
    settings.normalisePattern();
    if (!options.qualityTier.empty()) settings.tier = options.qualityTier;
    if (!options.renderLimits.empty()) settings.limits = options.renderLimits;
    if (options.renderWidth) settings.width = *options.renderWidth;
    if (options.renderHeight) settings.height = *options.renderHeight;
    if (options.offlineFps > 0.0 && options.fpsGiven) settings.fps = options.offlineFps;
    if (options.codec) settings.codec = *options.codec;
    if (options.quality) settings.quality = *options.quality;
    if (options.aovs) settings.aovs = *options.aovs;
    settings.disablePasses = options.disablePasses;
    settings.qualityArms = options.qualityArms;
    settings.particleWarmUpFrames = options.particleWarmUpFrames;
    // One frame at --pt-seconds, or the range --range names (the same flag --render takes).
    if (options.rangeStart || options.rangeEnd) {
        if (options.rangeStart) settings.startSeconds = *options.rangeStart;
        if (options.rangeEnd) settings.endSeconds = *options.rangeEnd;
    } else {
        const double t = options.ptSeconds.value_or(trace.seconds);
        settings.startSeconds = t;
        settings.endSeconds = t + 0.5 / std::max(settings.fps, 1e-6);
    }
    // The traced frame is the scene target's size; a supersampled target would need a supersampled trace.
    if (settings.supersample > 1.0f || options.supersample > 1.0f) {
        log::warn("hybrid: supersampling is off in traced-opaque mode (the trace supplies the anti-aliasing)");
    }
    settings.supersample = 1.0f;
    if (auto ok = settings.validate(); !ok) {
        log::error("hybrid: {}", ok.error().message);
        return 2;
    }
    pathtrace::TraceSettings traceSettings = traceSettingsFrom(trace, settings.width, settings.height);
    traceSettings.captureFeatures = true;
    traceSettings.holdout = true;
    if (auto ok = traceSettings.validate(); !ok) {
        log::error("hybrid: {}", ok.error().message);
        return 2;
    }
    log::info("hybrid: {} {}x{} at {} fps, {:.3f}s to {:.3f}s; trace {} spp, depth {}, {} threads, seed {}",
              projectFile.string(), settings.width, settings.height, settings.fps, settings.startSeconds,
              settings.endSeconds, traceSettings.samplesPerPixel, traceSettings.maxDepth,
              traceSettings.resolvedThreads(), traceSettings.seed);

    // ---- the GPU: device, pipelines, warm-up, under the lock -------------------------------------------------
    api::GpuLock lock;
    double waited = 0.0;
    if (!acquire(lock, waited)) {
        log::error("hybrid: the GPU lock was not acquired within AVGEN_GPU_LOCK_TIMEOUT");
        return 3;
    }
    log::info("hybrid: GPU lock {} after {:.1f}s", lock.heldByAncestor() ? "held by the calling wrapper" : "acquired",
              waited);
    GpuBackendOptions gpuOptions;
    gpuOptions.executable = executable;
    gpuOptions.label = "avgen-hybrid";
    GpuRenderBackend backend(gpuOptions);
    if (auto r = backend.ensureDevice(); !r) {
        log::error("hybrid: {}", r.error().message);
        return 4;
    }
    const std::filesystem::path base = std::filesystem::absolute(projectFile).parent_path();
    auto job = std::make_shared<RenderJob>(backend.context(), backend.shaders(), std::move(*engine), settings, base);

    // ---- the frame hook: settle the GPU, let the lock go, trace, take the lock back, hand the frame over ------
    pathtrace::PathTracer tracer; // one for the range: its BVH is kept and only what moved is rebuilt (ADR-583)
    pathtrace::SnapshotOptions snapshotOptions;
    snapshotOptions.rasterOwnedPassThrough = true;
    std::uint64_t frameIndex = 0;
    double traceSeconds = 0.0;
    double waitSeconds = 0.0;
    job->setFrameHook([&](Engine& eng, const FrameTime& time, rendering::SceneRenderer& renderer) -> Result<void> {
        if (auto r = job->settleGpu(); !r) return r;
        lock.release(); // ours only: an ancestor's (gpu-lock.sh) is left held
        const auto t0 = std::chrono::steady_clock::now();
        const pathtrace::Snapshot snapshot = pathtrace::buildSnapshot(eng.scene(), nullptr, time.renderTime,
                                                                      snapshotOptions);
        if (frameIndex == 0) pathtrace::logCapabilities(snapshot);
        if (snapshot.empty()) {
            return fail("hybrid: the scene at {:.3f}s has no geometry the tracer can see", time.renderTime);
        }
        pathtrace::Framebuffer fb;
        if (auto r = tracer.render(snapshot, traceSettings, fb); !r) return r;
        double denoiseSeconds = 0.0;
        if (denoise) {
            const auto d0 = std::chrono::steady_clock::now();
            if (auto r = pathtrace::denoiseHoldout(fb); !r) return r;
            denoiseSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - d0).count();
        }
        auto frame = std::make_shared<const rendering::TracedFrame>(pathtrace::tracedFrameFrom(fb));
        const double traced = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        double w = 0.0;
        if (!acquire(lock, w)) return fail("hybrid: the GPU lock was not re-acquired within AVGEN_GPU_LOCK_TIMEOUT");
        traceSeconds += traced;
        waitSeconds += w;
        log::info("hybrid: frame {} t={:.4f}s traced in {:.2f}s (bvh {:.0f} ms, render {:.0f} ms, denoise {:.0f} ms), "
                  "lock wait {:.1f}s",
                  frameIndex, time.renderTime, traced, tracer.stats().buildSeconds * 1000.0,
                  tracer.stats().renderSeconds * 1000.0, denoiseSeconds * 1000.0, w);
        ++frameIndex;
        return renderer.setTracedFrame(std::move(frame));
    });

    if (auto r = job->start(); !r) {
        log::error("hybrid: {}", r.error().message);
        return 4;
    }
    while (!job->step(1)) {
    }
    const RenderProgress p = job->progress();
    if (!p.error.empty()) {
        log::error("hybrid: {}", p.error);
        return 4;
    }
    if (backend.context().errorCount() != 0) {
        log::error("hybrid: {} GPU validation error(s) during the render", backend.context().errorCount());
        return 4;
    }
    log::info("hybrid: {} frame(s) written to {}, sequence hash {:016x}; tracing {:.1f}s, waiting for the lock {:.1f}s",
              p.framesWritten, job->outputPath().string(), p.sequenceHash, traceSeconds, waitSeconds);
    return 0;
}

} // namespace avgen::app
