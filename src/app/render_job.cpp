#include "api/light_steps.hpp"
#include "api/picture_change.hpp"
#include "api/open_for_write.hpp"
#include "app/render_job.hpp"

#include "app/missing_history.hpp"
#include "app/take_render.hpp"
#include "gpu/pipeline_compile.hpp"

#include <iterator>

#include <fstream>
#include <sstream>

#include "assets/exr.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "gpu/blank_frame.hpp"
#include "gpu/context.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/readback.hpp"
#include "gpu/work_slicer.hpp"
#include "rendering/debug_visualizer.hpp"
#include "rendering/shader_probe.hpp"
#include "scene/lit_foreseen.hpp"
#include "params/modulation.hpp"
#include "params/timeline.hpp"
#include "scene/composition.hpp"
#include "scene/importance.hpp"
#include "scene/particles.hpp"
#include "scene/post_settings.hpp"
#include "shaders/shader_layers.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <unistd.h>

namespace avgen::app {

namespace {

// ADR-1805: a yielding job's warm-up frame measures its passes for this long, then lets the window's frame go.
constexpr double kWarmMeasureMs = 80.0;
// ... and at most this often: a frame that never ends measuring would never start the render.
constexpr int kWarmMostPieces = 200;

// ADR-320. Never reused within a process, which is the whole point: an address is.
std::uint64_t nextJobId() {
    static std::atomic<std::uint64_t> counter{0};
    return ++counter;
}

// The sRGB transfer function, on a value already clamped to 0-1. The same curve `linearToSrgb` in
// shaders/tonemap.wgsl applies as the last thing it does before writing the RGBA8 target -- so for
// a PNG or video render the preview copies bytes that already went through it, and this is used
// only for the EXR path, where the file is scene-linear and has no display encoding at all.
std::uint8_t encodeSrgb(float linear) {
    const float c = std::clamp(linear, 0.0f, 1.0f);
    const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    return static_cast<std::uint8_t>(std::lround(s * 255.0f));
}

// ADR-256: the mapping from what the identifier AOV actually carries to what a surface IS, written
// by the run that produced the frames.
//
// **The key is the identifier's low 16 bits, not its high 16.** ADR-256 assumed the high half was a
// material index; it is not. Every renderer that writes this target puts the object's own index
// within its pick space plus one there -- `thisEntity + 1`, `i + 1`, `objectId + 1` -- so two
// objects sharing one material get different numbers and an entity and a procedural with nothing
// in common get the same one. The low half is `packPickId`, which carries a two-bit `PickSpace`
// tag and is unique across all three. Both halves are written out so the file says what it is
// keyed on rather than leaving a reader to assume.
//
// Written only for `--aov id`, because without the identifier plane there is nothing to key.
nlohmann::ordered_json materialManifest(const scene::Scene& scene) {
    nlohmann::ordered_json j;
    j["format"] = "avgen-materials";
    j["version"] = 1;
    j["key"] = "objectId: the low 16 bits of the id AOV (scene::pickIndexOf plus a 2-bit PickSpace "
               "tag). NOT the high 16 bits, which carry the object's ordinal within its pick space "
               "and are named 'materialId' for historical reasons only";
    nlohmann::ordered_json objects = nlohmann::ordered_json::array();
    const auto add = [&](scene::PickSpace space, std::size_t index, const std::string& name,
                         const scene::Material& material) {
        nlohmann::ordered_json o;
        o["objectId"] = scene::packPickId(space, index);
        o["materialId"] = static_cast<std::uint32_t>(index + 1); // what the high half will hold
        o["space"] = space == scene::PickSpace::Entity       ? "entity"
                     : space == scene::PickSpace::Procedural ? "procedural"
                                                             : "sdf";
        o["name"] = name;
        o["class"] = scene::surfaceClassName(material.surfaceClass);
        objects.push_back(std::move(o));
    };
    for (std::size_t i = 0; i < scene.entities.size(); ++i) {
        add(scene::PickSpace::Entity, i, scene.entities[i].name, scene.entities[i].material);
    }
    for (std::size_t i = 0; i < scene.procedurals.size(); ++i) {
        add(scene::PickSpace::Procedural, i, scene.procedurals[i].name, scene.procedurals[i].material);
    }
    for (std::size_t i = 0; i < scene.sdfs.size(); ++i) {
        add(scene::PickSpace::Sdf, i, scene.sdfs[i].name, scene.sdfs[i].material);
    }
    j["objects"] = std::move(objects);
    return j;
}

} // namespace




RenderJob::RenderJob(gpu::Context& context, gpu::ShaderLibrary& shaders, std::unique_ptr<Engine> engine,
                     RenderSettings settings, std::filesystem::path baseDir)
    : id_(nextJobId()), context_(context), shaders_(shaders.forRenders()), engine_(std::move(engine)), settings_(std::move(settings)),
      baseDir_(std::move(baseDir)) {}

RenderJob::~RenderJob() {
    cancelled_ = true;
    replay_.stop();
    while (replay_.working()) { // it stops at its next step; everything it touches is this job's
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stopHasher();
    {
        std::lock_guard lock(mutex_);
        stopEncoders_ = true;
    }
    cv_.notify_all();
    spaceCv_.notify_all();
    for (auto& t : encoders_) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void RenderJob::fail(std::string message) {
    {
        std::lock_guard lock(mutex_);
        if (error_.empty()) {
            error_ = std::move(message);
        }
    }
    spaceCv_.notify_all();
}

Result<void> RenderJob::start() {
    const gpu::WorkScope scope(context_, gpu::WorkDomain::Render); // ADR-3274
    if (started_ || stage_ != StartStage::Setup) {
        return avgen::fail("render job already started");
    }
    if (auto r = startSetup(); !r) {
        return r;
    }
    // Warm-up: the first frames drawn with freshly compiled pipelines in a process differ by 1 LSB
    // in a few scattered pixels from every later render (Metal replaces the pipelines' GPU
    // binaries shortly after creation; Dawn caches pipeline objects device-wide, so a throwaway
    // renderer warms the real one's). Rendering two frames first makes the job's output identical
    // to any later job's. AVGEN_NO_WARMUP=1 reproduces the difference (development log,
    // 2026-09-09 investigation).
    if (std::getenv("AVGEN_NO_WARMUP") == nullptr) {
        rendering::SceneRenderer warm(context_, shaders_);
        warm.setSplitSubmissions(std::getenv("AVGEN_NO_BAND_TARGET") == nullptr); // ADR-2710: its frames were one command buffer of 1 s or more, the longest the job submits
        if (auto r = warm.init(); !r) {
            return r;
        }
        if (auto r = warm.resize(settings_.width, settings_.height); !r) {
            return r;
        }
        // One engine update with deltaTime 0 (no integration drifts), rendered twice. ADR-2159: a `Play` render warms
        // up where it will start playing, so its engine has seen nothing a render from 0 did not.
        const double warmAt = history_ == RenderHistory::Play ? playStartSeconds() : settings_.startSeconds;
        FixedStepClock warmClock(settings_.fps);
        warmClock.restartAt(frameInstant(warmAt, settings_.fps, 0));
        engine_->seekSeconds(warmAt);
        const FrameTime t = engine_->tick(warmClock);
        engine_->setViewport(settings_.width, settings_.height);
        engine_->update(t);
        warm.setForeseenLitFeatures(foreseenFeatures());
        warm.setHistoryConvergence(false); // ADR-3441: a thrown-away picture
        const rendering::ShaderFrameInputs inputs{&engine_->shaderLayers(),
                                                  engine_->hasFrame() ? &engine_->latestFrame() : nullptr,
                                                  engine_->barPhase(), &engine_->waveform()};
        for (int i = 0; i < 2; ++i) {
            if (auto img = warm.renderToImage(engine_->scene(), t, settings_.width, settings_.height, &inputs); !img) {
                if (auto r = frameWentThrough(warm); !r) {
                    return r;
                }
                return std::unexpected(img.error());
            }
        }
    }
    if (auto r = startRenderer(); !r) {
        return r;
    }
    if (auto r = startOutputs(); !r) {
        return r;
    }
    if (auto r = startPosition(); !r) {
        return r;
    }
    startEncoders();
    stage_ = StartStage::Started;
    return {};
}

// The capture-freeze fix: the stages of `start()`, one per call, with the warm-up's frames submitted and polled.
Result<bool> RenderJob::startSlice(double budgetSeconds) {
    const gpu::WorkScope scope(context_, gpu::WorkDomain::Render); // ADR-3274
    if (!yielding_) {
        return avgen::fail("render job: startSlice is for a yielding job");
    }
    replay_.hold(false);
    const auto begin = std::chrono::steady_clock::now();
    const auto spent = [&] {
        return budgetSeconds > 0.0 &&
               std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count() >= budgetSeconds;
    };
    const auto deadline = budgetSeconds > 0.0
                              ? begin + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                            std::chrono::duration<double>(budgetSeconds))
                              : std::chrono::steady_clock::time_point::max();
    for (;;) {
        {
            static const char* const names[] = {"start:setup",         "start:compile",       "start:warm-renderer", "start:warm-engine",
                                                "start:warm-submit",   "start:warm-wait",     "start:warm-compile",
                                                "start:renderer",      "start:renderer-setup", "start:outputs",
                                                "start:position",      "start:textures",      "start:started"};
            const auto index = static_cast<std::size_t>(stage_);
            gpu::setPipelinePhase(index < std::size(names) ? names[index] : "start:?");
        }
        switch (stage_) {
        case StartStage::Setup:
            if (started_) {
                return avgen::fail("render job already started");
            }
            if (auto r = startSetup(); !r) {
                return std::unexpected(r.error());
            }
            stage_ = StartStage::Prime;
            break;
        case StartStage::Prime: {
            // What a render's shaders compile to is not what the window's renderer already holds. Ask for all of it
            // first and wait here, a step at a time, so that no renderer of this job compiles it on the window's thread.
            if (!prime_) {
                prime_ = std::make_unique<rendering::RendererPrime>(context_, shaders_);
            }
            const auto r = prime_->step();
            if (!r) {
                return std::unexpected(r.error());
            }
            if (*r == rendering::RendererPrime::State::Waiting) {
                return false; // the window's frame goes next
            }
            if (*r == rendering::RendererPrime::State::Done) {
                prime_.reset();
                stage_ = std::getenv("AVGEN_NO_WARMUP") == nullptr ? StartStage::WarmRenderer : StartStage::Renderer;
            }
            break;
        }
        case StartStage::WarmRenderer:
            // start()'s throwaway renderer, its init a part per step
            if (!warm_) {
                warm_ = std::make_unique<rendering::SceneRenderer>(context_, shaders_);
                warm_->setSplitSubmissions(std::getenv("AVGEN_NO_BAND_TARGET") == nullptr); // as start()'s
                initPart_ = 0;
            }
            if (auto r = warm_->initPart(initPart_); !r) {
                return std::unexpected(r.error());
            }
            if (++initPart_ < rendering::SceneRenderer::kInitParts) {
                break;
            }
            warm_->slicer().adoptBook(*sliceBook_);
            warm_->slicer().setMeasureBudget(kWarmMeasureMs);
            // The job's tier and supersampling, set as `startRendererSetup` sets them: which material programs a frame
            // asks for (and so which ones this renderer compiles for the job's) depends on the tier.
            {
                rendering::QualityTier tier = rendering::QualityTier::Offline;
                if (rendering::qualityTierFromName(settings_.tier, tier)) {
                    warm_->setQuality(tier);
                    if (settings_.supersample > 1.0f) {
                        rendering::QualitySettings quality = warm_->qualitySettings();
                        quality.renderScale = std::min(settings_.supersample, 2.0f);
                        warm_->setQualitySettings(quality);
                    }
                }
            }
            if (auto r = warm_->resize(settings_.width, settings_.height); !r) {
                return std::unexpected(r.error());
            }
            // The material programs the job's renderer will draw with are compiled in the background by this
            // throwaway renderer, which draws the same first frame; `WarmCompile` waits for them, a step at a time,
            // so the window goes on drawing instead of the job's first frame waiting for them on this thread.
            warm_->setCompiledMaterials(rendering::CompiledMaterialsMode::Async);
            // The pipelines a frame makes on demand (the unlit surfaces' fast path, refraction) start in the
            // background too, instead of the warm-up frame waiting for each on this thread.
            warm_->setInteractivePipelineDeferral(true);
            warm_->setHistoryConvergence(false); // ADR-3441: a thrown-away picture
            stage_ = StartStage::WarmEngine;
            break;
        case StartStage::WarmEngine:
            if (auto r = replay_.run(*engine_, [this] { return startWarmEngine(); }); !r) {
                return std::unexpected(r.error());
            } else if (!*r) {
                return false; // the window's frames go on meanwhile
            }
            if (auto r = startWarmTarget(); !r) {
                return std::unexpected(r.error());
            }
            stage_ = StartStage::WarmSubmit;
            break;
        case StartStage::WarmSubmit: {
            // The textures first, off this thread and in pieces, so that the warm-up frame uploads none (ADR-3374).
            if (!warm_->prepareTextures(engine_->scene(), mips_, deadline)) {
                return false;
            }
            if (warm_->slicer().paused()) {
                // the same frame again, from where its measuring stopped
            } else if (warmFrames_ == 0) {
                warm_->setForeseenLitFeatures(foreseenFeatures());
            } else if (warmFrames_ == 1) {
                // What the scene may draw later too, so that no frame of the job builds it on this thread.
                warm_->prepareOnDemandPipelines(engine_->scene());
            }
            // `start()`'s warm-up frame exactly (`renderToImage` is `render` into an RGBA8 target, submitted), without
            // its readback: the frame is thrown away, and only the pipelines it ran matter.
            const rendering::ShaderFrameInputs inputs{&engine_->shaderLayers(),
                                                      engine_->hasFrame() ? &engine_->latestFrame() : nullptr,
                                                      engine_->barPhase(), &engine_->waveform()};
            const gpu::TargetView target{warmTarget_.CreateView(), wgpu::TextureFormat::RGBA8Unorm, settings_.width,
                                         settings_.height};
            wgpu::CommandEncoder encoder = context_.device().CreateCommandEncoder();
            if (auto r = warm_->render(encoder, engine_->scene(), warmTime_, target, &inputs); !r) {
                return std::unexpected(r.error());
            }
            if (auto r = frameWentThrough(*warm_); !r) {
                return std::unexpected(r.error());
            }
            wgpu::CommandBuffer commands = context_.finishStamped(encoder, "warm-up frame tail");
            context_.submit(commands);
            gpuIdle_ = context_.queue().OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly,
                                                            [](wgpu::QueueWorkDoneStatus, wgpu::StringView) {});
            // Asked now: they may land before the start next looks.
            warmWaited_ = warmWaited_ || warm_->compiledMaterialsPending() + warm_->onDemandPipelinesPending() > 0;
            if (!warm_->slicer().paused()) {
                ++warmFrames_;
            } else if (++warmPieces_ == kWarmMostPieces) {
                log::warn("render: the warm-up frame stopped {} times to measure its passes; the rest is measured in one go", warmPieces_);
                warm_->slicer().setMeasureBudget(0.0);
            }
            stage_ = StartStage::WarmWait;
            return false; // the frame is on the GPU: the window's frame goes next
        }
        case StartStage::WarmWait:
            if (!gpuIdlePolled()) {
                return false;
            }
            if (warmFrames_ < (warmMeasured_ ? 3 : 2) || warm_->slicer().paused()) {
                stage_ = StartStage::WarmSubmit;
                break;
            }
            warmCompileBegan_ = std::chrono::steady_clock::now();
            stage_ = StartStage::WarmCompile;
            break;
        case StartStage::WarmCompile: {
            // The variants and on-demand pipelines the warm-up frame asked for, polled. They are retained by Dawn when they land, so the
            // job's own renderer (Blocking, as ever) finds them built and its wait returns at once.
            context_.processEvents();
            const bool timedOut = std::chrono::steady_clock::now() - warmCompileBegan_ > std::chrono::minutes(10);
            if (warm_->compiledMaterialsPending() + warm_->onDemandPipelinesPending() > 0 && !timedOut) {
                return false; // the window's frame goes next
            }
            if (warmWaited_ && !warmMeasured_ && !timedOut) {
                // It drew stand-ins, and left out what had no pipeline yet. Once more with the real ones, so that the job's
                // own renderer meets no pass that nobody measured.
                warmMeasured_ = true;
                log::debug("render: the warm-up frame is drawn once more, with the programs it waited for");
                warm_->slicer().doubt();
                stage_ = StartStage::WarmSubmit;
                break;
            }
            if (timedOut) {
                log::warn("render: the material programs were not compiled after 10 minutes; the job's renderer "
                          "waits for them itself");
            }
            warm_->retainOnDemandPipelines(); // the job's own renderer asks for the same ones
            *sliceBook_ = warm_->slicer().book();
            warm_.reset();
            warmTarget_ = nullptr;
            stage_ = StartStage::Renderer;
            break;
        }
        case StartStage::Renderer:
            // startRenderer(), its renderer's init a part per step
            if (!renderer_) {
                engine_->resetCameraState(); // ADR-398, as startRenderer()
                renderer_ = std::make_unique<rendering::SceneRenderer>(context_, shaders_);
                initPart_ = 0;
            }
            if (auto r = renderer_->initPart(initPart_); !r) {
                return std::unexpected(r.error());
            }
            if (++initPart_ < rendering::SceneRenderer::kInitParts) {
                break;
            }
            stage_ = StartStage::RendererSetup;
            break;
        case StartStage::RendererSetup:
            if (auto r = startRendererSetup(); !r) {
                return std::unexpected(r.error());
            }
            stage_ = StartStage::Outputs;
            break;
        case StartStage::Outputs:
            if (!contactSounds_.ready()) {
                return false; // the window's frames go on meanwhile
            }
            if (auto r = startOutputs(); !r) {
                return std::unexpected(r.error());
            }
            stage_ = StartStage::Position;
            break;
        case StartStage::Position:
            if (auto r = replay_.run(*engine_, [this] { return startPosition(); }); !r) {
                return std::unexpected(r.error());
            } else if (!*r) {
                return false;
            }
            stage_ = StartStage::Textures;
            break;
        case StartStage::Textures:
            // The job's own renderer takes the chains the warm-up built, when the scene's textures are still those.
            if (!renderer_->prepareTextures(engine_->scene(), mips_, deadline)) {
                return false;
            }
            mips_.reset();
            startEncoders();
            stage_ = StartStage::Started;
            return true;
        case StartStage::Started:
            return true;
        }
        if (spent()) {
            return false;
        }
    }
}

// `start()`'s warm-up renderer and its one engine update, for the yielding stages.

Result<void> RenderJob::startWarmEngine() {
    const double warmAt = history_ == RenderHistory::Play ? playStartSeconds() : settings_.startSeconds;
    FixedStepClock warmClock(settings_.fps);
    warmClock.restartAt(frameInstant(warmAt, settings_.fps, 0));
    engine_->seekSeconds(warmAt);
    warmTime_ = engine_->tick(warmClock);
    engine_->setViewport(settings_.width, settings_.height);
    engine_->update(warmTime_);
    return replay_.control().stop ? Result<void>(avgen::fail("render: canceled")) : Result<void>{};
}

Result<void> RenderJob::startWarmTarget() {
    wgpu::TextureDescriptor desc{};
    desc.label = "render-job-warm-up";
    desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc; // renderToImage's target
    desc.dimension = wgpu::TextureDimension::e2D;
    desc.size = {settings_.width, settings_.height, 1};
    desc.format = wgpu::TextureFormat::RGBA8Unorm;
    warmTarget_ = context_.device().CreateTexture(&desc);
    if (warmTarget_ == nullptr) {
        return avgen::fail("cannot create the {}x{} warm-up target", settings_.width, settings_.height);
    }
    return {};
}

bool RenderJob::gpuIdlePolled() {
    if (gpuIdle_ && !context_.waitFor(*gpuIdle_, 0)) {
        return false;
    }
    gpuIdle_.reset();
    return true;
}

bool RenderJob::discardedLanded() {
    while (!discardedInFlight_.empty() && context_.waitFor(discardedInFlight_.front(), 0)) {
        discardedInFlight_.pop_front();
    }
    return discardedInFlight_.empty();
}

bool RenderJob::mayRenderDiscarded() {
    return discardedLanded();
}

bool RenderJob::outputSettled() {
    if (auto r = drain(false); !r) {
        fail(r.error().message);
        return true;
    }
    if ((ring_ && ring_->inFlight() > 0) || (aovRing_ && aovRing_->inFlight() > 0)) {
        return false;
    }
    std::lock_guard lock(mutex_);
    return hashQueue_.empty() && !hashing_ && (!error_.empty() || (queue_.empty() && written_ >= handedToEncoders_));
}

// ADR-3274: the rule for starting a render in a process that has lost GPU work. The window's own lost frame ends nothing:
// the render goes ahead in smaller pieces, once the GPU has shown it still runs this process's work. A render's own lost
// piece ends rendering here: macOS ignores a process after a second one, and the window is this process's too. A fresh
// process starts clean, which is how a supervised sequence goes on (ADR-2701).
Result<void> RenderJob::mayStart() {
    if (context_.underPressure() && (context_.renderAborts() > 0 || !context_.stillRuns())) {
        refusal_ = RenderRefusal{RenderRefusal::Kind::NeedsRestart,
                                 "macOS stopped GPU work of this AV Gen, so it cannot render until it is restarted",
                                 "save the project and restart AV Gen, then render again; if the render before this one was "
                                 "stopped, " + suggestLighterRender(settings_)};
        return avgen::fail("{}", refusal_->message);
    }
    if (context_.underPressure()) {
        log::warn("render: macOS stopped {} window frame(s) in this session; rendering in smaller pieces",
                  context_.windowAborts());
    }
    std::uint64_t memory = 0;
    if (const long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE); pages > 0 && size > 0) {
        memory = static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(size);
    }
    refusal_ = refuseRenderSize(settings_, context_.capabilities().limits.maxTextureDimension2D, memory);
    if (refusal_) {
        return avgen::fail("{}; {}", refusal_->message, refusal_->hint);
    }
    return {};
}

