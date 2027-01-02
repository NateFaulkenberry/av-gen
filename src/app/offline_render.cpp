#include "app/offline_render.hpp"

#include "app/rehearsal.hpp"

#include "api/trace_coverage.hpp"
#include "app/engine.hpp"
#include "app/hybrid_trace.hpp"
#include "core/log.hpp"
#include "pathtrace/denoise.hpp"
#include "gpu/context.hpp"
#include "gpu/pipeline_compile.hpp"
#include "gpu/shader_library.hpp"
#include "platform/window.hpp"
#include "rendering/debug_visualizer.hpp"
#include "rendering/shader_probe.hpp"

#include <fmt/format.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <future>
#include <string>

namespace avgen::app {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

// One render: a RenderJob over a fresh engine, built when the host starts it.
class GpuJob final : public api::GpuRenderJob {
public:
    GpuJob(GpuRenderBackend& backend, std::unique_ptr<Engine> engine, RenderSettings settings, fs::path base,
           RenderHistory history, rendering::DebugViewOptions debug, int maxFramesPerStep,
           std::function<void(std::shared_ptr<RenderJob>)> onStarted)
        : backend_(backend), engine_(std::move(engine)), settings_(std::move(settings)), base_(std::move(base)),
          history_(history), debug_(debug), maxFrames_(maxFramesPerStep), onStarted_(std::move(onStarted)) {}

    Result<void> start(const api::CompileWaitFn& onCompileWait) override;
    Result<bool> startSlice(const api::CompileWaitFn& onCompileWait, double budgetSeconds) override;
    void setYielding(bool on) { yielding_ = on; }
    // ADR-2341: a hybrid job traces each frame on its tracer's thread. Before start.
    void setHybrid(std::unique_ptr<HybridFrameTracer> tracer) { tracer_ = std::move(tracer); }
    // Before start.
    void setOnStarted(std::function<void(std::shared_ptr<RenderJob>)> hook) { onStarted_ = std::move(hook); }
    // ADR-3187: probe this shader layer alone before the capture. Before start.
    void setReplayWindow(double seconds) { replayWindow_ = seconds; } // ADR-3352. Before start.
    void setShaderProbe(std::string layer) { probeLayer_ = std::move(layer); }
    // ADR-3360: made-up notes play into this job's engine. Before start.
    void rehearse(std::vector<RehearsalEvent> events, std::shared_ptr<const RehearsalSound> sound, double soundStart,
                  std::shared_ptr<gpu::SliceBook> book) {
        book_ = std::move(book);
        RehearsalInput::install(*engine_,
                                std::make_shared<RehearsalInput>(std::move(events), std::move(sound), soundStart));
    }

