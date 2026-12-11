#include "app/hybrid_cli.hpp"

#include "api/gpu_lock.hpp"
#include "app/application.hpp"
#include "app/engine.hpp"
#include "app/frame_range.hpp"
#include "app/hybrid_trace.hpp"
#include "app/offline_render.hpp"
#include "app/render_job.hpp"
#include "app/render_settings.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "pathtrace/denoise.hpp"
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
    // ADR-2490: on by default when this build has the denoiser and the project's block does not say; --pt-denoise and
    // --no-pt-denoise decide outright.
    const bool denoise = options.ptDenoise ? *options.ptDenoise : trace.hybridDenoise();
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
    auto made = hybridTraceSettings(trace, settings.width, settings.height);
    if (!made) {
        log::error("hybrid: {}", made.error().message);
        return 2;
    }
    const pathtrace::TraceSettings traceSettings = *made;

    // ADR-2492: the whole range's frame count (for the progress line), and --resume's starting frame.
    const std::filesystem::path base = std::filesystem::absolute(projectFile).parent_path();
    const double rangeEnd = settings.resolvedEnd((*engine)->durationSeconds(), (*engine)->timeline().durationSeconds());
    const std::uint64_t rangeFrames = settings.frameCount(rangeEnd);
    std::uint64_t firstFrame = 0;
    if (options.resume) {
        if (settings.output == RenderOutput::Video) {
            log::error("hybrid: --resume needs a png or exr sequence (a video cannot be appended to); render the frames, "
                       "then encode them");
            return 2;
        }
        const std::filesystem::path dir =
            (settings.outputPath.is_absolute() ? settings.outputPath : base / settings.outputPath).lexically_normal();
        // A frame file is published by a rename (assets::writePng / writeExr), so one that exists is whole.
        while (firstFrame < rangeFrames && std::filesystem::exists(settings.frameFile(dir, firstFrame))) ++firstFrame;
        if (firstFrame == rangeFrames) {
            log::info("hybrid: --resume: all {} frame(s) of the range are in {}; nothing to render", rangeFrames,
                      dir.string());
            return 0;
        }
        if (firstFrame > 0) {
            const FrameRange whole{settings.startSeconds, rangeEnd, settings.fps};
            settings.startSeconds = whole.timeOf(firstFrame);
            settings.endSeconds = rangeEnd;
            settings.firstFrameNumber = firstFrame;
            if (settings.frameCount(rangeEnd) != rangeFrames - firstFrame) {
                log::error("hybrid: --resume: the rest of the range from frame {} is {} frame(s), expected {}", firstFrame,
                           settings.frameCount(rangeEnd), rangeFrames - firstFrame);
                return 2;
            }
        }
        log::info("hybrid: --resume: {} of {} frame(s) already in {}; starting at frame {} ({:.4f}s)", firstFrame,
                  rangeFrames, dir.string(), firstFrame, settings.startSeconds);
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
    auto job = std::make_shared<RenderJob>(backend.context(), backend.shaders(), std::move(*engine), settings, base);

    // ---- the frame hook: settle the GPU, trace, hand the frame over -----------------------------------------
    // ADR-2342: the lock is held for the whole run, trace included, as an API hybrid job holds it (ADR-2341): a heavy
    // CPU trace is lock-worthy work, and a lock let go per frame would requeue the run behind the FIFO once a frame.
    // One tracer for the range (app/hybrid_trace.hpp, shared with the API's hybrid jobs): its BVH is kept and only what
    // moved is rebuilt (ADR-583).
    HybridFrameTracer tracer(traceSettings, denoise);
    std::uint64_t frameIndex = 0;
    std::chrono::steady_clock::time_point firstTraced{};
    job->setFrameHook([&](Engine& eng, const FrameTime& time,
                          rendering::SceneRenderer& renderer) -> Result<FrameHookStatus> {
        if (auto r = job->settleGpu(); !r) return std::unexpected(r.error());
        auto frame = tracer.trace(eng, time.renderTime);
        if (!frame) return std::unexpected(frame.error());
        // ADR-2492: the frame's number in the whole range, and the time left at this run's mean pace (its first frame
        // carries the pre-roll, so the pace is measured from the end of it).
        const auto now = std::chrono::steady_clock::now();
        if (frameIndex == 0) firstTraced = now;
        const std::uint64_t number = firstFrame + frameIndex;
        const std::uint64_t left = rangeFrames - number - 1;
        if (frameIndex == 0) {
            log::info("hybrid: frame {} of {} t={:.4f}s", number + 1, rangeFrames, time.renderTime);
        } else {
            const double pace = std::chrono::duration<double>(now - firstTraced).count() / static_cast<double>(frameIndex);
            const auto eta = static_cast<std::uint64_t>(pace * static_cast<double>(left));
            log::info("hybrid: frame {} of {} t={:.4f}s; {:.1f} s a frame, {}h{:02}m{:02}s left", number + 1, rangeFrames,
                      time.renderTime, pace, eta / 3600, (eta / 60) % 60, eta % 60);
        }
        ++frameIndex;
        if (auto r = renderer.setTracedFrame(std::move(*frame)); !r) return std::unexpected(r.error());
        return FrameHookStatus::Ready;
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
    log::info("hybrid: {} frame(s) written to {}, sequence hash {:016x}; tracing {:.1f}s (denoising {:.1f}s)",
              p.framesWritten, job->outputPath().string(), p.sequenceHash, tracer.progress().traceSeconds,
              tracer.progress().denoiseSeconds);
    return 0;
}

} // namespace avgen::app