void RenderJob::noteStopped() {
    if (!refusal_) {
        refusal_ = RenderRefusal{RenderRefusal::Kind::Stopped,
                                 fmt::format("macOS stopped a piece of this render at {} because it held the GPU too long",
                                             describeRenderSize(settings_)),
                                 fmt::format("save the project and restart AV Gen before rendering again, then {}",
                                             suggestLighterRender(settings_))};
    }
}

Result<void> RenderJob::frameWentThrough(const rendering::SceneRenderer& renderer) {
    if (renderer.stoppedWork().empty()) {
        return {};
    }
    if (renderer.stoppedTooHeavy()) {
        refusal_ = RenderRefusal{RenderRefusal::Kind::TooHeavy,
                                 fmt::format("one step of this scene is too heavy to render at {}: {}", describeRenderSize(settings_),
                                             renderer.stoppedWork()),
                                 suggestLighterRender(settings_) + ", or lighten the scene"};
        return avgen::fail("{}; {}", refusal_->message, refusal_->hint);
    }
    noteStopped();
    return avgen::fail("the GPU did not run the frame's commands: {}", renderer.stoppedWork());
}

Result<void> RenderJob::startSetup() {
    abortsBefore_ = context_.renderAborts();
    errors_ = gpu::ErrorWindow(context_.errors()); // ADR-3274: this render's, whatever the process saw before it
    if (engine_ == nullptr || engine_->mode() != EngineMode::Offline) {
        return avgen::fail("render job needs an offline engine");
    }
    if (auto r = settings_.validate(); !r) {
        return r;
    }
    // ADR-3500: a project from someone else, rendered without having been open here.
    engine_->tryShaders([this](const shaders::ShaderLayer& layer) {
        const rendering::ShaderProbeResult r = rendering::probeShaderLayer(context_, shaders_, layer, rendering::arrivedProbe());
        return r.passed ? std::string() : r.summary;
    });
    output_ = settings_.outputPath.is_absolute() ? settings_.outputPath : (baseDir_ / settings_.outputPath);
    output_ = output_.lexically_normal();
    if (auto may = engine_->mayWriteInProject(output_); !may) {
        return may;
    }
    if (settings_.outputPath.empty()) {
        return avgen::fail("render output path is empty");
    }
    if (auto r = mayStart(); !r) {
        return r;
    }
    sliceBook_->changed(); // ADR-3386: another job's costs are of another moment, and a new renderer cannot see that
    sliceBook_->newRender(); // each pass may have one slow band forgiven again
    if (!settings_.take.empty()) { // ADR-3340
        if (!settings_.camera.film() || settings_.resume || windowed()) {
            return avgen::fail("a take is rendered whole, through the film's own camera");
        }
        auto taken = TakeRender::open(settings_.take, settings_.fps);
        if (!taken) {
            return std::unexpected(taken.error());
        }
        take_ = std::move(*taken);
        end_ = settings_.endSeconds < 0.0 ? take_->length() : std::min(settings_.endSeconds, take_->length());
        if (!(end_ > settings_.startSeconds)) {
            return avgen::fail("the range starts after the take ends ({:.1f}s)", take_->length());
        }
        settings_.endSeconds = end_;
        history_ = RenderHistory::Play; // a take's frame is the take played up to it (ADR-3339)
    } else {
        end_ = settings_.resolvedEnd(engine_->durationSeconds(), engine_->timeline().durationSeconds());
    }
    total_ = settings_.frameCount(end_);
    if (settings_.resume) { // ADR-2701: go on where the folder stops
        auto first = settings_.resumeInto(output_, end_);
        if (!first) {
            return std::unexpected(first.error());
        }
        if (*first == total_) {
            return avgen::fail("--resume: all {} frame(s) of the range are in {}; nothing to render", total_, output_.string());
        }
        total_ = settings_.frameCount(end_);
        if (*first > 0) {
            log::info("render: --resume: {} frame(s) already in {}; starting at frame {} ({:.4f}s)", *first, output_.string(),
                      *first, settings_.startSeconds);
        }
    }

    // ADR-186: the distance reductions this render is under. Told to the *engine*, not the
    // renderer, because two of the three live in the simulation rather than in a pass -- the rig
    // pose rate and the entity world's behaviour bands -- and the third reads the scene the engine
    // hands over. This is the same lesson ADR-147 taught about the tier: a policy set on the
    // interactive side only is a policy the deliverable never gets.
    {
        const scene::DetailLimits resolved = settings_.resolvedLimits();
        engine_->setDetailLimits(resolved);
        if (resolved.anyLifted()) {
            log::info("render: lifting live detail limits -- procedural distance cull {}, LOD rungs "
                      "{}, rig pose rate {}, entity behavior bands {}",
                      resolved.proceduralDistanceCull ? "kept" : "off",
                      resolved.proceduralLodRungs ? "kept" : "off",
                      resolved.rigDistanceRate ? "kept" : "off",
                      resolved.entityDistanceCull ? "kept" : "off");
        }
    }

    // ADR-2239: every seek this job makes -- the warm-up's, the history's, the range's -- replays on the grid the job
    // plays at, so a range that starts mid-film lands where a render from zero stands at that frame: the routes'
    // chains, the entities and the signal pipeline all integrate per step, and a 60 Hz replay ahead of a 30 fps play
    // landed an attack/decay route up to an LSB off (Integration Lab e01, bit-exact at --fps 60).
    engine_->setSeekFrameRate(settings_.fps);
    engine_->setReplayControl(&replay_.control());
    if (windowed()) { // ADR-3352: before the first seek, the warm-up's
        engine_->setReplayWindow(replayWindow_);
        log::warn("this frame is {:.0f} seconds in, so it was drawn from the last {:.0f} seconds only: its particles look "
                  "right but are not the exact ones, and characters or anything else that builds up over time may differ. "
                  "Render a range for exact frames.",
                  settings_.startSeconds, replayWindow_);
    }

    if (!isSequence(settings_.output) && settings_.muxAudio && !take_) { // ADR-3241
        if (auto r = contactSounds_.begin(*engine_, settings_.fps, end_); !r) {
            return r;
        }
    }

    // ADR-2231: the camera this render looks through, set before the warm-up and the history so every frame the job
    // draws -- the ones it keeps and the ones it discards -- is through it. Film (the default) changes nothing.
    if (!settings_.camera.film()) {
        if (auto r = engine_->pinCamera(settings_.camera, settings_.startSeconds,
                                  settings_.endSeconds - settings_.startSeconds); !r) {
            return r;
        }
        log::info("render: through {}", describeRenderCamera(settings_.camera));
    }

    return {};
}

Result<void> RenderJob::startRenderer() {
    // ADR-398. The warm-up above is a PIPELINE warm-up on a throwaway renderer, for a 1-LSB Metal
    // effect; it is not a history warm-up and the two should not be confused. But it drives the
    // real engine to get a scene to render, and `Engine::update` consumes the one-shot
    // `exposureReset` -- so the first frame this job actually ships used to see it already false,
    // and the meter opened the render on whatever the throwaway frame had left behind. Today's
    // `seekSeconds` sets the flag again, and today's job is saved anyway because that throwaway
    // renderer is default-constructed and meters nothing; neither of those is a reason to leave a
    // one-shot being consumed by a frame nobody keeps.
    engine_->resetCameraState();
    renderer_ = std::make_unique<rendering::SceneRenderer>(context_, shaders_);
    if (auto r = renderer_->init(); !r) {
        return r;
    }
    return startRendererSetup();
}

// The renderer's settings for this deliverable, after its init.
std::uint32_t RenderJob::foreseenFeatures() const {
    std::vector<std::string> driven;
    for (const params::ModRoute& route : engine_->modulator().routes()) {
        if (route.enabled) {
            driven.push_back(route.target);
        }
    }
    for (const params::Track& track : engine_->timeline().tracks()) {
        if (track.enabled) {
            driven.push_back(track.target);
        }
    }
    for (const params::Cue& cue : engine_->timeline().cues()) {
        if (const params::Preset* preset = engine_->presets().find(cue.preset)) {
            for (const auto& [path, value] : preset->values) {
                driven.push_back(path);
            }
        }
    }
    return rendering::foreseenLitFeatures(engine_->scene(), engine_->effects(), driven);
}