    bool step(double budgetSeconds) override {
        if (probeFailed_) {
            return true; // nothing to render: the outcome reports the probe
        }
        if (!job_) {
            return true;
        }
        if (tracer_ && tracer_->busy()) {
            return false; // the frame's trace is running: the job (and its engine) waits for it
        }
        return job_->step(maxFrames_, budgetSeconds > 0.0 ? budgetSeconds : 0.05);
    }
    void interrupt() override {
        if (tracer_) {
            tracer_->interrupt();
        }
        if (job_) {
            job_->holdReplay();
        }
    }
    bool replaying() const override { return job_ && job_->replaying(); }
    void setReplayScope(std::function<void(const std::function<void()>&)> scope) override { replayScope_ = std::move(scope); }
    std::string startPhase() const override { return job_ ? job_->startPhase() : std::string{}; }
    void cancel() override {
        if (tracer_) {
            tracer_->cancel();
        }
        if (job_) {
            job_->cancel();
        }
    }
    api::GpuJobProgress progress() const override {
        api::GpuJobProgress g;
        if (!job_) {
            return g;
        }
        const RenderProgress p = job_->progress();
        g.framesDone = p.framesRendered;
        g.framesTotal = p.framesTotal;
        g.historyDone = p.historyFramesRendered;
        g.historyTotal = p.historyFrames;
        g.framesWritten = p.framesWritten;
        g.phase = p.historyFramesRendered < p.historyFrames ? "history" : p.finished ? "finished" : "rendering";
        if (tracer_) {
            const HybridTraceProgress t = tracer_->progress();
            g.tracing = t.tracing;
            g.traceStage = t.stage;
            g.framesTraced = t.framesTraced;
            g.samplesDone = t.samplesDone;
            g.samplesTotal = t.samplesTotal;
        }
        return g;
    }
    api::GpuJobOutcome outcome() const override;
    std::optional<api::GpuJobRefusal> refusal() const override;

private:
    GpuRenderBackend& backend_;
    std::unique_ptr<Engine> engine_;
    RenderSettings settings_;
    fs::path base_;
    RenderHistory history_;
    rendering::DebugViewOptions debug_;
    int maxFrames_ = 1 << 20;
    std::function<void(std::shared_ptr<RenderJob>)> onStarted_;
    // Shared: the Render panel keeps reading the job (its last progress, its last preview frame) after the host has
    // finished with it.
    std::shared_ptr<RenderJob> job_;
    // After job_, so it is destroyed (its trace cancelled and joined) before the job and the engine it reads.
    std::unique_ptr<HybridFrameTracer> tracer_;
    std::uint64_t compiled_ = 0;
    gpu::ErrorWindow errors_;
    bool yielding_ = false;
    // ADR-3187: the shader.check probe, run once before the RenderJob is made.
    std::string probeLayer_;
    double replayWindow_ = 0.0;
    ReplayWorker::Scope replayScope_;
    std::shared_ptr<gpu::SliceBook> book_; // a rehearsal's, shared by its takes
    nlohmann::json probe_ = nullptr;
    bool probeFailed_ = false;
    // Runs the probe the first time; true when the job should go on to render.
    bool runProbe();
    // The RenderJob over the engine, made once (start, or the first startSlice).
    void makeJob();
    // Runs `fn` with the host's compile-wait hook in front of the process's (and the process's put back after).
    template <typename Fn> auto withCompileHook(const api::CompileWaitFn& onCompileWait, Fn&& fn);
};

void GpuJob::makeJob() {
    errors_ = gpu::ErrorWindow(backend_.context().errors());
    job_ = std::make_shared<RenderJob>(backend_.context(), backend_.shaders(), std::move(engine_), settings_, base_);
    job_->setDebugOptions(debug_);
    job_->setHistory(history_);
    job_->setYielding(yielding_);
    job_->setReplayWindow(replayWindow_);
    job_->setReplayScope(replayScope_);
    if (book_) {
        job_->setSliceBook(book_);
    }
    if (tracer_) {
        HybridFrameTracer* tracer = tracer_.get();
        RenderJob* job = job_.get();
        job_->setFrameHook([tracer, job](Engine& engine, const FrameTime& time, rendering::SceneRenderer& renderer) {
            return tracer->frameHook(*job, engine, time, renderer);
        });
    }
}

template <typename Fn> auto GpuJob::withCompileHook(const api::CompileWaitFn& onCompileWait, Fn&& fn) {
    const gpu::PipelineCompileProgress before = gpu::pipelineCompileProgress();
    // The host's hook goes in front of whatever the process had installed (Studio's keeps the window alive while a
    // compile waits), and that one is put back afterwards rather than cleared.
    auto previous = gpu::pipelineWaitHook();
    if (onCompileWait) {
        gpu::setPipelineWaitHook([&onCompileWait, &previous](const gpu::PipelineCompileProgress& p) {
            onCompileWait(api::CompileProgress{p.started, p.landed, p.waitingFor});
            if (previous) {
                previous(p);
            }
        });
    }
    auto r = fn();
    if (onCompileWait) {
        gpu::setPipelineWaitHook(std::move(previous));
    }
    compiled_ += gpu::pipelineCompileProgress().landed - before.landed;
    return r;
}

bool GpuJob::runProbe() {
    if (probeLayer_.empty() || !probe_.is_null()) {
        return !probeFailed_;
    }
    const shaders::ShaderLayer* found = nullptr;
    for (const auto& layer : engine_->shaderLayers().layers()) {
        if (layer->name == probeLayer_) {
            found = layer.get();
        }
    }
    if (found == nullptr) {
        probe_ = nlohmann::json{{"passed", false}, {"summary", fmt::format("the layer '{}' did not load", probeLayer_)}};
        probeFailed_ = true;
        return false;
    }
    const rendering::ShaderProbeResult result = rendering::probeShaderLayer(backend_.context(), backend_.shaders(), *found);
    probe_ = result.toJson();
    probeFailed_ = !result.passed;
    return result.passed;
}

Result<void> GpuJob::start(const api::CompileWaitFn& onCompileWait) {
    yielding_ = false; // a whole start is the blocking job's
    if (!runProbe()) {
        return {};
    }
    makeJob();
    auto r = withCompileHook(onCompileWait, [&] { return job_->start(); });
    if (r && onStarted_) {
        onStarted_(job_);
    }
    return r;
}

Result<bool> GpuJob::startSlice(const api::CompileWaitFn& onCompileWait, double budgetSeconds) {
    if (!yielding_) {
        if (auto r = start(onCompileWait); !r) {
            return std::unexpected(r.error());
        }
        return true;
    }
    if (!job_) {
        if (!runProbe()) {
            return true;
        }
        makeJob();
    }
    auto r = withCompileHook(onCompileWait, [&] { return job_->startSlice(budgetSeconds); });
    if (r && *r && onStarted_) {
        onStarted_(job_);
    }
    return r;
}

std::optional<api::GpuJobRefusal> GpuJob::refusal() const {
    if (!job_ || !job_->refusal()) {
        return std::nullopt;
    }
    const RenderRefusal& r = *job_->refusal();
    const RenderSettings& s = job_->settings();
    const DrawnSize drawn = drawnSize(s);
    const bool size = r.kind == RenderRefusal::Kind::TooLarge || r.kind == RenderRefusal::Kind::TooHeavy;
    api::GpuJobRefusal out;
    out.code = size ? ai::ToolErrorCode::OutOfRange : ai::ToolErrorCode::FailedPrecondition;
    out.message = r.message;
    out.recovery = r.hint;
    out.details = nlohmann::json{{"size", {{"width", s.width}, {"height", s.height}}},
                                 {"drawnSize", {{"width", drawn.width}, {"height", drawn.height}}},
                                 {"supersample", s.supersample},
                                 {"restartNeeded", !size}};
    return out;
}

api::GpuJobOutcome GpuJob::outcome() const {
    api::GpuJobOutcome o;
    o.shaderCheck = probe_;
    if (probeFailed_) {
        o.error = probe_.value("summary", std::string("the shader layer failed its check"));
        return o;
    }
    if (!job_) {
        o.error = "the render never started";
        return o;
    }
    const DrawnSize drawn = drawnSize(job_->settings());
    o.supersample = job_->settings().supersample;
    o.drawnWidth = drawn.width;
    o.drawnHeight = drawn.height;
    const RenderProgress p = job_->progress();
    o.cancelled = p.cancelled;
    o.error = p.error;
    o.frameHashes = job_->frameHashes();
    o.frameBrightness = job_->frameBrightness();
    o.pictureChange = job_->pictureChange();
    o.sequenceHash = p.sequenceHash;
    o.framesWritten = p.framesWritten;
    o.gpuErrors = errors_.raised();
    o.pipelinesCreated = compiled_;
    o.draftFeatures = job_->draftState(); // ADR-2206
    o.preRollFrames = p.preRollFrames;
    o.preRollSeconds = p.preRollSeconds;
    o.preRollSkipped = p.preRollSkipped;
    o.missing = p.missing;
    o.replayedSeconds = p.replayedSeconds;
    if (o.error.empty() && o.gpuErrors != 0) {
        o.error = fmt::format("{} GPU error(s) during the render: {}", o.gpuErrors, backend_.context().lastError());
    }
    if (tracer_) {
        const HybridTraceProgress t = tracer_->progress();
        const pathtrace::TraceSettings& ts = tracer_->settings();
        const auto report = tracer_->firstReport();
        o.trace = nlohmann::json{{"renderer", "hybrid"},
                                 {"samples", ts.samplesPerPixel},
                                 {"bounces", ts.maxDepth},
                                 {"seed", ts.seed},
                                 {"threads", ts.resolvedThreads()},
                                 {"denoise", tracer_->denoise()},
                                 {"framesTraced", t.framesTraced},
                                 {"traceSeconds", t.traceSeconds},
                                 {"denoiseSeconds", t.denoiseSeconds},
                                 {"interruptions", t.interruptions},
                                 {"drawnPlain", tracer_->drawnPlain()}, // ADR-3345
                                 {"coverage", report ? api::traceCoverageJson(*report) : nlohmann::json(nullptr)}};
    }
    return o;
}

} // namespace

GpuRenderBackend::GpuRenderBackend(GpuBackendOptions options) : options_(std::move(options)) {}

GpuRenderBackend::~GpuRenderBackend() {
    shaders_.reset();
    context_.reset();
}

Result<void> GpuRenderBackend::ensureDevice() {
    if (context_) {
        return {};
    }
    gpu::ContextDesc desc;
    desc.label = options_.label;
    desc.metalLayer = options_.surfaceLayer ? options_.surfaceLayer() : nullptr;
    // ADR-1811's persistent pipeline cache, where the application keeps it, so a host's cold compile happens once
    // per build (72 s measured cold) rather than once per process.
    if (options_.pipelineCache) {
        const char* env = std::getenv("AVGEN_PIPELINE_CACHE");
        const std::string value = env != nullptr ? env : "";
        if (value == "off" || value == "0") {
            log::info("pipeline cache: off (AVGEN_PIPELINE_CACHE={})", value);
        } else if (!value.empty()) {
            desc.pipelineCacheDir = value;
        } else if (const auto dir = platform::cacheDirectory(); !dir.empty()) {
            desc.pipelineCacheDir = dir / "pipeline-cache";
        }
    }
    auto context = gpu::Context::create(desc);
    if (!context) {
        return std::unexpected(context.error());
    }
    context_ = std::move(*context);
    shaders_ = std::make_unique<gpu::ShaderLibrary>(
        *context_, options_.shaderSearchDirs.empty() ? gpu::ShaderLibrary::defaultSearchDirs(options_.executable)
                                                     : options_.shaderSearchDirs);
    log::info("api: GPU device created ({}, {})", context_->capabilities().adapterName,
              context_->capabilities().backendName);
    return {};
}