Result<void> RenderJob::startRendererSetup() {
    // ADR-2255: this renderer draws an offline deliverable, so it may be handed a traced frame (a hybrid job). It
    // changes nothing unless one is.
    renderer_->slicer().adoptBook(*sliceBook_);
    renderer_->setOfflineDeliverable(true);
    renderer_->setSplitSubmissions(true); // ADR-2445: no one command buffer carries a whole heavy frame
    renderer_->setForeseenLitFeatures(foreseenFeatures()); // headless and Studio renders alike
    // ADR-147 / §5.9: the tier the deliverable is rendered at. Without this the job ran at
    // whatever the renderer defaults to -- Realtime -- and a batch frame came out byte-identical
    // to an interactive one, so every promise the Offline tier makes (no temporal shortcut, no
    // representation or shading shortcut, full-resolution auxiliary passes) was stated in the tier
    // table and not kept by the path that produces the output anyone ships.
    // ADR-521: ADR-360's warm-up, on the renderer that actually produces the output. Clamped by
    // the renderer itself (kMaxWarmUpFrames); asking for more cannot buy anything.
    renderer_->setParticleWarmUpFrames(settings_.particleWarmUpFrames);
    // ADR-1931: the temporal ring's stride is anchored to the timeline's frame, which a fixed-step render knows.
    renderer_->setTimelineFrameRate(settings_.fps);
    // ADR-1812: material programs compiled before the frame that first needs them -- Blocking, so every frame of the
    // render is drawn compiled and the sequence stays a pure function of the timeline. AVGEN_RENDER_INTERPRETED=1 is
    // the measurement arm that keeps the interpreter (the picture before ADR-1812).
    {
        const char* interpreted = std::getenv("AVGEN_RENDER_INTERPRETED");
        renderer_->setCompiledMaterials(interpreted != nullptr && std::string(interpreted) == "1"
                                            ? rendering::CompiledMaterialsMode::Off
                                            : rendering::CompiledMaterialsMode::Blocking);
    }
    renderer_->simulation().setCheckpointBudget(settings_.simCheckpointMb * 1024ull * 1024ull); // ADR-1119
    {
        rendering::QualityTier tier = rendering::QualityTier::Offline;
        if (!rendering::qualityTierFromName(settings_.tier, tier)) {
            return std::unexpected(Error{fmt::format(
                "render: unknown tier '{}' (preview|realtime|high|offline)", settings_.tier)});
        }
        renderer_->setQuality(tier);
    }
    // ADR-212: supersampling. **Before the resize**, and after the tier, because `resize()` is what
    // consumes `renderScale` -- it sizes the HDR target to `output * renderScale` -- and
    // `setQuality(tier)` replaces the whole settings object. Set it after the resize and the log
    // line says 2.00x while the target is still the output size: the first version of this did
    // exactly that and produced a byte-identical sequence hash, which is the only reason it was
    // caught (ADR-182 -- a probe must prove it established the state it measures).
    if (settings_.supersample > 1.0f) {
        rendering::QualitySettings quality = renderer_->qualitySettings();
        quality.renderScale = std::min(settings_.supersample, 2.0f);
        renderer_->setQualitySettings(quality);
    }
    if (auto r = renderer_->resize(settings_.width, settings_.height); !r) {
        return r;
    }
    // ADR-917: what the post chain does with this deliverable's size, said once. `stats().height`
    // is the scene target's height after `resize`, which is the chain's -- supersample included.
    log::info("render: {}", scene::describePostScale(engine_->scene().post, renderer_->stats().height));
    // Quality arms, applied before the pass toggles because an arm sets a policy field and a
    // toggle removes a pass from whatever policy chose.
    if (!settings_.qualityArms.empty()) {
        rendering::QualitySettings quality = renderer_->qualitySettings();
        std::istringstream stream(settings_.qualityArms);
        std::string name;
        std::string applied;
        while (std::getline(stream, name, ',')) {
            const auto begin = name.find_first_not_of(" \t");
            const auto end = name.find_last_not_of(" \t");
            if (begin == std::string::npos) {
                continue;
            }
            name = name.substr(begin, end - begin + 1);
            if (!rendering::SceneRenderer::setQualityArm(quality, name)) {
                return std::unexpected(Error{fmt::format(
                    "render: unknown quality arm '{}' (one of: {})", name,
                    rendering::SceneRenderer::qualityArmNames())});
            }
            applied += applied.empty() ? name : ", " + name;
        }
        renderer_->setQualitySettings(quality);
        log::warn("render: this is a DIAGNOSTIC render -- quality arm(s): {}", applied);
    }
    // ADR-2206: a render draws Full unless its request names Draft. Draft is applied after the tier and the arms
    // (its ceilings sit on whatever they chose) and is logged as what it is: a look-see, not a final.
    if (settings_.view == rendering::ViewMode::Draft) {
        // the project's editor.draft block (ADR-2203): a Draft render is the editor's Draft view of the project
        renderer_->setDraft(rendering::DraftRequest{rendering::ViewMode::Draft, engine_->editorDraft().features});
        log::warn("render: DRAFT view -- not a final; heavy features draw their declared treatments (ADR-2200)");
    } else if (renderer_->viewMode() != rendering::ViewMode::Full) {
        // ADR-2200 invariant 1, checked where a render starts: a Full render on a renderer in Draft is a defect.
        return std::unexpected(Error{"render: a Full render was asked for and the renderer is in Draft"});
    }
    // The diagnostic arms, which used to stop at the interactive renderer (ADR-182). Applied after
    // the tier, because a tier is a policy and this is a removal from whatever policy chose.
    if (!settings_.disablePasses.empty()) {
        rendering::SceneRenderer::PassToggles toggles = renderer_->passToggles();
        std::istringstream stream(settings_.disablePasses);
        std::string name;
        std::vector<std::string> applied;
        while (std::getline(stream, name, ',')) {
            const auto begin = name.find_first_not_of(" \t");
            const auto end = name.find_last_not_of(" \t");
            if (begin == std::string::npos) {
                continue;
            }
            name = name.substr(begin, end - begin + 1);
            if (!rendering::SceneRenderer::setPassArm(toggles, name, false)) {
                return std::unexpected(Error{fmt::format(
                    "render: unknown phase '{}' to disable (one of: {})", name,
                    rendering::SceneRenderer::passArmNames())});
            }
            applied.push_back(name);
        }
        renderer_->setPassToggles(toggles);
        std::string list;
        for (const std::string& a : applied) {
            list += list.empty() ? a : ", " + a;
        }
        // Loud, because this frame is not the deliverable and a sequence that quietly came out
        // without its water is the kind of file somebody ships.
        log::warn("render: this is a DIAGNOSTIC render -- phase(s) disabled: {}", list);
    }
    return {};
}

// The rest of the renderer's set-up: the composition, the targets, the readback rings, the AOVs and the output.
Result<void> RenderJob::startOutputs() {
    compositor_ = std::make_unique<rendering::CompositionRenderer>(context_, shaders_);
    if (auto r = compositor_->init(); !r) {
        return r;
    }
    compositor_->setTimeline(&renderer_->timeline());
    compositor_->setInputProvider([this] {
        return rendering::CompositionRenderer::Input{&engine_->layers(),
                                                     engine_->timelineClock().seconds};
    });
    renderer_->setOverlay(compositor_.get());
    if (!engine_->layers().empty() && settings_.output == RenderOutput::ExrSequence) {
        // Worth saying out loud rather than shipping a sequence somebody discovers is missing its
        // captions in a grade. EXR carries the scene-linear image from *before* the tone map, and
        // the composition is display-referred and drawn after it (ADR-083).
        log::warn("render: EXR output is the scene-linear image before tone mapping; the {} "
                  "composition layer(s) are display-referred and will not appear in it",
                  engine_->layers().size());
    }
    {
        wgpu::TextureDescriptor desc{};
        desc.label = "render-job-ldr";
        desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {settings_.width, settings_.height, 1};
        desc.format = wgpu::TextureFormat::RGBA8Unorm;
        ldr_ = context_.device().CreateTexture(&desc);
        if (ldr_ == nullptr) {
            return avgen::fail("cannot create the {}x{} render target", settings_.width, settings_.height);
        }
        ldrView_ = ldr_.CreateView();
    }
    ring_ = std::make_unique<gpu::ReadbackRing>(context_, 3);

    // ADR-277: the post chain's own intermediates. Resolved here, as the AOVs are, so an
    // unwritable directory fails at start() rather than after the first frame.
    if (!settings_.postStages.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(settings_.postStages, ec);
        if (ec) {
            return avgen::fail("cannot create '{}' for post stages: {}", settings_.postStages.string(),
                               ec.message());
        }
        log::warn("render: --post-stages is a DIAGNOSTIC -- every stage is read back synchronously, "
                  "so this run's frame timings mean nothing. Writing to '{}'",
                  settings_.postStages.string());
    }

    // ADR-242: AOV export. The auxiliary targets have been written every frame since ADR-035 and
    // nothing outside a debug view has ever read them; this is the consumer. Resolved here rather
    // than per frame so an unknown name fails at `start()` and not two hours into a sequence.
    if (auto list = settings_.aovList(); !list) {
        return std::unexpected(list.error());
    } else if (!list->empty()) {
        using Format = gpu::ReadbackRing::Format;
        for (const std::string& name : *list) {
            AovSource src;
            src.name = name;
            if (name == "normal") {
                // One target, so one readback: roughness travels with the normal rather than
                // costing a second copy to write the same bytes twice. It is oct-encoded on the
                // GPU and decoded on the way to the file -- see `decodeNormalRoughness`.
                src.texture = &renderer_->normalRoughnessTexture();
                src.format = Format::Rgba16Float;
                src.decodeNormal = true;
            } else if (name == "emission") {
                src.texture = &renderer_->emissionTexture();
                src.format = Format::Rgba16Float;
            } else if (name == "depth") {
                src.texture = &renderer_->linearDepthTexture();
                src.format = Format::R32Float;
                src.half = false; // metres against a far plane; a half would quantise it
            } else if (name == "velocity") {
                src.texture = &renderer_->velocityTexture();
                src.format = Format::Rg16Float;
            } else if (name == "id") {
                src.texture = &renderer_->identifierTexture();
                src.format = Format::R32Uint;
                src.half = false; // an identifier is an integer; half is exact only to 2048
            } else if (name == "shadow") {
                // ADR-255. The only AOV whose target is not written unless somebody asks: at the
                // `high` and `offline` tiers no shadow mask is built at all, because the lit pass
                // computes the term per pixel inline. So the request turns a dedicated
                // full-resolution pass on, and the pass is NOT consumed by the lit pass -- the
                // shaded frame is byte-for-byte what it would have been without `--aov shadow`.
                //
                // **The refusal that makes the file mean something.** A scene with no directional
                // light has no shadow-map term, so the mask would be a plane of 1.0: a valid EXR,
                // of the right size, in the right format, containing a constant. ADR-242 refused
                // exactly this shape once already and ADR-255 asks for it again here.
                if (const scene::Composition* comp = engine_->composition()) {
                    if (auto r = shadowAovPreconditions(comp->scene(), settings_.disablePasses); !r) {
                        return r;
                    }
                }
                renderer_->shadowMask().setExportRequested(true);
                src.texture = &renderer_->shadowTexture();
                src.format = Format::Rgba16Float;
            } else {
                return avgen::fail("render: unhandled aov '{}'", name); // aovList() validates
            }
            aovs_.push_back(std::move(src));
        }
        // One slot per AOV, so a frame's copies are all in flight at once and -- because the ring
        // hands slots out in order -- each slot sees the same format every frame instead of
        // resizing its staging buffer as the formats rotate past it.
        aovRing_ = std::make_unique<gpu::ReadbackRing>(
            context_, static_cast<std::uint32_t>(std::max<std::size_t>(3, aovs_.size())));
        aovDir_ = isSequence(settings_.output) ? output_ : output_.parent_path();
        std::error_code aovEc;
        std::filesystem::create_directories(aovDir_, aovEc);
        if (aovEc) {
            return avgen::fail("cannot create '{}' for AOVs: {}", aovDir_.string(), aovEc.message());
        }
        log::info("render: exporting {} AOV(s) beside the frames: {}", aovs_.size(), settings_.aovs);
        // ADR-256: the identifier plane is a plane of integers, and an integer is not a name. The
        // run that produced it writes what they mean, beside them, so the mapping cannot disagree
        // with the frames it describes -- which a hand-maintained list of ids silently would, the
        // first time the scene gained an object.
        bool wantsId = false;
        for (const AovSource& a : aovs_) {
            wantsId = wantsId || a.name == "id";
        }
        if (wantsId) {
            if (const scene::Composition* comp = engine_->composition()) {
                materialManifest_ = materialManifest(comp->scene()).dump(2);
                // 113's final read (2): an exclusive temp and a rename, never through a link in the output folder
                if (auto w = api::writeFileAtomic(aovDir_ / "materials.json", materialManifest_ + "\n"); !w) {
                    return avgen::fail("cannot write '{}'", (aovDir_ / "materials.json").string());
                }
                log::info("render: wrote materials.json ({} object(s)) beside the id AOV",
                          comp->scene().entities.size() + comp->scene().procedurals.size() +
                              comp->scene().sdfs.size());
            }
        }
    }
    std::error_code ec;
    if (isSequence(settings_.output)) {
        settings_.normalisePattern();
        std::filesystem::create_directories(output_, ec);
        if (ec) {
            return avgen::fail("cannot create '{}': {}", output_.string(), ec.message());
        }
    } else {
        std::filesystem::create_directories(output_.parent_path(), ec);
        assets::VideoSettings vs;
        vs.width = settings_.width;
        vs.height = settings_.height;
        vs.fps = settings_.fps;
        vs.codec = settings_.codec;
        vs.backend = settings_.backend;
        vs.quality = settings_.quality;
        if (settings_.muxAudio && take_) {
            static std::atomic<unsigned> serial{0};
            std::error_code tempEc;
            const std::filesystem::path wav = std::filesystem::temp_directory_path(tempEc) /
                                              fmt::format("avgen-take-audio-{}-{}.wav", ::getpid(), serial++);
            auto made = take_->writeSound(engine_->audioFile().get(), settings_.takeOffsetMs, wav);
            if (!made) {
                return std::unexpected(made.error());
            }
            if (*made) {
                videoAudio_ = RenderAudio::adopt(wav);
                vs.audio = wav;
                vs.audioOffsetSeconds = settings_.startSeconds;
            }
        } else if (settings_.muxAudio) {
            auto sounds = contactSounds_.take(); // ADR-3241
            if (!sounds) {
                return std::unexpected(sounds.error());
            }
            auto audio = RenderAudio::of(*engine_, sounds->get()); // ADR-3240
            if (!audio) {
                return std::unexpected(audio.error());
            }
            videoAudio_ = std::move(*audio);
            vs.audio = videoAudio_.file();
            vs.audioOffsetSeconds = settings_.startSeconds;
        }
        auto writer = assets::openVideoWriter(output_, vs);
        if (!writer) {
            return std::unexpected(writer.error());
        }
        video_ = std::move(*writer);
    }

    framesFolder_.follow(framesFolder());

    // ADR-2393: a system whose standing spawns per lifetime exceed its pool overwrites its oldest live particles. It
    // renders (the Particle VFX Lab's `saturated` does this on purpose); the render says so, by name.
    for (const scene::ParticleSystem& s : engine_->scene().particles) {
        if (s.enabled) {
            if (const std::string warning = scene::particleRingBudgetWarning(s); !warning.empty()) {
                log::warn("render: {}", warning);
            }
        }
    }

    return {};
}

Result<void> RenderJob::startPosition() {
    // Position the offline engine at the start of the range -- or, with a temporal history to fill, that many frames
    // before it (ADR-1932): the pre-roll leaves the clock and the engine exactly where a plain start would, one frame
    // short of the range, with the ring full.
    clock_ = std::make_unique<FixedStepClock>(settings_.fps);
    pictureChange_ = api::PictureChangeMeter(settings_.fps);
    if (history_ == RenderHistory::Play && playHistoryFrames() > 0) {
        // ADR-2159: play from (near) 0 and discard up to the range in `step()`. This subsumes the temporal pre-roll:
        // the whole history is rendered, not only the ring's length of it.
        historyTotal_ = playHistoryFrames();
        clock_->restartAt(frameInstant(playStartSeconds(), settings_.fps, 0));
        engine_->seekSeconds(playStartSeconds());
        log::info("render: history play -- {} frame(s) from {:.3f}s rendered and discarded before {:.3f}s",
                  historyTotal_, playStartSeconds(), settings_.startSeconds);
    } else {
        auto preRolled = temporalPreRoll();
        if (!preRolled) {
            return std::unexpected(preRolled.error());
        }
        if (*preRolled == 0) {
            clock_->restartAt(frameInstant(settings_.startSeconds, settings_.fps, 0));
            engine_->seekSeconds(settings_.startSeconds);
        }
    }

    return replay_.control().stop ? Result<void>(avgen::fail("render: canceled")) : Result<void>{};
}