namespace {

// ADR-3360: the rehearsal's GPU half -- the strongest moment with the notes, then the same moment without them, each a
// capture of a fresh copy that the few seconds before it were played into. The first copy is gone before the second is
// loaded (off this thread).
// The takes of a rehearsal, one engine at a time, then their frames put together on a worker.
class RehearsalJob final : public api::GpuRenderJob {
public:
    using Load = std::function<Result<std::unique_ptr<api::GpuRenderJob>>()>;
    RehearsalJob(json report, RehearsalPictures pictures, std::unique_ptr<api::GpuRenderJob> first,
                 std::vector<Load> rest, fs::path staging, fs::path picture,
                 std::chrono::steady_clock::time_point drawBy = std::chrono::steady_clock::time_point::max())
        : drawBy_(drawBy), report_(std::move(report)), pictures_(std::move(pictures)), job_(std::move(first)), rest_(std::move(rest)),
          staging_(std::move(staging)), picture_(std::move(picture)) {}

    Result<void> start(const api::CompileWaitFn& onCompileWait) override {
        compile_ = onCompileWait;
        return job_ ? job_->start(onCompileWait) : Result<void>{};
    }
    Result<bool> startSlice(const api::CompileWaitFn& onCompileWait, double budgetSeconds) override {
        compile_ = onCompileWait;
        return job_ ? job_->startSlice(onCompileWait, budgetSeconds) : Result<bool>{true};
    }
    bool step(double budgetSeconds) override {
        if (comparing_.valid()) { // the pictures are read on a worker, and looked in on here
            if (cancelled_) {
                return true; // not waited for: the host keeps the job until replaying() is false
            }
            if (comparing_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                return false;
            }
            ConcludedPictures done = comparing_.get();
            report_ = std::move(done.report);
            extra_ = std::move(done.files);
            first_.error = done.error;
            return true;
        }
        if (cancelled_) {
            // A load still under way is not waited for: the host keeps the job until replaying() is false.
            return job_ ? job_->step(budgetSeconds) : true;
        }
        if (loading_.valid()) {
            if (loading_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                return false;
            }
            auto made = loading_.get();
            if (!made) {
                first_.error = made.error().message;
                return true;
            }
            job_ = std::move(*made);
            started_ = false;
            return false;
        }
        if (!job_) {
            return true;
        }
        if (!started_) {
            auto r = job_->startSlice(compile_, budgetSeconds);
            if (!r) {
                first_.error = r.error().message;
                job_.reset();
                return true;
            }
            started_ = *r;
            return false;
        }
        if (!job_->step(budgetSeconds)) {
            return false;
        }
        const api::GpuJobOutcome out = job_->outcome();
        job_.reset();
        if (next_ == 0) {
            first_ = out; // the outcome the job's record carries: the picture asked for
        }
        if (!out.error.empty() || out.cancelled) {
            first_.error = out.error;
            first_.cancelled = out.cancelled;
            return true;
        }
        drawn_ += static_cast<std::uint64_t>(pictures_.takes[next_].frames);
        // Out of time: a take not yet started is left out and named. A take's twin is always drawn with it.
        if (next_ < rest_.size() && std::chrono::steady_clock::now() > drawBy_ &&
            !pictures_.takes[next_ + 1].name.ends_with("-without")) {
            report_["notDrawn"] = leaveOut(pictures_, next_ + 1);
            rest_.resize(next_);
        }
        if (next_ < rest_.size()) {
            loading_ = std::async(std::launch::async, std::move(rest_[next_++]));
            return false;
        }
        comparing_ = concludePictures(report_, pictures_, staging_, picture_);
        return false;
    }
    void cancel() override {
        cancelled_ = true;
        if (job_) {
            job_->cancel();
        }
        rest_.clear();
        next_ = 0;
    }
    void interrupt() override {
        if (job_) {
            job_->interrupt();
        }
    }
    bool replaying() const override {
        return (loading_.valid() && loading_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) ||
               (comparing_.valid() && comparing_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) ||
               (job_ && job_->replaying());
    }
    void setReplayScope(std::function<void(const std::function<void()>&)> scope) override {
        if (job_) {
            job_->setReplayScope(std::move(scope));
        }
    }
    std::string startPhase() const override { return job_ ? job_->startPhase() : std::string{}; }
    api::GpuJobProgress progress() const override {
        api::GpuJobProgress g = job_ ? job_->progress() : api::GpuJobProgress{};
        const std::size_t of = pictures_.takes.size();
        if (of == 0) {
            return g;
        }
        const std::uint64_t work = g.historyTotal + g.framesTotal;
        const double within = work == 0 ? 0.0 : static_cast<double>(g.historyDone + g.framesDone) / static_cast<double>(work);
        g.note = comparing_.valid() ? std::string("putting the pictures together")
                                    : fmt::format("drawing picture {} of {} ({})", std::min(next_ + 1, of), of,
                                                  pictures_.takes[std::min(next_, of - 1)].name);
        // ADR-3456: the frames of every picture, so that a finished job says it drew them.
        g.framesDone += drawn_;
        g.framesTotal = 0;
        for (const RehearsalTake& t : pictures_.takes) {
            g.framesTotal += static_cast<std::uint64_t>(t.frames);
        }
        g.overall = std::min(1.0, 0.5 + 0.5 * (static_cast<double>(next_) + within) / static_cast<double>(of));
        return g;
    }
    api::GpuJobOutcome outcome() const override {
        api::GpuJobOutcome out = first_;
        out.cancelled = out.cancelled || cancelled_;
        out.rehearsal = report_;
        out.extraOutputs = extra_;
        return out;
    }
    std::optional<api::GpuJobRefusal> refusal() const override { return job_ ? job_->refusal() : std::nullopt; }

private:
    std::chrono::steady_clock::time_point drawBy_;
    json report_;
    RehearsalPictures pictures_;
    std::unique_ptr<api::GpuRenderJob> job_;
    std::vector<Load> rest_;
    std::size_t next_ = 0;
    std::uint64_t drawn_ = 0; // frames of the takes already drawn
    std::future<Result<std::unique_ptr<api::GpuRenderJob>>> loading_;
    std::future<ConcludedPictures> comparing_;
    api::CompileWaitFn compile_;
    api::GpuJobOutcome first_;
    std::vector<fs::path> extra_;
    bool started_ = true; // the host starts the first one
    bool cancelled_ = false;
    fs::path staging_, picture_;
};

} // namespace