void RenderJob::startEncoders() {
    int threads = settings_.encoderThreads;
    if (threads <= 0) {
        threads = static_cast<int>(std::thread::hardware_concurrency()) - 1;
    }
    threads = std::clamp(threads, 1, 16);
    if (settings_.output == RenderOutput::Video) {
        threads = 1; // the writer is sequential
    }
    queueLimit_ = static_cast<std::size_t>(threads) * 2;
    for (int i = 0; i < threads; ++i) {
        encoders_.emplace_back([this] { encoderLoop(); });
    }
    frameHashes_.reserve(total_); // the hasher appends while the job's owner may look at a frame's own
    hasher_ = std::thread([this] { hasherLoop(); });
    startedAt_ = std::chrono::steady_clock::now();
    started_ = true;
    log::info("render: {} frames {}x{} @ {} fps, {:.3f}s..{:.3f}s -> {} ({}, {} encoder thread(s), {} readback slots)",
              total_, settings_.width, settings_.height, settings_.fps, settings_.startSeconds, end_, output_.string(),
              renderOutputName(settings_.output), threads, ring_->slots());
}

// ADR-251: bring a supersampled HDR frame down to the output size.
//
// A box average over each output pixel's block of source pixels. Radiance is the ONE thing an
// average is correct for -- ADR-242 refuses AOVs under supersampling precisely because averaging two
// normals is not a normal, averaging two identifiers is a third object, and averaging two depths
// across a silhouette is a surface that is not there. None of that applies to light: the mean of the
// radiance arriving over a pixel's footprint IS the radiance of that pixel, which is what
// supersampling was doing for the LDR path on the GPU all along.
//
// On the CPU because there is no pass to put it in -- the EXR path is a copy, not a draw -- and
// because ADR-212 has already established that an offline render may spend pixels. It runs once per
// frame on the readback thread, not on the GPU's critical path.
//
// A non-integer ratio is not resolved and not silently approximated: the frame is left alone and the
// caller writes what the renderer produced, because a half-pixel box is a different filter and
// guessing which one is how a wrong image ships looking right.
void RenderJob::resolveToOutput(gpu::ImageF& image) {
    if (image.rgba.empty() || image.width == settings_.width) {
        return;
    }
    if (image.width < settings_.width || image.height < settings_.height ||
        image.width % settings_.width != 0 || image.height % settings_.height != 0) {
        log::warn("render: a {}x{} HDR frame does not resolve evenly to {}x{}; writing it unresolved",
                  image.width, image.height, settings_.width, settings_.height);
        return;
    }
    const std::uint32_t bx = image.width / settings_.width;
    const std::uint32_t by = image.height / settings_.height;
    const float inv = 1.0f / static_cast<float>(bx * by);
    gpu::ImageF out;
    out.width = settings_.width;
    out.height = settings_.height;
    out.rgba.resize(static_cast<std::size_t>(out.width) * out.height * 4);
    for (std::uint32_t y = 0; y < out.height; ++y) {
        for (std::uint32_t x = 0; x < out.width; ++x) {
            float acc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            for (std::uint32_t sy = 0; sy < by; ++sy) {
                const float* row = image.pixel(x * bx, y * by + sy);
                for (std::uint32_t sx = 0; sx < bx; ++sx) {
                    for (int c = 0; c < 4; ++c) {
                        acc[c] += row[sx * 4 + c];
                    }
                }
            }
            float* dst = out.rgba.data() + (static_cast<std::size_t>(y) * out.width + x) * 4;
            for (int c = 0; c < 4; ++c) {
                dst[c] = acc[c] * inv;
            }
        }
    }
    image = std::move(out);
}

void RenderJob::decodeNormalRoughness(gpu::ImageF& image) {
    // The inverse of `octEncode`, matching shaders/common.wgsl line for line. Done here rather than
    // in a shader because there is no pass to put it in: the export is a copy, not a draw, and a
    // whole render pipeline to move four floats per pixel would cost more than it saves.
    for (std::size_t i = 0; i + 3 < image.rgba.size(); i += 4) {
        const float ex = image.rgba[i];
        const float ey = image.rgba[i + 1];
        const float roughness = image.rgba[i + 2];
        float x = ex;
        float y = ey;
        const float z = 1.0f - std::abs(ex) - std::abs(ey);
        if (z < 0.0f) {
            const float sx = x >= 0.0f ? 1.0f : -1.0f;
            const float sy = y >= 0.0f ? 1.0f : -1.0f;
            const float nx = (1.0f - std::abs(y)) * sx;
            const float ny = (1.0f - std::abs(x)) * sy;
            x = nx;
            y = ny;
        }
        const float len = std::sqrt(x * x + y * y + z * z);
        // A texel no geometry wrote is (0,0,0,0), which decodes to a length of exactly one in z --
        // a normal pointing at the camera, everywhere there is sky. Left as zero instead, because
        // a matte of "where is there a surface" is half of what this pass is for.
        const bool empty = ex == 0.0f && ey == 0.0f && roughness == 0.0f;
        if (empty || len < 1e-6f) {
            image.rgba[i] = image.rgba[i + 1] = image.rgba[i + 2] = 0.0f;
            image.rgba[i + 3] = 0.0f;
            continue;
        }
        image.rgba[i] = x / len;
        image.rgba[i + 1] = y / len;
        image.rgba[i + 2] = z / len;
        image.rgba[i + 3] = roughness;
    }
}

std::filesystem::path RenderJob::framesFolder() const {
    const std::filesystem::path made = isSequence(settings_.output) ? output_ : output_.parent_path();
    const std::filesystem::path moved = framesFolder_.movedTo();
    return moved.empty() || inTrash(moved) || moved.filename() != made.filename() ? made : moved;
}

void RenderJob::encoderLoop() {
    for (;;) {
        Pending item;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [&] { return stopEncoders_ || !queue_.empty(); });
            if (queue_.empty()) {
                return; // stopEncoders_ and drained
            }
            item = std::move(queue_.front());
            queue_.pop_front();
        }
        spaceCv_.notify_one();
        Result<void> r;
        if (!item.aov.empty()) {
            // An AOV, whatever the beauty output is -- including a video, where the frame itself
            // has no file. `written_` counts it like any other unit of work, so a progress bar
            // that reaches the end still means the work is done.
            r = assets::writeExr(settings_.aovFile(framesFolder(), item.index, item.aov), item.imageF.width,
                                 item.imageF.height, item.imageF.rgba, item.aovHalf);
            if (!r) {
                fail(fmt::format("frame {} aov {}: {}", item.index, item.aov, r.error().message));
                cancelled_ = true;
            }
            std::lock_guard lock(mutex_);
            ++written_;
            continue;
        }
        if (settings_.output == RenderOutput::PngSequence) {
            r = assets::writePng(settings_.frameFile(framesFolder(), item.index), item.image.width, item.image.height,
                                 item.image.rgba);
        } else if (settings_.output == RenderOutput::ExrSequence) {
            r = assets::writeExr(settings_.frameFile(framesFolder(), item.index), item.imageF.width, item.imageF.height,
                                 item.imageF.rgba, true);
        } else {
            r = video_->writeFrame(item.image.rgba);
        }
        if (!r) {
            fail(fmt::format("frame {}: {}", item.index, r.error().message));
            cancelled_ = true;
        }
        std::lock_guard lock(mutex_);
        ++written_;
    }
}

// ADR-277: every intermediate the post chain rendered for the frame just submitted, as its own
// scene-linear EXR, plus a manifest naming them with the structural numbers a person would
// otherwise have to open a file to get (ADR-170 prefers those over milliseconds).
//
// The capture handles alias transient-pool entries. `SceneRenderer::render` has already called
// `pool_->endFrame()`, which RETURNS them to the pool rather than destroying them, so their
// contents are the frame's until the next render reuses a slot. That is why this runs here and
// not at the end of the job, and it is the same window `test_post_artifact_forensics_gpu.cpp`
// reads in.
Result<void> RenderJob::writePostStages() {
    const rendering::PostCapture capture = renderer_->post().takeCapture();
    nlohmann::json manifest;
    manifest["format"] = "avgen-post-stages";
    manifest["version"] = 1;
    manifest["frame"] = rendered_;
    manifest["output"] = {{"width", settings_.width}, {"height", settings_.height}};
    manifest["exposure"] = {{"scale", renderer_->stats().post.exposureScale},
                            {"ev100", renderer_->stats().post.exposureEv100},
                            {"meteredLuminance", renderer_->stats().post.meteredLuminance}};
    nlohmann::json stages = nlohmann::json::array();
    for (const rendering::PostCaptureStage& stage : capture.stages) {
        auto image = gpu::readTextureF16(context_, stage.texture.texture, stage.texture.width, stage.texture.height);
        if (!image) {
            return std::unexpected(image.error());
        }
        // '/' is a directory separator and a stage name is "bloom/down3"; the file is flat so the
        // manifest and the listing sort together.
        std::string file = stage.name;
        std::replace(file.begin(), file.end(), '/', '-');
        file = fmt::format("frame_{:06d}.{}.exr", rendered_, file);
        if (auto r = assets::writeExr(settings_.postStages / file, image->width, image->height, image->rgba);
            !r) {
            return r;
        }
        double total = 0.0;
        float peak = 0.0f;
        const std::size_t count = static_cast<std::size_t>(image->width) * image->height;
        for (std::size_t i = 0; i < count; ++i) {
            const float* px = image->rgba.data() + i * 4;
            const float lum = 0.2126f * px[0] + 0.7152f * px[1] + 0.0722f * px[2];
            peak = std::max(peak, lum);
            total += static_cast<double>(lum);
        }
        stages.push_back({{"name", stage.name},
                          {"file", file},
                          {"width", image->width},
                          {"height", image->height},
                          {"peakLuminance", peak},
                          {"meanLuminance", count == 0 ? 0.0 : total / static_cast<double>(count)}});
    }
    manifest["stages"] = std::move(stages);
    const std::filesystem::path path = settings_.postStages / fmt::format("frame_{:06d}.stages.json", rendered_);
    if (auto w = api::writeFileAtomic(path, manifest.dump(1)); !w) { // 113's final read (2)
        return avgen::fail("cannot write '{}'", path.string());
    }
    log::info("render: wrote {} post stage(s) for frame {} to '{}'", capture.stages.size(), rendered_,
              settings_.postStages.string());
    return {};
}

// ADR-1932. ADR-410 specified this pre-roll and it was never built: `render_job.cpp`'s only warm-up was the pipeline one
// above, so a render of `--range 60:90` opened on an empty ring, and a slit scan or an echo started from nothing at
// 60 s where a full render had seconds of history. The bound is the ring the settings at the range's start ask for
// (layers x stride), clamped to the frames that exist before the start. The frames are rendered on the real renderer
// -- history is what is being filled -- and nothing is read back or written.
// The planner's answers about when a track emits, from a table instead of a scan. The walk-back asks, for every frame
// it steps over and every exact system, whether a track emits anywhere in the lifetime before it: scanning that
// window with Track::evaluate made the plan cost (frames walked x lifetime frames x systems), billions of evaluates
// on Neon Dreams mid-song (a range at 45.8 s never finished). The table answers each window from a prefix sum: one
// evaluate per frame instant per track, made once. The answers are the scans', with the scan's instants (a window's
// first sample is its start, and the next ones a frame apart): a table is a lattice of instants `phase + j * step`, one
// per distinct phase a window can start on, so a window is a range of one lattice and its samples are the scan's.
struct EmissionIndex {
    struct Lattice {
        double phase = 0.0; // seconds, in [0, step)
        std::int64_t lo = 0;
        std::int64_t hi = 0;
        std::vector<std::uint32_t> prefix; // prefix[i] = the positive samples among j in [lo, lo + i)
    };
    struct PerTrack {
        std::vector<double> positiveKeys; // sorted: a key above 0 is an emission even between two samples
        std::map<long long, Lattice> lattices;
    };
    double step = 1.0 / 30.0;
    std::map<const params::Track*, PerTrack> tracks;

    PerTrack& of(const params::Track& t) {
        auto it = tracks.find(&t);
        if (it != tracks.end()) {
            return it->second;
        }
        PerTrack& pt = tracks[&t];
        for (const params::Key& k : t.keys) {
            if (k.value[0] > 0.0f) {
                pt.positiveKeys.push_back(k.time);
            }
        }
        std::sort(pt.positiveKeys.begin(), pt.positiveKeys.end());
        return pt;
    }
    // The first positive key in [a, b), or a negative number.
    static double firstKey(const PerTrack& pt, double a, double b) {
        const auto it = std::lower_bound(pt.positiveKeys.begin(), pt.positiveKeys.end(), a);
        return it != pt.positiveKeys.end() && *it < b ? *it : -1.0;
    }
    // The lattice a window starting at `a` (>= 0) samples, and the index of its first sample.
    Lattice& latticeFor(PerTrack& pt, double a, std::int64_t& first) {
        const double q = a / step;
        first = static_cast<std::int64_t>(std::floor(q + 1.0e-6));
        double frac = q - static_cast<double>(first);
        if (frac < 0.0) {
            frac = 0.0;
        }
        const long long key = std::llround(frac * 1.0e9);
        auto it = pt.lattices.find(key);
        if (it == pt.lattices.end()) {
            it = pt.lattices.emplace(key, Lattice{}).first;
            it->second.phase = frac * step;
        }
        return it->second;
    }
    // Makes the lattice cover [j0, j1), padding by half again so a walk that steps one frame at a time does not
    // rebuild the table at every step.
    static void cover(Lattice& lat, const params::Track& t, double step, std::int64_t j0, std::int64_t j1) {
        const auto bit = [&](std::int64_t j) {
            return t.evaluate(lat.phase + static_cast<double>(j) * step)[0] > 0.0f ? 1u : 0u;
        };
        if (lat.prefix.empty()) {
            lat.lo = j0;
            lat.hi = j0;
            lat.prefix.assign(1, 0u);
        }
        if (j0 >= lat.lo && j1 <= lat.hi) {
            return;
        }
        const std::int64_t size = std::max<std::int64_t>(lat.hi - lat.lo, 256);
        const std::int64_t lo = j0 < lat.lo ? std::max<std::int64_t>(0, std::min(j0, lat.lo - size / 2)) : lat.lo;
        const std::int64_t hi = j1 > lat.hi ? std::max(j1, lat.hi + size / 2) : lat.hi;
        std::vector<std::uint32_t> next(static_cast<std::size_t>(hi - lo) + 1, 0u);
        std::int64_t at = lo;
        for (; at < lat.lo; ++at) {
            next[static_cast<std::size_t>(at - lo) + 1] = next[static_cast<std::size_t>(at - lo)] + bit(at);
        }
        for (; at < lat.hi; ++at) {
            const auto i = static_cast<std::size_t>(at - lat.lo);
            next[static_cast<std::size_t>(at - lo) + 1] =
                next[static_cast<std::size_t>(at - lo)] + (lat.prefix[i + 1] - lat.prefix[i]);
        }
        for (; at < hi; ++at) {
            next[static_cast<std::size_t>(at - lo) + 1] = next[static_cast<std::size_t>(at - lo)] + bit(at);
        }
        lat.prefix = std::move(next);
        lat.lo = lo;
        lat.hi = hi;
    }
    // The samples of the scan `for (x = a; x < b; x += step)`: how many there are.
    [[nodiscard]] std::int64_t samples(double a, double b) const {
        return b > a ? static_cast<std::int64_t>(std::ceil((b - a) / step - 1.0e-9)) : 0;
    }
    // Whether the track emits on the frame at `at`: a key within half a frame of it, or a value above 0 there.
    bool onFrame(const params::Track& t, double at) {
        PerTrack& pt = of(t);
        if (firstKey(pt, at - 0.5 * step, at + 0.5 * step) >= 0.0) {
            return true;
        }
        return t.evaluate(at)[0] > 0.0f;
    }
    // The earliest emission in [a, b): a positive key or a positive sample; negative when there is none.
    double earliest(const params::Track& t, double a, double b) {
        a = std::max(0.0, a);
        PerTrack& pt = of(t);
        double best = firstKey(pt, a, b);
        const std::int64_t n = samples(a, b);
        if (n > 0) {
            std::int64_t first = 0;
            Lattice& lat = latticeFor(pt, a, first);
            cover(lat, t, step, first, first + n);
            const auto i0 = static_cast<std::size_t>(first - lat.lo);
            const auto i1 = static_cast<std::size_t>(first + n - lat.lo);
            if (lat.prefix[i1] > lat.prefix[i0]) {
                // the first sample whose prefix passes prefix[i0]
                const auto it = std::upper_bound(lat.prefix.begin() + static_cast<std::ptrdiff_t>(i0),
                                                 lat.prefix.begin() + static_cast<std::ptrdiff_t>(i1) + 1, lat.prefix[i0]);
                const auto j = lat.lo + static_cast<std::int64_t>(it - lat.prefix.begin()) - 1;
                const double x = lat.phase + static_cast<double>(j) * step;
                if (best < 0.0 || x < best) {
                    best = x;
                }
            }
        }
        return best;
    }
    bool within(const params::Track& t, double a, double b) { return earliest(t, a, b) >= 0.0; }
};