Result<std::unique_ptr<api::GpuRenderJob>> GpuRenderBackend::createRehearsal(const api::RenderRequest& q) {
    auto analysed = analyseRehearsal(q.project, *q.rehearsal, q.stop.get(),
                                     [note = q.note](double at, const std::string& what) {
                                         if (note != nullptr) {
                                             const std::lock_guard lock(note->mutex);
                                             note->text = what;
                                             note->progress = at;
                                         }
                                     });
    if (!analysed) {
        return std::unexpected(analysed.error());
    }
    if (analysed->pictures.takes.empty()) {
        return std::unique_ptr<api::GpuRenderJob>(std::make_unique<RehearsalJob>(
            std::move(analysed->report), RehearsalPictures{}, nullptr, std::vector<RehearsalJob::Load>{}, fs::path{},
            q.file));
    }
    // The takes draw the same project: what one measured of its passes, the next does not wait to measure again.
    const auto book = std::make_shared<gpu::SliceBook>();
    const auto load = [this, q, sound = analysed->sound, book](const RehearsalTake& take)
        -> Result<std::unique_ptr<api::GpuRenderJob>> {
        if (q.stop && q.stop->load()) {
            return fail("the rehearsal was stopped");
        }
        api::RenderRequest frames = q;
        frames.rehearsal = nullptr;
        frames.stop = nullptr;
        frames.outputDir = rehearsalTakeDir(q.outputDir, take.name);
        frames.fps = take.fps;
        frames.startSeconds = std::floor(take.start * take.fps + 0.5) / take.fps;
        frames.endSeconds = frames.startSeconds + static_cast<double>(take.frames) / take.fps;
        frames.history = api::RenderHistory::Play;
        if (take.width > 0 && static_cast<std::uint32_t>(take.width) < q.width) {
            frames.width = static_cast<std::uint32_t>(take.width);
            frames.height = std::max(2u, static_cast<std::uint32_t>(take.width) * q.height / q.width & ~1u);
        }
        auto made = create(frames);
        if (made) {
            static_cast<GpuJob&>(**made).rehearse(take.events, sound, take.soundStart, book);
        }
        return made;
    };
    auto first = load(analysed->pictures.takes.front());
    if (!first) {
        return std::unexpected(first.error());
    }
    std::vector<RehearsalJob::Load> rest;
    for (std::size_t i = 1; i < analysed->pictures.takes.size(); ++i) {
        rest.push_back([load, one = analysed->pictures.takes[i]] { return load(one); });
    }
    return std::unique_ptr<api::GpuRenderJob>(std::make_unique<RehearsalJob>(
        std::move(analysed->report), std::move(analysed->pictures), std::move(*first), std::move(rest), q.outputDir,
        q.file, analysed->drawBy));
}