double ParticlePreRoll::settleStart(double candidate, double fps) const {
    const double step = 1.0 / fps;
    if (!index) {
        index = std::make_shared<EmissionIndex>();
    }
    index->step = step;
    double s = candidate;
    for (int guard = 0; guard < 100000 && s > 0.0; ++guard) {
        bool moved = false;
        for (const Exact& e : exact) {
            for (const params::Track* t : e.tracks) {
                if (index->onFrame(*t, s)) {
                    s -= step; // never start on an emitting frame
                    moved = true;
                } else if (index->within(*t, s - e.life, s)) {
                    s -= step; // the pool is not provably empty here yet: keep walking back
                    moved = true;
                }
                if (moved) {
                    break;
                }
            }
            if (moved) {
                break;
            }
        }
        if (!moved) {
            return s;
        }
    }
    return std::max(0.0, s);
}

ParticlePreRoll particlePreRoll(Engine& engine, double start, double fps, double window) {
    // ADR-2235 part 2 (R4 E): the particles a render from 0 would have alive at `start`, and from how far back the
    // pre-roll must play for them to be the SAME particles.
    //
    // A system can have live particles at `start` only if it emitted within one lifetime before it. The pre-roll
    // renders the real frames, so timeline bursts and rates are emitted as in a render from 0 (the ADR-360 pool warm-up
    // cannot: it re-runs the simulation against the arriving frame's scene).
    //
    // ADR-2393: a spawn's slot and its seed come from its identity on the timeline (S, the cumulative spawn count the
    // job's CPU pass computes, and its index in the frame), not from the pool's history, so the pre-roll no longer has
    // to start where the pool was empty: every system whose spawn counts the CPU can reproduce is exact from one
    // lifetime back (the walk below, which starts a track-driven system's pre-roll at its run's start, is kept: it is
    // the shortest start from which no exact system emits on the pre-roll's own first tick).
    //
    // What stays statistical, plays one lifetime, and is named in `continuous` (the seam warning): a scatter-anchored
    // swarm (its spawn count depends on the camera) and a system driven by a route the seek's replay cannot rebuild
    // (a control, entity, envelope or random source).
    const scene::Scene& scene = engine.scene();
    ParticlePreRoll out;
    out.index = std::make_shared<EmissionIndex>();
    const double step = 1.0 / fps;
    out.index->step = step;
    for (const scene::ParticleSystem& s : scene.particles) {
        const double life = std::max(0.0f, s.lifetimeMax);
        if (!(life > 0.0)) {
            continue;
        }
        const std::string rateTarget = "particles/" + s.name + "/spawnRate";
        const std::string burstTarget = "particles/" + s.name + "/burst";
        std::vector<const params::Track*> tracks;
        bool provable = true;
        bool rateTracked = false;
        bool burstTracked = false;
        for (const params::Track& track : engine.timeline().tracks()) {
            if (!track.enabled || (track.target != rateTarget && track.target != burstTarget)) {
                continue;
            }
            (track.target == rateTarget ? rateTracked : burstTracked) = true;
            if (track.timeBase != params::TimeBase::Seconds || track.loopLength > 0.0 ||
                track.mode != params::TrackMode::Replace) {
                provable = false; // not a plain function of the second: pre-rolled one lifetime, never walked back
            }
            tracks.push_back(&track);
        }
        // ADR-2393: a route on the rate or the burst is exact when the seek's replay rebuilds it (a pure-in-time source,
        // ADR-2239); one it cannot rebuild keeps the statistical tier, as does a swarm anchored to the scatter (its spawn
        // count depends on where the camera is, which the CPU pass over the earlier frames cannot know).
        bool routed = false;
        bool routesReplay = true;
        for (const params::ModRoute& r : engine.modulator().routes()) {
            if (r.enabled && (r.target == rateTarget || r.target == burstTarget)) {
                routed = true;
                routesReplay = routesReplay && engine.routeReplaysOnSeek(r);
            }
        }
        const bool statistical = s.scatterAnchor.active() || !routesReplay;
        // A value no track drives is standing: it emits on every frame, since the song began.
        const bool standing = s.enabled && ((!rateTracked && s.spawnRate > 0.0f) || (!burstTracked && s.burst > 0.0f));
        // The earliest emission in [a, b): a key with a value above 0 (a one-frame pulse between two samples is still a
        // key), or a frame whose value is above 0. Negative when there is none.
        const auto earliestEmission = [&](double a, double b) {
            double best = -1.0;
            for (const params::Track* t : tracks) {
                const double e = out.index->earliest(*t, a, b);
                if (e >= 0.0 && (best < 0.0 || e < best)) {
                    best = e;
                }
            }
            return best;
        };
        // ADR-2393: with the ring seeded from the spawn, no pool history has to be reproduced -- the slots come from S --
        // so a system the walk below cannot prove empty (standing, routed, a track that is not a plain function of the
        // second, or emitting since the song began) is exact too, from one lifetime (and one frame, so that a particle born
        // on the pre-roll's own first tick, which owes no rate, is long dead at the start). `walkable` is the tier whose
        // pre-roll starts where the timeline proves the pool empty, which spares the CPU pass nothing but is kept: it is
        // the shortest start from which every exact system also has the full render's first-tick motion.
        const bool walkable = provable && !standing && !routed && !statistical;
        const bool live = statistical || standing || routed || !provable || earliestEmission(start - life, start) >= 0.0;
        if (!live) {
            continue;
        }
        out.alive.push_back(s.name);
        double from = start - life; // where the pre-roll must begin for this system
        bool exact = walkable && !(window > 0.0);
        while (exact) {
            const double e = earliestEmission(from - life, from);
            if (e < 0.0) {
                break; // the lifetime before `from` is clear: the pool is empty there in a render from 0 too
            }
            if (e <= 0.0) {
                exact = false; // emitting since the song began: no empty pool to start from
                break;
            }
            from = e;
        }
        if (exact) {
            out.exact.push_back({life, tracks});
        } else {
            from = start - life - (statistical ? 0.0 : step);
            if (statistical) {
                out.continuous.push_back(s.name);
            }
        }
        if (window > 0.0) {
            from = std::max(from, start - window);
        }
        out.frames = std::max(out.frames, static_cast<std::uint64_t>(std::ceil((start - from) * fps - 1.0e-6)));
    }
    if (out.frames > 0 && !out.exact.empty()) {
        // the start every exact system can share (temporalPreRoll settles it again after the ring and cloud terms)
        const double settled = out.settleStart(start - static_cast<double>(out.frames) / fps, fps);
        out.frames = static_cast<std::uint64_t>(std::llround((start - std::max(0.0, settled)) * fps));
    }
    return out;
}

namespace {

// ADR-3441: whether pre-roll frame `i` may converge a missing cloud history. The first frame a mid-film pre-roll draws
// has none only because the pre-roll starts there -- a play-through has one -- so it marches once, as it did; a
// pre-roll that starts at the film's own first frame converges it, as a render from 0 does.
bool preRollConverges(std::uint32_t i, std::uint32_t simFrames, double preStart, double fps) {
    return i != simFrames || (simFrames == 0 && preStart * fps < 0.5);
}

} // namespace

Result<std::uint32_t> RenderJob::temporalPreRoll() {
    // AVGEN_NO_TEMPORAL_PREROLL=1 is the measurement arm: the render before ADR-1932 (as AVGEN_NO_WARMUP is for the
    // pipeline warm-up). It exists so the test can show the pre-roll is what makes a range agree. The user's opt-out
    // is `RenderSettings::preRoll` (`--no-pre-roll`, `preRoll: false`), and it is recorded, never silent.
    if (settings_.startSeconds <= 0.0 || std::getenv("AVGEN_NO_TEMPORAL_PREROLL") != nullptr) {
        return 0u;
    }

    // The settings at the range's start: one engine update there (seek first, so it is the seeked state, as the real
    // first frame will see it).
    {
        FixedStepClock probe(settings_.fps);
        probe.restartAt(frameInstant(settings_.startSeconds, settings_.fps, 0));
        engine_->seekSeconds(settings_.startSeconds);
        const FrameTime t = engine_->tick(probe);
        engine_->setViewport(settings_.width, settings_.height);
        engine_->update(t);
    }
    const scene::TemporalSettings& temporal = engine_->scene().temporal;
    const std::uint64_t ring = static_cast<std::uint64_t>(temporal.ringLayers()) * temporal.captureStride();
    // ADR-2235 (R4 A): the clouds' temporal resolve is a renderer history the ring does not cover -- a range that starts
    // mid-film began with none, so its first second of clouds was a single jittered march (the noise R4 measured on
    // Neon Dreams). Play enough frames for it to converge to within a quarter of a level (Clouds::historyPreRollFrames).
    // The same frames also give motion blur its previous camera (a range's first frame was drawn as a cut).
    const std::uint64_t clouds = engine_->scene().clouds.historyPreRollFrames();
    // ADR-2235 part 2 (R4 E): and the particles alive at the start (particlePreRoll above).
    const ParticlePreRoll live = particlePreRoll(*engine_, settings_.startSeconds, settings_.fps, windowed() ? replayWindow_ : 0.0);
    const std::uint64_t particles = live.frames;
    // ADR-2235 / ADR-2393: a system the render cannot reproduce on the CPU (a scatter-anchored swarm, a route the seek's
    // replay cannot rebuild) still takes its slots by the pool's history, so at the seam between two chunks its particles
    // jump. Said in the job's result (the job warning sink collects warnings), with the systems named.
    if (!live.continuous.empty() && !windowed()) { // a preview joins nothing
        std::string names;
        for (const std::string& n : live.continuous) {
            names += (names.empty() ? "" : ", ") + n;
        }
        seamWarning_ = "continuous particle systems are not seam-exact: " + names;
        log::warn("render: {} (a range starting at {:.3f}s; their particles match a render from 0 statistically, not "
                  "bit for bit)",
                  seamWarning_, settings_.startSeconds);
    }
    if (!settings_.preRoll) {
        preRollSkipped_ = true;
        if (std::max({ring, clouds, particles}) > 0) { // else the pre-roll would have played nothing
            UnplayedHistory lacks;
            lacks.frames = ring > 0;
            lacks.particles = live.alive;
            lacks.motionBlur = renderer_->effectiveQualitySettings().motionBlur &&
                               engine_->scene().post.motionBlurAmount > 1e-4f;
            missing_ = missingFrom(lacks);
        }
        log::warn("render: pre-roll SKIPPED (--no-pre-roll / preRoll: false): the range opens without the history a "
                  "render from 0 has -- particles born before {:.3f}s missing, the first frame drawn as a cut (no motion "
                  "blur from the frame before). A quick preview, not the film's frames.",
                  settings_.startSeconds);
        return 0u; // the caller seeks to the start, as for a pre-roll of 0
    }
    std::uint64_t wanted = std::max({ring, clouds, particles});
    const auto before = static_cast<std::uint64_t>(std::floor(settings_.startSeconds * settings_.fps + 1.0e-6));
    // ADR-2235: whichever term set it (the ring, the clouds, a particle system's lifetime), the pre-roll may not start on
    // a frame an exact-tier particle system emits on, nor where one's pool is not provably empty: settle it.
    if (wanted > 0 && wanted < before && !live.exact.empty()) {
        const double candidate = settings_.startSeconds - static_cast<double>(wanted) / settings_.fps;
        const double settled = live.settleStart(candidate, settings_.fps);
        wanted = settled <= 0.0 ? before
                                : static_cast<std::uint64_t>(std::llround((settings_.startSeconds - settled) * settings_.fps));
    }
    const auto frames = static_cast<std::uint32_t>(std::min(wanted, before));
    if (frames == 0) {
        // No history to play, but the spawn ring still has to stand where a render from 0 has it at the first frame.
        if (auto r = applySpawnBase(settings_.startSeconds); !r) {
            return std::unexpected(r.error());
        }
        return 0u;
    }
    const double preStart = settings_.startSeconds - static_cast<double>(frames) / settings_.fps;
    if (auto r = applySpawnBase(preStart); !r) {
        return std::unexpected(r.error());
    }
    // ADR-2235 (sim-only pre-roll): only the last max(ring, clouds, 1) frames need the whole renderer -- the ring and the
    // clouds' resolve are renderer history, and the last frame gives motion blur its previous camera. The frames before
    // them are there for the particles alone, and the particle compute reads nothing the frame draws (no depth, no
    // scene target: its inputs are the field block, the spline table, the ADR-032 grid and its own pools), so they run
    // simulate-only: the engine update and the particle and grid steps, no raster, clouds, post or readback. The pools
    // they leave are byte-identical to a full pre-roll's (test_particle_preroll_gpu). A scene with a portal pre-rolls
    // in full (the portal's world has particles of its own). AVGEN_PREROLL_ALL_FULL=1 is the measurement arm.
    //
    // What a simulate-only frame skips must carry no state into later frames, or the full frames after it would differ
    // from a full pre-roll's. Audited (render() after the cut): the clouds' resolve and the ring (the full term covers
    // them), motion blur's previous camera and models (one frame: the last pre-roll frame is full), AO (stateless in a
    // job, ADR-2218), the froxels / volumes / shadow mask / water / SSR / distortion / SDFs (no history), the ecosystem
    // (cleared every frame), the Astral flakes (a function of time: they catch up or re-simulate on their own clock).
    // Two passes keep unbounded state the particle frames cannot step, so a scene with either pre-rolls in full:
    // automatic exposure (an IIR metering the drawn picture, ADR-385) and a Post / Late shader layer with a persistent
    // (feedback) target. Background layers run before the cut and are stepped.
    const scene::Scene& at = engine_->scene();
    const bool autoExposure = at.camera.exposure.mode == scene::ExposureSettings::Mode::Automatic ||
                              at.post.exposure.mode == scene::ExposureSettings::Mode::Automatic;
    bool feedbackLayer = false;
    for (const auto& layer : engine_->shaderLayers().layers()) {
        if (layer->enabled && layer->stage != shaders::LayerStage::Background) {
            for (const auto& pass : layer->parsed.description.passes) {
                feedbackLayer = feedbackLayer || pass.persistent;
            }
        }
    }
    const std::uint64_t fullTerm = std::max<std::uint64_t>({ring, clouds, 1});
    const bool simAllowed = simOnlyPreRoll_ && !at.portal.active() && !autoExposure && !feedbackLayer &&
                            std::getenv("AVGEN_PREROLL_ALL_FULL") == nullptr;
    if (simOnlyPreRoll_ && (autoExposure || feedbackLayer) && frames > fullTerm) {
        log::info("render: the pre-roll draws every frame -- {} keeps state the particle-only frames cannot step",
                  autoExposure ? "automatic exposure" : "a Post/Late shader layer with a persistent target");
    }
    const std::uint32_t simFrames =
        simAllowed && frames > fullTerm ? static_cast<std::uint32_t>(frames - fullTerm) : 0u;
    const auto began = std::chrono::steady_clock::now();
    clock_->restartAt(frameInstant(preStart, settings_.fps, 0));
    engine_->seekSeconds(preStart);
    if (yielding_) {
        // The capture-freeze fix: the same frames, rendered by `step` one at a time before the range.
        preRollTotal_ = frames;
        preRollSim_ = simFrames;
        preRollStartSeconds_ = preStart;
        preRollRing_ = ring;
        preRollClouds_ = clouds;
        preRollParticles_ = particles;
        preRollBegan_ = began;
        return frames;
    }
    for (std::uint32_t i = 0; i < frames; ++i) {
        if (auto r = renderDiscarded(i < simFrames, preRollConverges(i, simFrames, preStart, settings_.fps)); !r) {
            return std::unexpected(r.error());
        }
    }
    preRollSimOnlyFrames_ = simFrames;
    if (auto r = drainDiscarded(); !r) {
        return std::unexpected(r.error());
    }
    preRollFrames_ = frames;
    preRollSeconds_ = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    log::info("render: temporal pre-roll -- {} frame(s) from {:.3f}s in {:.1f}s, so the history at {:.3f}s is a "
              "play-through's (ring {}, clouds {}, particles {}; {} simulate-only)",
              frames, preStart, preRollSeconds_, settings_.startSeconds, ring, clouds, particles, simFrames);
    return frames;
}