Result<std::unique_ptr<api::GpuRenderJob>> GpuRenderBackend::create(const api::RenderRequest& q) {
    if (q.rehearsal) {
        return createRehearsal(q);
    }
    auto engine = makeOfflineRenderEngine(q.project);
    if (!engine) {
        return std::unexpected(engine.error());
    }
    // The project's render block (warm-up, supersample, limits, codec, audio) with the request on top, as
    // headless --render puts its flags on top of it.
    RenderSettings s = (*engine)->renderSettings();
    s.width = q.width;
    s.height = q.height;
    s.fps = q.fps;
    s.startSeconds = q.startSeconds;
    s.endSeconds = q.endSeconds;
    s.take = q.takeDir;
    s.takeOffsetMs = q.takeOffsetMs;
    if (!q.tier.empty()) {
        s.tier = q.tier;
    }
    s.camera = q.camera; // ADR-2206: RenderJob::start pins it before the warm-up and the history
    s.view = q.view;
    // ADR-2341: the hybrid's traced frame is the scene target's size; a supersampled target would need a supersampled
    // trace (as --hybrid: the trace supplies the anti-aliasing).
    if (q.renderer == api::Renderer::Hybrid) {
        if (s.supersample > 1.0f) {
            log::warn("hybrid: supersampling is off in traced-opaque mode (the trace supplies the anti-aliasing)");
        }
        s.supersample = 1.0f;
    }
    switch (q.format) {
    case api::RenderFormat::Png:
        s.output = RenderOutput::PngSequence;
        s.pattern = "frame_{:06d}.png";
        s.outputPath = q.outputDir;
        break;
    case api::RenderFormat::Exr:
        s.output = RenderOutput::ExrSequence;
        s.pattern = "frame_{:06d}.exr";
        s.outputPath = q.outputDir;
        break;
    case api::RenderFormat::Video:
        s.output = RenderOutput::Video;
        s.outputPath = q.file;
        break;
    }
    if (auto ok = s.validate(); !ok) {
        return std::unexpected(ok.error());
    }
    s.preRoll = q.preRoll; // ADR-2235
    std::unique_ptr<HybridFrameTracer> tracer;
    if (q.renderer == api::Renderer::Hybrid) {
        PathTraceSettings p = (*engine)->pathTraceSettings();
        p.samplesPerPixel = q.trace.samples;
        p.maxDepth = q.trace.bounces;
        p.seed = q.trace.seed;
        p.threads = q.trace.threads;
        p.denoise = q.trace.denoise;
        if (auto ok = p.validate(); !ok) {
            return std::unexpected(ok.error());
        }
        if (p.denoise && !pathtrace::denoiseAvailable()) {
            return fail("hybrid: denoising was asked for and this build has no denoiser");
        }
        auto trace = hybridTraceSettings(p, s.width, s.height);
        if (!trace) {
            return std::unexpected(trace.error());
        }
        tracer = std::make_unique<HybridFrameTracer>(*trace, p.denoise);
    }
    const RenderHistory history = q.history == api::RenderHistory::Play ? RenderHistory::Play : RenderHistory::Seek;
    auto job = std::make_unique<GpuJob>(*this, std::move(*engine), std::move(s), q.outputDir, history,
                                        rendering::DebugViewOptions{}, 1 << 20,
                                        std::function<void(std::shared_ptr<RenderJob>)>{});
    job->setYielding(options_.yieldingJobs);
    if (options_.onRenderStarted) {
        job->setOnStarted([hook = options_.onRenderStarted, id = q.jobId](std::shared_ptr<RenderJob> started) {
            hook(id, std::move(started));
        });
    }
    if (tracer) {
        job->setHybrid(std::move(tracer));
    }
    job->setReplayWindow(q.replayWindowSeconds);
    if (!q.shaderProbe.empty()) {
        job->setShaderProbe(q.shaderProbe);
    }
    return std::unique_ptr<api::GpuRenderJob>(std::move(job));
}

Result<std::unique_ptr<api::GpuRenderJob>> GpuRenderBackend::createLocal(LocalRenderJob job) {
    auto engine = makeOfflineRenderEngine(job.project);
    if (!engine) {
        return std::unexpected(engine.error());
    }
    // Exactly what `Application::makeRenderJob` built: the settings as given, a relative output against the project
    // file's folder unless a base is named, the debug overlays, the default (seek) history.
    const fs::path base = job.outputBase.empty() ? fs::absolute(job.project).parent_path() : job.outputBase;
    return std::unique_ptr<api::GpuRenderJob>(std::make_unique<GpuJob>(
        *this, std::move(*engine), std::move(job.settings), base, RenderHistory::Seek, job.debug,
        std::max(1, job.maxFramesPerStep), std::move(job.onStarted)));
}

std::unique_ptr<api::RenderBackend> makeGpuRenderBackend(GpuBackendOptions options) {
    return std::make_unique<GpuRenderBackend>(std::move(options));
}

api::RenderBackendFactory gpuRenderBackendFactory(GpuBackendOptions options) {
    return [options]() { return makeGpuRenderBackend(options); };
}

} // namespace avgen::app