// ADR-2393. The spawn ring's S for every particle system at the instant `atSeconds`, where the next tick is a clock's
// first (dt = 0): the sum of `scene::particleEmitCount` over every earlier frame of a render from 0, found by playing
// the engine from 0 -- the tracks, the routes, the beats, everything `Engine::update` applies to a system's rate and
// burst -- with no rendering at all. Frame k of the film is at frameInstant(0, fps, k); a clock restarted at `atSeconds`
// ticks its first frame with dt = 0, where the film's frame there has its real step, so the base also carries the
// difference (a rate owes nothing on a first tick), and the spawns after it take the slots a render from 0 gives them.
Result<void> RenderJob::applySpawnBase(double atSeconds) {
    const scene::Scene& scene = engine_->scene();
    if (scene.particles.empty() || atSeconds <= 0.0 || windowed()) {
        return {}; // ADR-3352: a preview's ring starts where its pre-roll does
    }
    const rendering::QualitySettings& quality = renderer_->effectiveQualitySettings();
    const double spawnScale = std::max(quality.particleSpawnScale, 0.0f);
    const auto last = static_cast<std::uint64_t>(std::llround(atSeconds * settings_.fps));
    std::map<std::string, scene::SpawnLedger> base;
    // A system the CPU cannot count (a scatter-anchored swarm: its rate scales with the anchors in reach of the camera;
    // the live distance cull, which offline lifts) starts at 0 and keeps the statistical tier.
    const auto counted = [&](const scene::ParticleSystem& s) {
        return !s.scatterAnchor.active() && !(quality.particleCullDistance > 0.0f);
    };
    const auto began = std::chrono::steady_clock::now();
    // The engine is positioned as the caller's next step requires afterwards (the pre-roll seeks to its start again).
    // What a frame must do to decide the spawn counts: the whole update (~20 ms a frame on Neon Dreams, so 34 s for a
    // range at 59 s), or only the half of it that writes the parameters a system's rate, burst, lifetime and visibility
    // read (`Engine::updateDrivers`), when nothing in the skipped half can reach them. The scene says which, and the log
    // says why when it is the whole update. AVGEN_SPAWN_BASE_FULL=1 forces the whole update (the measurement arm).
    std::string whyFull;
    const bool light = engine_->particleDriversAreLight(&whyFull);
    FixedStepClock clock(settings_.fps);
    clock.restartAt(frameInstant(0.0, settings_.fps, 0));
    engine_->seekSeconds(0.0);
    const scene::Composition* comp = light ? engine_->composition() : nullptr;
    scene::ParticleSystem driven;
    replay_.control().begin(last + 1);
    for (std::uint64_t k = 0; k <= last; ++k) {
        if (!replay_.control().proceed()) {
            return avgen::fail("render: canceled");
        }
        const FrameTime time = engine_->tick(clock);
        if (light) {
            engine_->updateDrivers(time);
        } else {
            engine_->setViewport(settings_.width, settings_.height);
            engine_->update(time);
        }
        const auto& systems = engine_->scene().particles;
        for (std::size_t index = 0; index < systems.size(); ++index) {
            const scene::ParticleSystem* sys = &systems[index];
            if (light) {
                auto at = comp->particleSystemAtFinals(index);
                if (!at) {
                    return avgen::fail("render: spawn pass: no particle node for system " + systems[index].name);
                }
                driven = std::move(*at);
                driven.name = systems[index].name;
                driven.scatterAnchor = systems[index].scatterAnchor;
                sys = &driven;
            }
            const scene::ParticleSystem& s = *sys;
            if (!s.enabled || !counted(s)) {
                if (!s.enabled) {
                    if (auto it = base.find(s.name); it != base.end()) {
                        it->second.forgetWindow(); // a disabled system's pool is emptied (the renderer does the same)
                    }
                }
                continue;
            }
            const double scale =
                scene::importanceLeverWeight(s.importance) <= 0.0f ? 1.0 : spawnScale; // ADR-1109, as the renderer
            const std::uint32_t capacity = scene::particlePoolCapacity(s);
            const double life = static_cast<double>(s.lifetimeMax);
            scene::SpawnLedger& ledger = base[s.name];
            // The renderer's own arithmetic: the owed count, clamped to the slots not provably live (ADR-2393).
            const auto fit = [&](std::uint32_t owed) { return std::min(owed, ledger.headroom(time.renderTime, capacity, life)); };
            const std::uint32_t owed = std::min(scene::particleEmitCount(s, time.renderTime, time.deltaTime, scale), capacity);
            std::uint32_t count = fit(owed);
            ledger.withhold(time.renderTime, owed - count);
            if (k == last) {
                // The first tick of the pre-roll that follows has dt = 0: the film's frame owes `count` here, that tick
                // owes `first`, and the base carries the difference so the ledger stands at `count` after it.
                const std::uint32_t first =
                    fit(std::min(scene::particleEmitCount(s, time.renderTime, 0.0, scale), capacity));
                count -= std::min(count, first);
            }
            ledger.add(time.renderTime, count, life);
        }
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    std::uint64_t spawns = 0;
    for (const auto& [name, ledger] : base) {
        spawns += ledger.total();
    }
    log::info("render: spawn ring -- {} frame(s) of {} system(s) counted on the CPU in {:.2f}s by {} ({} spawns before {:.3f}s)",
              last + 1, base.size(), seconds, light ? "the drivers-only pass" : "the full update", spawns, atSeconds);
    if (!light) {
        log::info("render: spawn ring: the full update, because {}", whyFull.empty() ? "it is not a composition" : whyFull);
    }
    spawnBaseSeconds_ = seconds;
    renderer_->particles().setSpawnBase(std::move(base));
    return {};
}

double RenderJob::playStartSeconds() const {
    return settings_.startSeconds - static_cast<double>(playHistoryFrames()) / settings_.fps;
}

std::uint64_t RenderJob::playHistoryFrames() const {
    if (take_) {
        return take_->framesBefore(settings_.startSeconds); // the count-in too
    }
    if (settings_.startSeconds <= 0.0) {
        return 0;
    }
    // The same rounding the temporal pre-roll uses, so the range's first frame lands on start exactly.
    return static_cast<std::uint64_t>(std::floor(settings_.startSeconds * settings_.fps + 1.0e-6));
}

Result<FrameTime> RenderJob::advance() {
    if (take_) {
        engine_->setViewport(settings_.width, settings_.height);
        return take_->next(*engine_); // the take updates the engine
    }
    const FrameTime time = engine_->tick(*clock_);
    engine_->setViewport(settings_.width, settings_.height);
    engine_->update(time);
    return time;
}

Result<void> RenderJob::renderDiscarded(bool simulateOnly, bool converge) {
    const auto advanced = advance();
    if (!advanced) {
        return std::unexpected(advanced.error());
    }
    const FrameTime time = *advanced;
    const rendering::ShaderFrameInputs shaderInputs{&engine_->shaderLayers(),
                                                    engine_->hasFrame() ? &engine_->latestFrame() : nullptr,
                                                    engine_->barPhase(), &engine_->waveform()};
    wgpu::CommandEncoder encoder = context_.device().CreateCommandEncoder();
    const gpu::TargetView target{ldrView_, wgpu::TextureFormat::RGBA8Unorm, settings_.width, settings_.height};
    renderer_->setSimulateOnly(simulateOnly); // ADR-2235: the particle-only pre-roll frames draw nothing
    renderer_->setHistoryConvergence(converge); // ADR-3441
    auto rendered = renderer_->render(encoder, engine_->scene(), time, target, &shaderInputs);
    renderer_->setHistoryConvergence(true);
    renderer_->setSimulateOnly(false);
    if (!rendered) {
        return rendered;
    }
    if (auto r = frameWentThrough(*renderer_); !r) {
        return r;
    }
    wgpu::CommandBuffer commands = context_.finishStamped(encoder, "history frame tail"); // ADR-2700
    context_.submit(commands);
    discardedInFlight_.push_back(context_.queue().OnSubmittedWorkDone(
        wgpu::CallbackMode::WaitAnyOnly, [](wgpu::QueueWorkDoneStatus, wgpu::StringView) {}));
    const std::size_t limit = discardedLimit_ > 0 ? discardedLimit_ : kDiscardedInFlight;
    while (discardedInFlight_.size() > limit) {
        const bool ok = context_.waitFor(discardedInFlight_.front());
        discardedInFlight_.pop_front();
        if (!ok) {
            return avgen::fail("render: a discarded history frame did not complete in 10 s");
        }
    }
    discardedPeak_ = std::max(discardedPeak_, discardedInFlight_.size());
    return {};
}

Result<void> RenderJob::drainDiscarded() {
    while (!discardedInFlight_.empty()) {
        const bool ok = context_.waitFor(discardedInFlight_.front());
        discardedInFlight_.pop_front();
        if (!ok) {
            return avgen::fail("render: a discarded history frame did not complete in 10 s");
        }
    }
    return {};
}

Result<bool> RenderJob::renderOne() {
    if (rendered_ == 0) {
        discardedAtRangeStart_ = discardedInFlight_.size();
    }
    if (!gpuBaselined_ && renderer_ && renderer_->timeline().available() && yielding_) {
        // The same baseline without a wait: the queue's idle is polled, then the timeline is collected for the 50 ms
        // the blocking job sleeps through, a step at a time. Nothing has been ticked yet: the next step comes back here.
        if (!baselineIdleAt_) {
            if (!gpuIdle_) {
                gpuIdle_ = context_.queue().OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly,
                                                                [](wgpu::QueueWorkDoneStatus, wgpu::StringView) {});
            }
            if (!gpuIdlePolled()) {
                return false;
            }
            baselineIdleAt_ = std::chrono::steady_clock::now();
        }
        renderer_->timeline().collect();
        if (std::chrono::steady_clock::now() - *baselineIdleAt_ < std::chrono::milliseconds(50)) {
            return false;
        }
        gpuBaselined_ = true;
        gpuFramesSeen_ = renderer_->timeline().completedFrames();
    }
    if (!gpuBaselined_ && renderer_ && renderer_->timeline().available()) {
        // ADR-2343: the warm-up, pre-roll and history frames' timestamps are read and set aside before the range's
        // first frame, so the per-frame GPU time counts the range's frames only.
        gpuBaselined_ = true;
        context_.waitForQueue();
        for (int i = 0; i < 25; ++i) {
            renderer_->timeline().collect();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        gpuFramesSeen_ = renderer_->timeline().completedFrames();
    }
    FrameTime time;
    if (heldFrame_) {
        time = *heldFrame_; // ADR-2341: the frame a Pending hook held; the engine is still at it
        heldFrame_.reset();
    } else {
        const auto advanced = advance();
        if (!advanced) {
            return std::unexpected(advanced.error());
        }
        time = *advanced;
    }
    if (frameHook_) {
        auto r = frameHook_(*engine_, time, *renderer_);
        if (!r) {
            return std::unexpected(r.error());
        }
        if (*r == FrameHookStatus::Pending) {
            heldFrame_ = time;
            return false;
        }
    }
    const rendering::ShaderFrameInputs shaderInputs{&engine_->shaderLayers(),
                                                    engine_->hasFrame() ? &engine_->latestFrame() : nullptr,
                                                  engine_->barPhase(), &engine_->waveform()};
    // The debug overlays, if `--debug-draw` asked for any. Built from the scene the frame is about
    // to be drawn from, so the lines are the same frame's as the pixels. An empty option set builds
    // nothing and costs a handful of branches, which is what a deliverable render pays.
    renderer_->setDebugDepthTest(debug_.depthTest);
    // Both extra spans, which this call did not pass and so drew neither the rung overlay nor the
    // cascades -- on the one path `--debug-draw` can actually be reached from. The shadow views are
    // the previous frame's, as they are for the live window: this runs before `render()` fits the
    // new ones, and a box one frame stale is the honest option (the alternative, fitting a second
    // set here, is a diagnostic that agrees with the renderer by construction).
    const rendering::ProceduralLodLevels lodLevels =
        rendering::readProceduralLodLevels(renderer_->procedurals(), engine_->scene(), debug_);
    rendering::buildDebugGeometry(renderer_->debugDraw(), engine_->scene(), debug_, time.renderTime,
                                  nullptr, &lodLevels, renderer_->shadows().views());
    if (const scene::Composition* crowdHost = engine_->composition()) {
        rendering::buildCrowdDebug(renderer_->debugDraw(), debug_, crowdHost->crowdDebugPoints(),
                                   crowdHost->crowdDebugColors()); // ADR-2228
        rendering::buildCrowdDebug(renderer_->debugDraw(), debug_, crowdHost->navDebugPoints(),
                                   crowdHost->navDebugColors()); // ADR-2221: the navmesh's edges
    }
    // The same clock the live path uses, so frame f lands in the same place either way.
    // The frame's passes and its readback copy go into one command buffer; the ring submits it
    // and starts the map, and only blocks when all its slots are still on the GPU.
    wgpu::CommandEncoder encoder = context_.device().CreateCommandEncoder();
    const gpu::TargetView target{ldrView_, wgpu::TextureFormat::RGBA8Unorm, settings_.width, settings_.height};
    // ADR-277. Arming widens the pyramid and wide targets with CopySrc and changes nothing else:
    // every pass, every uniform and every resolution is the production one.
    if (!settings_.postStages.empty()) {
        renderer_->post().armCapture();
    }
    if (auto r = renderer_->render(encoder, engine_->scene(), time, target, &shaderInputs); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = frameWentThrough(*renderer_); !r) {
        return std::unexpected(r.error());
    }
    const bool exr = settings_.output == RenderOutput::ExrSequence;
    const auto& source = exr ? renderer_->hdrOutputTexture() : ldr_;
    const auto format = exr ? gpu::ReadbackRing::Format::Rgba16Float : gpu::ReadbackRing::Format::Rgba8;
    // ADR-251: read the SOURCE's own extent, not the output's.
    //
    // `ldr_` is created at the output size, so for a video or PNG render these are the same number
    // and this changes nothing. The HDR texture is not: `resize()` sizes it to `output *
    // renderScale`, so under ADR-212's supersampling it is twice the output in each axis -- and
    // copying `settings_.width x settings_.height` out of it took the TOP-LEFT QUARTER. The file was
    // the right size, the right format, scene-linear and full of the wrong part of the picture.
    //
    // Measured: with `--supersample 2 --format exr`, the frame was bit-exact the top-left quarter of
    // the same render's unsupersampled frame -- 0 of 57,600 pixels differing on all three channels --
    // against controls at top-right (4.70% differing), bottom-left (74.93%) and centre (51.93%).
    // The kept quarter peaked at 0.0069 where the whole frame peaks at 4.0391: it was sky.
    const std::uint32_t sourceWidth = exr ? source.GetWidth() : settings_.width;
    const std::uint32_t sourceHeight = exr ? source.GetHeight() : settings_.height;
    if (auto r = ring_->enqueue(encoder, source, sourceWidth, sourceHeight, rendered_, format); !r) {
        return std::unexpected(r.error());
    }
    // The auxiliary copies go after the beauty enqueue, which finished and submitted the frame's
    // command buffer -- so these use the overload that makes its own, which is exactly what it is
    // for: a texture whose contents are already on the GPU. The index encodes (frame, slot) so a
    // completed copy knows which AOV of which frame it is without a side table.
    for (std::size_t i = 0; i < aovs_.size(); ++i) {
        const AovSource& a = aovs_[i];
        if (a.texture == nullptr || *a.texture == nullptr) {
            continue; // a target the renderer has not created at this size
        }
        if (auto r = aovRing_->enqueue(*a.texture, settings_.width, settings_.height,
                                       rendered_ * aovs_.size() + i, a.format);
            !r) {
            return std::unexpected(r.error());
        }
    }
    if (!settings_.postStages.empty()) {
        if (auto r = writePostStages(); !r) {
            return std::unexpected(r.error());
        }
    }
    if (const scene::Composition* comp = engine_->composition()) {
        const auto counts = comp->entityWorld().counts();
        entityFullMax_ = std::max(entityFullMax_, counts.full);
        entityCoarseMax_ = std::max(entityCoarseMax_, counts.coarse);
        entitySkippedMax_ = std::max(entitySkippedMax_, counts.skipped);
        const scene::RigStats& rig = comp->rigStats();
        rigPosedMax_ = std::max(rigPosedMax_, rig.posed);
        rigRateLimitedMax_ = std::max(rigRateLimitedMax_, rig.rateLimited);
        rigCulledMax_ = std::max(rigCulledMax_, rig.culled);
    }
    {
        const scene::PostSettings& post = engine_->scene().post;
        noiseCeilings_.push_back(exr ? std::uint8_t(0) : gpu::noiseCeiling8(post.grain, post.dither)); // ADR-2471
    }
    log::trace("render frame {} t={:.4f} submitted ({} in flight)", rendered_, time.renderTime, ring_->inFlight());
    ++rendered_;
    sampleGpuTime();  // ADR-2343: the completion log's GPU time
    sampleGpuTimes(); // ADR-2445: the black-frame watch
    if (auto r = drain(false); !r) {
        return std::unexpected(r.error());
    }
    return true;
}

// ADR-2445: pair each GPU-time reading the timeline lands with the next frame in submission order (the ring is
// non-stalling and may drop one, which can only shift a reading by a frame; the watch needs several frames' history and a
// collapse to half, so a shift errs towards no evidence, never towards failing a render).
void RenderJob::sampleGpuTimes() {
    if (!renderer_) {
        return;
    }
    gpu::FrameTimeline& timeline = renderer_->timeline();
    timeline.collect();
    const std::uint64_t done = timeline.completedFrames();
    if (done > timingsSeen_) {
        timingsSeen_ = done;
        gpuWatch_.record(timingsPaired_++, timeline.frameMs());
    }
}

void RenderJob::handleFrame(gpu::ReadbackRing::Frame frame) {
    sampleGpuTimes();
    // The resolve comes BEFORE the hash, because the hash is the deliverable's proof and it has to
    // describe the frame that is written rather than an intermediate nobody receives.
    resolveToOutput(frame.imageF);
    {
        // A frame that is entirely black straight after a lit one is not a picture any scene here draws; it is a pass
        // that wrote nothing (found 2026-12-08: one frame in a Full render, no GPU error, and the temporal history it
        // poisoned took three frames to recover). Say so, loudly, rather than write it silently.
        float sum = 0.0f;
        float peak = 0.0f;
        std::size_t n = 0;
        const auto take = [&](float v) { sum += v; peak = std::max(peak, v); ++n; };
        if (frame.format == gpu::ReadbackRing::Format::Rgba16Float) {
            const auto& d = frame.imageF.rgba;
            for (std::size_t i = 0; i + 3 < d.size(); i += 4 * 61) take(std::max({d[i], d[i + 1], d[i + 2]}));
        } else {
            const auto& d = frame.image.rgba;
            for (std::size_t i = 0; i + 3 < d.size(); i += 4 * 61) take(static_cast<float>(std::max({d[i], d[i + 1], d[i + 2]})) / 255.0f);
        }
        const float mean = n > 0 ? sum / static_cast<float>(n) : 0.0f;
        // the coarse sample says black: confirm over every pixel before a render is failed on it
        // ADR-2471: the 8-bit frame carries the output stage's grain and dither, so "black" is "nothing above what that noise
        // alone reaches" (this frame's own ceiling, recorded at submission); a float (EXR) frame has neither, so exact zero.
        const std::uint8_t ceiling = frame.index < noiseCeilings_.size() ? noiseCeilings_[frame.index] : std::uint8_t(0);
        const bool black = n > 0 && peak <= static_cast<float>(ceiling) / 255.0f &&
                           (frame.format == gpu::ReadbackRing::Format::Rgba16Float
                                ? gpu::isBlackFrame(frame.imageF.width, frame.imageF.height, frame.imageF.rgba)
                                : gpu::isBlackFrame(frame.image.width, frame.image.height, frame.image.rgba, ceiling));
        if (black) {
            ++blackFrames_;
            if (lastMeanSample_ > 0.02f) {
                // A cut to black is the scene's to make (a blackout on a beat, an end card), so a black frame after a lit
                // one fails only with evidence the GPU did not do the work: its GPU time collapsed against the last lit
                // frames' (a frame the GPU only partly ran: 180-210 ms against about 480, Neon Dreams hybrid 2026-12-10),
                // or the device reported an error since the frame before. Otherwise it is said and the render goes on.
                const bool timeCollapsed = gpuWatch_.collapsed(frame.index);
                const bool deviceError = errors_.raised() > errorsSeen_;
                if (timeCollapsed || deviceError) {
                    log::error("render frame {}: the frame is entirely black after a lit one (previous mean {:.3f}); {}",
                               frame.index, static_cast<double>(lastMeanSample_),
                               timeCollapsed ? "its GPU time collapsed" : "the GPU reported an error");
                    fail(fmt::format("frame {} is entirely black straight after a lit one and {}: the GPU did not draw it",
                                     frame.index,
                                     timeCollapsed ? fmt::format("its GPU time was {:.0f} ms against a median of {:.0f} ms",
                                                                 gpuWatch_.timeOf(frame.index), gpuWatch_.medianBaseline())
                                                   : std::string("the GPU reported an error")));
                } else {
                    log::warn("render frame {}: the frame is entirely black after a lit one (previous mean {:.3f}); no sign "
                              "the GPU failed (its GPU time {:.0f} ms, baseline {:.0f} ms), so it is taken for a cut to black",
                              frame.index, static_cast<double>(lastMeanSample_), gpuWatch_.timeOf(frame.index),
                              gpuWatch_.medianBaseline());
                }
            }
        } else {
            gpuWatch_.noteLit(frame.index);
        }
        lastMeanSample_ = mean;
        errorsSeen_ = errors_.raised();
    }
    if (frame.format != gpu::ReadbackRing::Format::Rgba16Float) {
        frameBrightness_.push_back(api::meanBrightness(frame.image.rgba)); // ADR-3206
        pictureChange_.add(frame.image.rgba, frame.image.width, frame.image.height); // ADR-3209
    }
    ++readBack_;
    {
        std::unique_lock lock(mutex_);
        // Frames already on the GPU when a cancel arrives are still written (partial output is
        // kept); only a failed encoder drops them, since it stops consuming.
        const auto room = [&] { return hashQueue_.size() + queue_.size() < queueLimit_; };
        if (!room()) {
            const auto begin = std::chrono::steady_clock::now();
            spaceCv_.wait(lock, [&] { return room() || stopEncoders_ || !error_.empty(); });
            encoderWaitSeconds_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        }
        Pending item;
        item.index = frame.index;
        item.linear = frame.format == gpu::ReadbackRing::Format::Rgba16Float;
        item.image = std::move(frame.image);
        item.imageF = std::move(frame.imageF);
        item.write = error_.empty() && !stopEncoders_;
        if (item.write) {
            ++handedToEncoders_;
        }
        hashQueue_.push_back(std::move(item));
    }
    hashCv_.notify_one();
}

void RenderJob::hasherLoop() {
    for (;;) {
        Pending item;
        {
            std::unique_lock lock(mutex_);
            hashCv_.wait(lock, [&] { return stopHasher_ || !hashQueue_.empty(); });
            if (hashQueue_.empty()) {
                return; // stopHasher_ and drained
            }
            item = std::move(hashQueue_.front());
            hashQueue_.pop_front();
            hashing_ = true;
        }
        const std::uint64_t hash = item.linear ? gpu::hashImage(item.imageF) : gpu::hashImage(item.image);
        log::debug("render frame {} hash={:016x}", item.index, hash);
        // ADR-320, and it has to be HERE: after `resolveToOutput` (the images handed over are the resolved ones) and
        // after the hash (so the copy can carry the hash of the frame it is a copy of), but before the image goes to
        // the encoder queue.
        if (previewEnabled_.load(std::memory_order_relaxed)) {
            capturePreview(item, hash);
        }
        {
            std::lock_guard lock(mutex_);
            lastHash_ = hash;
            sequenceHash_ = (sequenceHash_ ^ hash) * 1099511628211ull;
            frameHashes_.push_back(hash);
            if (item.write) {
                queue_.push_back(std::move(item));
            }
            hashing_ = false;
        }
        cv_.notify_one();
        spaceCv_.notify_all();
    }
}

void RenderJob::stopHasher() {
    {
        std::lock_guard lock(mutex_);
        stopHasher_ = true;
    }
    hashCv_.notify_all();
    if (hasher_.joinable()) {
        hasher_.join();
    }
}

void RenderJob::capturePreview(const Pending& frame, std::uint64_t hash) {
    const auto began = std::chrono::steady_clock::now();
    const bool linear = frame.linear;
    const std::uint32_t sw = linear ? frame.imageF.width : frame.image.width;
    const std::uint32_t sh = linear ? frame.imageF.height : frame.image.height;
    if (sw == 0 || sh == 0 || (linear ? frame.imageF.rgba.empty() : frame.image.rgba.empty())) {
        return;
    }
    // Point-sampled on an integer stride, not box-filtered, and that is the whole of why this is
    // cheap enough to leave on. A box filter reads every source pixel -- 2.07 M of them at 1080p,
    // per frame, on the thread the render is stepped from. This reads one per *output* pixel:
    // 129,600 at 1080p, a factor of 16 fewer, and the factor grows with the resolution because the
    // output is capped. The cost is aliasing on fine detail, which the panel says out loud rather
    // than letting somebody read a shimmer in a 480-pixel thumbnail as a defect in the render.
    const std::uint32_t longest = std::max(sw, sh);
    const std::uint32_t step = std::max<std::uint32_t>(1, (longest + kPreviewMaxDimension - 1) / kPreviewMaxDimension);
    FramePreview& out = previewScratch_;
    out.width = (sw + step - 1) / step;
    out.height = (sh + step - 1) / step;
    out.sourceWidth = sw;
    out.sourceHeight = sh;
    out.step = step;
    out.index = frame.index;
    out.hash = hash;
    out.linearSource = linear;
    out.rgba.resize(static_cast<std::size_t>(out.width) * out.height * 4);
    std::uint8_t* dst = out.rgba.data();
    if (linear) {
        // Scene-linear floats clamped to 0-1 and sRGB-encoded: the "clamp" operator at exposure 1,
        // with no chroma retention, no vignette and no grain. That is a real, nameable view of the
        // file's own numbers and it is NOT the project's tone map -- ACES, AgX, Reinhard and
        // Khronos Neutral live in shaders/tonemap.wgsl, on the GPU, and a second CPU copy of them
        // here would be a preview free to drift from the picture it claims to be of. The panel
        // states which of the two it is showing; see ADR-320.
        for (std::uint32_t y = 0; y < out.height; ++y) {
            const float* row = frame.imageF.pixel(0, y * step);
            for (std::uint32_t x = 0; x < out.width; ++x) {
                const float* p = row + static_cast<std::size_t>(x) * step * 4;
                *dst++ = encodeSrgb(p[0]);
                *dst++ = encodeSrgb(p[1]);
                *dst++ = encodeSrgb(p[2]);
                *dst++ = 0xFF;
            }
        }
    } else {
        // A straight byte copy. The RGBA8 target is what tonemap.wgsl wrote, sRGB-encoded already,
        // and it is what `writePng` and the video writer are handed unaltered -- so every pixel
        // here is bit-identical to a pixel of the file.
        for (std::uint32_t y = 0; y < out.height; ++y) {
            const std::uint8_t* row = frame.image.pixel(0, y * step);
            for (std::uint32_t x = 0; x < out.width; ++x) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * step * 4;
                *dst++ = p[0];
                *dst++ = p[1];
                *dst++ = p[2];
                *dst++ = 0xFF;
            }
        }
    }
    // Everything above happened outside the lock, on this frame's own scratch buffer. The lock
    // covers a swap of two vectors and four scalars, so a UI thread polling at 60 Hz and a render
    // producing at whatever rate it manages never wait on each other for longer than that.
    {
        std::lock_guard lock(previewMutex_);
        if (previewFresh_) {
            ++previewDropped_; // nobody came for the last one; the newest wins
        }
        std::swap(preview_, previewScratch_);
        previewFresh_ = true;
        ++previewTapped_;
        previewSeconds_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    }
}

bool RenderJob::takePreview(FramePreview& out) {
    std::lock_guard lock(previewMutex_);
    if (!previewFresh_) {
        return false;
    }
    std::swap(out, preview_);
    previewFresh_ = false;
    return true;
}

std::uint64_t RenderJob::previewTapped() const {
    std::lock_guard lock(previewMutex_);
    return previewTapped_;
}

std::uint64_t RenderJob::previewDropped() const {
    std::lock_guard lock(previewMutex_);
    return previewDropped_;
}

double RenderJob::previewSeconds() const {
    std::lock_guard lock(previewMutex_);
    return previewSeconds_;
}

Result<void> RenderJob::drain(bool all) {
    if (all) {
        if (auto r = ring_->flush(); !r) {
            return r;
        }
    }
    while (auto frame = ring_->poll()) {
        handleFrame(std::move(*frame));
    }
    if (!ring_->error().empty()) {
        return avgen::fail("{}", ring_->error());
    }
    // The AOV ring drains beside it and never through `handleFrame`: these images are not the
    // deliverable and must not touch the frame hashes, the sequence hash or the frame count.
    if (aovRing_ != nullptr) {
        if (all) {
            if (auto r = aovRing_->flush(); !r) {
                return r;
            }
        }
        while (auto frame = aovRing_->poll()) {
            const std::size_t slot = static_cast<std::size_t>(frame->index % aovs_.size());
            Pending item;
            item.index = frame->index / aovs_.size();
            item.imageF = std::move(frame->imageF);
            item.aov = aovs_[slot].name;
            item.aovHalf = aovs_[slot].half;
            if (aovs_[slot].decodeNormal) {
                decodeNormalRoughness(item.imageF);
            }
            {
                std::unique_lock lock(mutex_);
                if (queue_.size() >= queueLimit_) {
                    spaceCv_.wait(lock, [&] { return queue_.size() < queueLimit_ || stopEncoders_ || !error_.empty(); });
                }
                if (error_.empty() && !stopEncoders_) {
                    queue_.push_back(std::move(item));
                    ++handedToEncoders_;
                }
            }
            cv_.notify_one();
        }
        if (!aovRing_->error().empty()) {
            return avgen::fail("aov readback: {}", aovRing_->error());
        }
    }
    return {};
}

// ADR-2343: the GPU's own time per frame, from the renderer's timestamp timeline (gpu::FrameTimeline), counted once
// per landed frame. A diagnostic for the render's log; it reads, and never changes, what is drawn.
void RenderJob::sampleGpuTime() {
    if (!renderer_) {
        return;
    }
    const gpu::FrameTimeline& tl = renderer_->timeline();
    if (tl.completedFrames() == gpuFramesSeen_ || tl.frameMs() < 0.0) {
        return;
    }
    gpuFramesSeen_ = tl.completedFrames();
    // AVGEN_PASS_DUMP=1 (ADR-2641): one line per landed frame naming every timestamp interval in submission order
    static const bool dump = std::getenv("AVGEN_PASS_DUMP") != nullptr;
    if (dump) {
        std::string line = fmt::format("[passes] frame {} total {:.2f}", gpuFramesSeen_, tl.frameMs());
        for (const auto& pass : tl.passes()) {
            line += fmt::format(" | {} {:.3f}", pass.label, pass.ms);
        }
        std::fprintf(stderr, "%s\n", line.c_str());
    }
    ++gpuFramesTimed_;
    gpuMsSum_ += tl.frameMs();
    gpuMsMax_ = std::max(gpuMsMax_, tl.frameMs());
}

Result<void> RenderJob::finish() {
    if (renderer_) {
        *sliceBook_ = renderer_->slicer().book();
    }
    const gpu::WorkScope scope(context_, gpu::WorkDomain::Render); // ADR-3274
    if (ring_) {
        if (auto r = drain(true); !r) {
            fail(r.error().message);
        }
    }
    // ADR-2343: the last frames' timestamps land after the queue is idle; give them a moment (bounded) to be read.
    if (renderer_ && renderer_->timeline().available() && rendered_ > 0 && yielding_) {
        // Yielding: the readbacks are in (outputSettled), so the frames' work is done; what timestamps have landed are
        // read once, without the wait (a diagnostic for the log).
        renderer_->timeline().collect();
        sampleGpuTime();
    } else if (renderer_ && renderer_->timeline().available() && rendered_ > 0) {
        context_.waitForQueue();
        for (int i = 0; i < 100 && gpuFramesTimed_ < rendered_; ++i) {
            renderer_->timeline().collect();
            sampleGpuTime();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        sampleGpuTime();
    }
    stopHasher(); // first: what it still holds goes to the encoders
    {
        std::lock_guard lock(mutex_);
        stopEncoders_ = true;
    }
    cv_.notify_all();
    for (auto& t : encoders_) {
        if (t.joinable()) {
            t.join();
        }
    }
    encoders_.clear();
    // ADR-2393: the spawn ring's wraps, over the whole timeline up to the last frame (the CPU pass's frames before a
    // range, then the frames drawn). Said for every scene with particles, 0 included.
    if (renderer_ && !engine_->scene().particles.empty()) {
        std::uint64_t total = 0;
        for (const auto& w : renderer_->particles().spawnsWithheld(engine_->scene())) {
            total += w.count;
            if (w.count > 0) {
                log::warn("render: particle system '{}': {} spawn(s) withheld, first at {:.3f}s -- more spawns than its "
                          "capacity within one lifetime, so the newest were not born",
                          w.system, w.count, w.firstTime);
            }
        }
        ringWraps_ = total;
        log::info("render: particle spawns withheld: {}", total);
    }
    // ADR-256, the check that makes the manifest worth trusting: re-derive it now and compare. A
    // scene whose object set moved during the render -- ADR-091 live-tier population, a rebuild on
    // seek -- would leave a mapping that is well-formed, plausible, and about a different set of
    // objects than the frames beside it. That is the exact failure the manifest exists to prevent,
    // so it is not left to be assumed away.
    if (!materialManifest_.empty()) {
        if (const scene::Composition* comp = engine_->composition()) {
            const std::string now = materialManifest(comp->scene()).dump(2);
            if (now != materialManifest_) {
                log::warn("render: the scene's objects changed during the render, so materials.json "
                          "describes the frames it was written beside and not the ones that "
                          "followed. Rewriting it as UNSTABLE; a per-class measurement over this "
                          "render is not valid");
                nlohmann::ordered_json unstable = nlohmann::ordered_json::parse(now, nullptr, false);
                if (!unstable.is_discarded()) {
                    unstable["stable"] = false;
                    unstable["reason"] = "the scene's object set changed during the render";
                    if (!api::writeFileAtomic(framesFolder() / "materials.json", unstable.dump(2) + "\n")) { // 113
                        // CA-017: the stable manifest would stay beside frames it does not describe
                        fail("cannot rewrite '" + (framesFolder() / "materials.json").string() + "' as UNSTABLE");
                    }
                }
            }
        }
    }
    if (video_) {
        if (auto r = video_->finish(); !r) {
            fail("video: " + r.error().message);
        }
    }
    // ADR-2445: every frame black is a render the GPU did not do (the first frames of a run that the watchdog ended)
    if (readBack_ > 0 && blackFrames_ == readBack_) {
        fail(fmt::format("every one of the {} frame(s) is entirely black: the GPU did not draw them", readBack_));
    }
    done_ = true;
    std::string error;
    {
        std::lock_guard lock(mutex_);
        error = error_;
    }
    const auto p = progress();
    if (context_.renderAborts() > abortsBefore_) {
        noteStopped(); // a buffer the frame's own checks found missing after it was submitted
    }
    if (error.empty()) {
        log::info("render complete: {} frames in {:.1f}s ({:.1f} fps), {} written, sequence hash {:016x}, GPU errors: {}",
                  p.framesReadBack, p.elapsedSeconds, p.renderFps, p.framesWritten, p.sequenceHash,
                  errors_.raised());
        // The structural check on ADR-186's lift, reported whether or not it looks right. An
        // entity counted coarse or skipped in an offline render is a distant character that froze
        // or stuttered in the deliverable -- the artifact the lift exists to remove.
        log::info("render: entity updates per frame, worst case -- full {}, coarse {}, skipped {}{}",
                  entityFullMax_, entityCoarseMax_, entitySkippedMax_,
                  (entityCoarseMax_ > 0 || entitySkippedMax_ > 0)
                      ? "  <-- the distance limits reached the simulation; distant bodies stuttered or froze"
                      : "  (every body simulated at full rate at every distance)");
    log::info("render: rig poses per frame, worst case -- posed {}, rate-limited {}, culled {}{}",
              rigPosedMax_, rigRateLimitedMax_, rigCulledMax_,
              (rigRateLimitedMax_ > 0 || rigCulledMax_ > 0)
                  ? "  <-- the rig ladder reached the deliverable; distant characters slid or glided"
                  : "  (every rig posed at its authored rate at every distance)");
        if (gpuFramesTimed_ > 0) {
            log::info("render: GPU time per frame (timestamps): {} frame(s) timed, mean {:.2f} ms, max {:.2f} ms",
                      gpuFramesTimed_, gpuMsSum_ / static_cast<double>(gpuFramesTimed_), gpuMsMax_);
        } else {
            log::info("render: GPU time per frame: not measured ({})",
                      renderer_ && renderer_->timeline().available() ? "no frame's timestamps landed"
                                                                     : "this device has no timestamp queries");
        }
        log::info("render: the render thread waited {:.2f}s for the GPU (readback ring full) and {:.2f}s for the "
                  "encoders (queue full)",
                  ring_ ? ring_->blockedSeconds() : 0.0, encoderWaitSeconds_);
        if (!errors_.clean()) {
            return avgen::fail("{} GPU error(s) during the render: {}", errors_.raised(), context_.lastError());
        }
        return {};
    }
    return avgen::fail("{}", error);
}

Result<void> RenderJob::settleGpu() {
    const gpu::WorkScope scope(context_, gpu::WorkDomain::Render); // ADR-3274
    if (!started_ || ring_ == nullptr) {
        return {};
    }
    if (auto r = drain(true); !r) {
        return r;
    }
    context_.waitForQueue();
    return {};
}

bool RenderJob::step(int maxFrames, double budgetSeconds) {
    const gpu::WorkScope scope(context_, gpu::WorkDomain::Render); // ADR-3274
    if (!started_ || done_) {
        return true;
    }
    gpu::setPipelinePhase("step");
    const auto begin = std::chrono::steady_clock::now();
    // Yielding: the job's previous frame is still on the GPU. Within the slice, look again shortly (the slice is the
    // host's to spend: the GPU's finishing a cheap frame should not cost a whole UI frame), past it, end the step.
    const auto retry = [&] {
        if (budgetSeconds <= 0.0 ||
            std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count() >= budgetSeconds) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        return true;
    };
    for (int i = 0; i < maxFrames; ++i) {
        if (cancelled_ || rendered_ >= total_) {
            break;
        }
        // Yielding: the temporal pre-roll's frames, which `start()` renders in one go (temporalPreRoll), one at a
        // time and each only when the job has nothing else on the GPU.
        if (preRollRendered_ < preRollTotal_) {
            if (!mayRenderDiscarded()) {
                if (retry()) {
                    continue;
                }
                break;
            }
            if (auto r = renderDiscarded(preRollRendered_ < preRollSim_,
                                         preRollConverges(preRollRendered_, preRollSim_, preRollStartSeconds_,
                                                          settings_.fps));
                !r) {
                fail(r.error().message);
                cancelled_ = true;
                break;
            }
            ++preRollRendered_;
            if (budgetSeconds > 0.0 &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count() >= budgetSeconds) {
                break;
            }
            continue;
        }
        if (preRollTotal_ > 0 && preRollFrames_ == 0) {
            if (!discardedLanded()) {
                if (retry()) {
                    continue;
                }
                break; // drainDiscarded, polled
            }
            preRollSimOnlyFrames_ = preRollSim_;
            preRollFrames_ = preRollTotal_;
            preRollSeconds_ = std::chrono::duration<double>(std::chrono::steady_clock::now() - preRollBegan_).count();
            log::info("render: temporal pre-roll -- {} frame(s) from {:.3f}s in {:.1f}s, so the history at {:.3f}s is a "
                      "play-through's (ring {}, clouds {}, particles {}; {} simulate-only)",
                      preRollTotal_, preRollStartSeconds_, preRollSeconds_, settings_.startSeconds, preRollRing_,
                      preRollClouds_, preRollParticles_, preRollSim_);
        }
        // ADR-2159: a `Play` render's history first, a frame at a time, in the same slices as the range.
        if (historyRendered_ < historyTotal_) {
            if (yielding_ && !mayRenderDiscarded()) {
                if (retry()) {
                    continue;
                }
                break;
            }
            if (auto r = renderDiscarded(); !r) {
                fail(r.error().message);
                cancelled_ = true;
                break;
            }
            ++historyRendered_;
            if (historyRendered_ == historyTotal_ && !yielding_) { // yielding: polled before the range's first frame
                if (auto r = drainDiscarded(); !r) {
                    fail(r.error().message);
                    cancelled_ = true;
                    break;
                }
            }
            if (budgetSeconds > 0.0 &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count() >= budgetSeconds) {
                break;
            }
            continue;
        }
        // Yielding: the range's frame is submitted when the job has nothing on the GPU (the history's last frames
        // landed, the previous frame read back) and the encoders have room for it.
        if (yielding_) {
            if (!discardedLanded()) {
                if (retry()) {
                    continue;
                }
                break;
            }
            if (auto d = drain(false); !d) {
                fail(d.error().message);
                cancelled_ = true;
                break;
            }
            if (ring_->inFlight() > 0 || (aovRing_ && aovRing_->inFlight() > 0)) {
                if (retry()) {
                    continue;
                }
                break;
            }
            std::lock_guard lock(mutex_);
            const std::size_t held = queue_.size() + hashQueue_.size();
            if (held > 0 && held + 1 + aovs_.size() > queueLimit_) {
                break;
            }
        }
        const auto r = renderOne();
        if (!r) {
            fail(r.error().message);
            cancelled_ = true;
            break;
        }
        if (!*r) {
            break; // ADR-2341: the frame hook's work is still running; this step is over
        }
        if (budgetSeconds > 0.0 &&
            std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count() >= budgetSeconds) {
            break;
        }
    }
    if (cancelled_ || rendered_ >= total_) {
        if (yielding_ && !outputSettled()) {
            return false; // finish() would wait for the readbacks and the encoders: polled, a step at a time
        }
        (void)finish();
        return true;
    }
    return false;
}

Result<void> RenderJob::run() {
    if (!started_) {
        if (auto r = start(); !r) {
            return r;
        }
    }
    auto lastLog = std::chrono::steady_clock::now();
    while (!done_) {
        (void)step(1);
        const auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(now - lastLog).count() >= 1.0 && !done_) {
            const auto p = progress();
            log::info("render: {}/{} frames ({:.0f}%), {:.1f} fps, hash {:016x}", p.framesRendered, p.framesTotal,
                      p.fraction() * 100.0, p.renderFps, p.lastFrameHash);
            lastLog = now;
        }
    }
    std::string error;
    {
        std::lock_guard lock(mutex_);
        error = error_;
    }
    if (!error.empty()) {
        return avgen::fail("{}", error);
    }
    if (!errors_.clean()) {
        return avgen::fail("{} GPU error(s) during the render: {}", errors_.raised(), context_.lastError());
    }
    return {};
}

void RenderJob::cancel() {
    cancelled_ = true;
    replay_.stop();
    spaceCv_.notify_all();
}

std::string RenderJob::startPhase() const {
    if (stage_ == StartStage::Prime) {
        return "loading";
    }
    return replay_.started() && !started_ ? replay_.describe(settings_.startSeconds) : std::string{};
}

RenderProgress RenderJob::progress() const {
    RenderProgress p;
    if (replay_.started()) { // the rest is the worker's to write
        p.framesTotal = total_;
        p.cancelled = cancelled_;
        return p;
    }
    p.framesRendered = rendered_;
    p.framesReadBack = readBack_;
    p.framesTotal = total_;
    {
        const std::lock_guard lock(mutex_);
        p.lastFrameHash = lastHash_;
        p.sequenceHash = sequenceHash_;
    }
    p.finished = done_;
    p.cancelled = cancelled_;
    p.preRollFrames = preRollFrames_;
    p.preRollSeconds = preRollSeconds_;
    p.preRollSkipped = preRollSkipped_;
    p.missing = missing_;
    p.replayedSeconds = windowed() ? replayWindow_ : 0.0;
    p.seamWarning = seamWarning_;
    p.particleSpawnsWithheld = ringWraps_;
    p.historyFrames = historyTotal_;
    p.historyFramesRendered = historyRendered_;
    if (started_) {
        p.elapsedSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt_).count();
        p.renderFps = p.elapsedSeconds > 0.0 ? static_cast<double>(rendered_) / p.elapsedSeconds : 0.0;
    }
    {
        std::lock_guard lock(const_cast<std::mutex&>(mutex_));
        p.framesWritten = written_;
        p.error = error_;
    }
    return p;
}

} // namespace avgen::app
