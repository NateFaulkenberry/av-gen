#pragma once

#include "gpu/error_tally.hpp"
#include "app/gpu_time_watch.hpp"

// An offline render (milestone 1.0, ADR-020): a dedicated Offline engine (fixed-step clock,
// precomputed analysis) drives a SceneRenderer into an offscreen target; every frame is read
// back through a gpu::ReadbackRing (the copy rides in the frame's command buffer and the render
// thread keeps submitting while the GPU finishes earlier frames), hashed in frame order, and
// handed to encoder threads (PNG or EXR) or the video writer. `step()` renders a bounded number
// of frames so the live application can run a job between UI frames; the headless CLI just loops
// until done. Frame f is rendered at time start + f / fps and depends on nothing but the project
// and f (ADR-012), so the per-frame hashes are the determinism check. EXR output reads the
// scene-linear RGBA16F image before tone mapping; PNG and video read the tone-mapped RGBA8.

#include "api/picture_change.hpp"
#include "app/replay_worker.hpp"
#include "app/engine.hpp"
#include "app/render_settings.hpp"
#include "params/timeline.hpp"
#include "app/contact_sound.hpp"
#include "app/render_audio.hpp"
#include "assets/video_writer.hpp"
#include "core/error.hpp"
#include "core/project_folder.hpp"
#include "gpu/readback.hpp"
#include "gpu/readback_ring.hpp"
#include "gpu/shader_library.hpp"
#include "gpu/slice_plan.hpp"
#include "rendering/composition_renderer.hpp"
#include "rendering/scene_renderer.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace avgen::rendering {
class RendererPrime;
}

namespace avgen::app {

// ADR-2341: what a frame hook says about the frame it was called for.
enum class FrameHookStatus : std::uint8_t {
    Ready,   // the frame may be encoded now
    Pending, // not yet: call the hook again, for the same frame, on the next step
};

struct RenderProgress {
    std::uint64_t framesRendered = 0;  // submitted to the GPU
    std::uint64_t framesReadBack = 0;  // read back and hashed (<= framesRendered while in flight)
    std::uint64_t framesTotal = 0;
    std::uint64_t framesWritten = 0;   // encoded and on disk / in the video
    double elapsedSeconds = 0.0;
    double renderFps = 0.0;            // frames rendered per second of wall time
    std::uint64_t lastFrameHash = 0;
    std::uint64_t sequenceHash = 0;    // FNV-1a over all frame hashes so far
    // ADR-2159, `history: play`: frames rendered from 0 up to the range's start and discarded, so the range opens
    // with the history a play-through had. Not counted in framesRendered or framesTotal.
    std::uint64_t historyFrames = 0;
    std::uint64_t historyFramesRendered = 0;
    // ADR-2235: the seek path's pre-roll (ADR-1932's ring, the clouds' history, the particles alive at the start):
    // frames rendered and discarded before the range, and the wall seconds they took. `preRollSkipped`: the render
    // was asked not to (RenderSettings::preRoll false), so its range opens without that history.
    std::uint64_t preRollFrames = 0;
    double preRollSeconds = 0.0;
    bool preRollSkipped = false;
    std::vector<std::string> missing; // ADR-3448: what the skipped pre-roll left out of the picture; empty: nothing
    double replayedSeconds = 0.0; // ADR-3352: the preview's bound, when it applied; 0: exact
    // ADR-2235: "continuous particle systems are not seam-exact: <names>" when a range starting after 0 has continuous
    // emitters live at its start (also logged as a warning, which the job result's `warnings` carries); else empty.
    std::string seamWarning;
    // ADR-2393: spawns, over the whole timeline up to the last frame, that the pool had no free slot for (withheld: the
    // newest are not born); 0 for every scene whose systems fit their pools. Set when the job finishes.
    std::uint64_t particleSpawnsWithheld = 0;
    bool finished = false;
    bool cancelled = false;
    std::string error;                 // first error, empty when none
    [[nodiscard]] double fraction() const {
        return framesTotal == 0 ? 0.0 : static_cast<double>(framesRendered) / static_cast<double>(framesTotal);
    }
};

// ADR-2159: how a range that does not start at 0 reaches its first frame. `Seek` (the default, and what every
// existing caller gets): the engine seeks to the start, plus ADR-1932's temporal pre-roll. `Play`: every frame from
// 0 to the start is rendered on the real renderer and discarded (an extension of the pre-roll to the whole history),
// so frame f of the range is frame (start * fps + f) of a render from 0 -- the same pixels, not approximately.
// Its cost grows with the start time, so it is spent in `step()`'s slices rather than in `start()`.
enum class RenderHistory : std::uint8_t { Seek, Play };

// ADR-2235 part 2: the frames a render must play before `start` for the particles a render from 0 would have alive
// there -- the longest lifetime among systems that can have live particles at `start` (a continuous emitter, or a
// burst within its lifetime before it; a route on the burst or the rate counts). 0 for a scene with none.
// `continuous` names the live systems that emit continuously (a rate, a standing burst, a route): their particles are
// not seam-exact. Since ADR-2393 (spawn-id seeding and ring slots) that is only a system the render cannot reproduce on
// the CPU: a scatter-anchored swarm (its spawn count depends on the camera), or one driven by a route the seek's replay
// cannot rebuild (a control, an entity, an envelope or a random source).
// `window` (ADR-3352, a preview; 0: none) is the furthest back the frames may begin; no system is walked back to where its
// pool was empty, and none is exact.
struct EmissionIndex;
struct ParticlePreRoll {
    std::uint64_t frames = 0;
    std::vector<std::string> alive; // every system that can have particles alive at `start`
    std::vector<std::string> continuous;
    // The exact-tier systems: their lifetime and the tracks that drive their emission (pointers into the engine's
    // timeline, valid while it is not edited -- i.e. for the pre-roll that asked).
    struct Exact {
        double life = 0.0;
        std::vector<const params::Track*> tracks;
    };
    std::vector<Exact> exact;
    // The emission table the plan reads (built on first use; the walk-back asks it, it does not scan the tracks).
    mutable std::shared_ptr<EmissionIndex> index;
    // The latest pre-roll start at or before `candidate` (seconds) from which every exact-tier system is exact: one on
    // which no exact system emits (a clock's first tick has dt = 0, so a rate owes nothing on it and a burst is born
    // without its first step of motion -- a render from 0 has neither problem on that frame, so the pre-roll must not
    // start on one), and before which each exact system's pool is provably empty (no emission in the lifetime before
    // it). Repeats both until neither moves it; never below 0, where the range is a render from 0.
    [[nodiscard]] double settleStart(double candidate, double fps) const;
};
[[nodiscard]] ParticlePreRoll particlePreRoll(Engine& engine, double start, double fps, double window = 0.0);

class TakeRender;

class RenderJob {
public:
    // `engine` must be an Offline engine with the project already loaded. `baseDir` resolves a
    // relative settings.outputPath (normally the project's folder).
    RenderJob(gpu::Context& context, gpu::ShaderLibrary& shaders, std::unique_ptr<Engine> engine,
              RenderSettings settings, std::filesystem::path baseDir);
    ~RenderJob();
    // ADR-3274: set when the render was refused or stopped for the GPU's sake, with what to do about it.
    [[nodiscard]] const std::optional<RenderRefusal>& refusal() const { return refusal_; }
    RenderJob(const RenderJob&) = delete;
    RenderJob& operator=(const RenderJob&) = delete;

    // Validates, resolves the range, sizes the renderer, creates the output, starts encoders.
    [[nodiscard]] Result<void> start();
    // Renders up to `maxFrames` frames (or until `budgetSeconds` of wall time is spent, when
    // > 0). Returns true when the job is complete (finish() has run) or failed.
    [[nodiscard]] bool step(int maxFrames = 1, double budgetSeconds = 0.0);

    // ---- yielding (the capture-freeze fix: a job stepped by a window's frame loop never waits on the GPU) ----------
    //
    // A job the frame loop steps for someone not at the editor (an agent's capture) must leave the frame its time. In
    // yielding mode every wait becomes a poll: `startSlice` starts the job a stage at a time (the warm-up's two frames
    // are submitted and polled, not read back), the temporal pre-roll's frames are rendered by `step` like a `Play`
    // history, at most one discarded or kept frame of the job is on the GPU when the next is submitted (so a frame of
    // the window's queues behind at most one of the job's), and the end of the job waits for its readback and its
    // encoders by polling. The GPU commands, their order and the engine's updates are the blocking job's exactly: the
    // frames are the same pixels. Before `start`/`startSlice`.
    void setYielding(bool on) { yielding_ = on; }
    [[nodiscard]] bool yielding() const { return yielding_; }
    // ADR-3352: a preview's bound on what is replayed before its frame, in seconds; 0 (the default) is everything from 0,
    // the render's own frames. A start inside the bound is exact and unmarked. Past it every seek, the particles'
    // pre-roll and their spawn numbering begin at most this far back, and `replayedSeconds` and a warning say so. For a
    // still or a check, never for a range that must join another. Not for `Play`. Before `start`/`startSlice`.
    void setReplayWindow(double seconds) { replayWindow_ = seconds; }
    // ADR-3354, yielding only: the engine is positioned on a worker thread (the warm-up's seek, then everything before the
    // range), so the window goes on drawing however far in the range is. While `replaying()`, the engine is the worker's.
    // `cancel` stops it at its next step; `holdReplay` makes it wait (a show runs) until the next `startSlice`. Destroying
    // the job stops it and waits for that step.
    [[nodiscard]] bool replaying() const { return replay_.working(); }
    void holdReplay() { replay_.hold(true); }
    void setReplayScope(ReplayWorker::Scope scope) { replay_.setScope(std::move(scope)); }
    // What passes cost, handed from one of this job's renderers to the next, and on to another job given the same book
    // (a rehearsal's takes): a new renderer knows nothing and would cut every large pass into bands and wait for each on
    // this thread. Set before the job starts.
    void setSliceBook(std::shared_ptr<gpu::SliceBook> book) { sliceBook_ = std::move(book); }
    // What the start is doing, while it replays; empty otherwise.
    [[nodiscard]] std::string startPhase() const;
    // Yielding only: one stage of `start()`. True once the job has started (then `step` renders it); false while a
    // stage waits for the GPU or has spent `budgetSeconds`; an error as `start()` returns it.
    [[nodiscard]] Result<bool> startSlice(double budgetSeconds);
    // Renders everything. Returns the first error, if any.
    [[nodiscard]] Result<void> run();
    void cancel(); // stops after the current frame; partial output is kept (video is finished)

    // Debug overlays to draw into the sequence (`--debug-draw`). Off by default, and off is what a
    // deliverable wants -- but a render is also the *only* place a lot of this engine can be looked
    // at, and until ADR-262 the overlays existed exclusively behind ImGui checkboxes, which meant
    // the one artefact everybody diagnoses from was the one artefact they could not appear in.
    void setDebugOptions(const rendering::DebugViewOptions& options) { debug_ = options; }
    // ADR-2159. Before `start()`.
    void setHistory(RenderHistory history) { history_ = history; }

    // ADR-2256: called for every frame of the range after the engine has been updated to its FrameTime and before the
    // renderer encodes it -- the one point where the scene a hybrid job traces is the scene this frame rasterises.
    // An error fails the job. Not called for the pre-roll and history frames, which are discarded (they draw raster
    // opaque, which only the temporal effects' history can see). Before `start()`.
    // ADR-2341: `Pending` says the frame's CPU work is not done yet (a hybrid job's trace runs on its own thread, so
    // the host that steps the job keeps answering calls). `step()` returns at once without encoding the frame, and the
    // next `step()` calls the hook again for the SAME frame: the engine is not ticked or updated again in between.
    using FrameHook = std::function<Result<FrameHookStatus>(Engine&, const FrameTime&, rendering::SceneRenderer&)>;
    void setFrameHook(FrameHook hook) { frameHook_ = std::move(hook); }
    // ADR-2256: waits until the GPU has finished every frame this job submitted and their readbacks are handed to the
    // encoders, so a caller can let go of the machine's GPU lock with nothing of its own still running on the device.
    [[nodiscard]] Result<void> settleGpu();
    [[nodiscard]] RenderHistory history() const { return history_; }

    [[nodiscard]] RenderProgress progress() const;
    [[nodiscard]] const RenderSettings& settings() const { return settings_; }
    // ADR-2235 test hooks for the discarded-frame throttle: the most discarded frames ever left in flight after a
    // submit, how many were still in flight when the range's first frame began (0: the pre-roll drained), and a cap
    // override so a test can show the limit is what bounds the peak (0 restores kDiscardedInFlight).
    [[nodiscard]] std::size_t discardedInFlightPeak() const { return discardedPeak_; }
    [[nodiscard]] std::size_t discardedInFlightAtRangeStart() const { return discardedAtRangeStart_; }
    void setDiscardedInFlightLimitForTest(std::size_t limit) { discardedLimit_ = limit; }
    // ADR-2235 (sim-only pre-roll): off plays every pre-roll frame through the whole renderer (the reference the test
    // compares against; AVGEN_PREROLL_ALL_FULL=1 does the same from outside). How many frames of the last pre-roll ran
    // simulate-only.
    void setSimOnlyPreRollForTest(bool on) { simOnlyPreRoll_ = on; }
    [[nodiscard]] std::uint32_t preRollSimOnlyFrames() const { return preRollSimOnlyFrames_; }
    // The renderer, for a test that reads the particle pools at the range's start (through the frame hook).
    [[nodiscard]] rendering::SceneRenderer& rendererForTest() { return *renderer_; }
    [[nodiscard]] const std::filesystem::path& outputPath() const { return output_; }
    [[nodiscard]] Engine& engine() { return *engine_; }
    // ADR-2206: the Draft treatments this render drew with ([] for a Full render), for the job's result metadata.
    [[nodiscard]] std::vector<rendering::DraftFeatureState> draftState() const {
        return renderer_ != nullptr && engine_ != nullptr ? renderer_->draftState(engine_->scene())
                                                          : std::vector<rendering::DraftFeatureState>{};
    }
    [[nodiscard]] double resolvedEndSeconds() const { return end_; }
    // Per-frame hashes of the frames read back so far, in frame order (determinism checks).
    [[nodiscard]] const std::vector<std::uint64_t>& frameHashes() const { return frameHashes_; }
    // ADR-3206: each of those frames' mean brightness as written, 0..255. Empty for EXR, which is the picture before the
    // tone curve and not what a viewer sees.
    [[nodiscard]] const std::vector<double>& frameBrightness() const { return frameBrightness_; }
    // ADR-3209: how much of the picture changed between those frames. Empty for EXR.
    [[nodiscard]] const api::PictureChange& pictureChange() const { return pictureChange_.result(); }
    // A number no other job in this process has had. The editor needs to know when the job it is
    // showing frames from has been replaced, and the pointer will not tell it: a queue starts the
    // next job in the same UI frame the last one finished, and `new` can hand back the address the
    // one just destroyed was at. That would leave the previous render's last frame on the panel
    // labelled as the new render's live one, which is the exact thing the preview must never do.
    [[nodiscard]] std::uint64_t id() const { return id_; }

    // ---- watching the frames go out (ADR-320) --------------------------------------------------
    //
    // A downscaled copy of the frame that was just hashed, held until the next one replaces it.
    // The point of the feature is that these are *the deliverable's own pixels* -- the ones the
    // encoder is about to write -- and not a second render of the same moment, so the copy is
    // taken from the same buffer the hash was taken from and carries that hash with it. If the
    // hash here is not the hash `frameHashes()[index]` reports, the preview is showing something
    // else and says so (ADR-182: the probe has to be able to fail).
    struct FramePreview {
        std::uint32_t width = 0;        // the copy's size, <= kPreviewMaxDimension in each axis
        std::uint32_t height = 0;
        std::uint32_t sourceWidth = 0;  // the deliverable's size this was point-sampled from
        std::uint32_t sourceHeight = 0;
        std::uint32_t step = 1;         // source pixels per preview pixel, in each axis
        std::uint64_t index = 0;        // the frame's number in the sequence
        std::uint64_t hash = 0;         // the deliverable's own frame hash for that frame
        // The source was scene-linear RGBA16F (an EXR render), so `rgba` is not a copy of the
        // file's bytes: it is the file's floats clamped to 0-1 and sRGB-encoded. The project's
        // tone map is a GPU shader and is not applied. The UI has to say so.
        bool linearSource = false;
        std::vector<std::uint8_t> rgba;  // width * height * 4, top-left origin, display-encoded
        [[nodiscard]] bool valid() const { return width > 0 && height > 0 && !rgba.empty(); }
    };
    // The long axis of the copy. A preview is a convenience and the render is the deliverable, so
    // this is small on purpose: 480 is more than the Render panel has room for and it is what
    // makes the per-frame cost a rounding error rather than a second full-resolution image.
    static constexpr std::uint32_t kPreviewMaxDimension = 480;

    // Off is the default and off is free: `handleFrame` does one relaxed load and nothing else.
    // Safe to call from another thread while the render runs.
    void setPreviewEnabled(bool on) { previewEnabled_.store(on, std::memory_order_relaxed); }
    [[nodiscard]] bool previewEnabled() const { return previewEnabled_.load(std::memory_order_relaxed); }
    // Moves the most recent frame out, if one has arrived since the last call. False means nothing
    // new -- the caller keeps whatever it already had rather than being handed a repeat. Never
    // blocks for longer than a pointer swap.
    [[nodiscard]] bool takePreview(FramePreview& out);
    // Frames copied, and frames that were copied and then replaced before anyone came for them.
    // The second number is the drop policy working, not a fault: the UI cannot show 60 a second.
    [[nodiscard]] std::uint64_t previewTapped() const;
    [[nodiscard]] std::uint64_t previewDropped() const;
    // Wall time spent inside the tap, summed over the render. Here because "it does not slow the
    // render down" is a claim, and a claim about cost that cannot be read off the thing itself is
    // measured by subtracting two noisy end-to-end timings on a machine five other processes are
    // using. Only accumulated while the preview is on, so it costs an off render nothing.
    [[nodiscard]] double previewSeconds() const;

private:
    struct Pending {
        std::uint64_t index = 0;
        gpu::Image8 image;  // PNG / video
        gpu::ImageF imageF; // EXR
        // ADR-242. Empty for the beauty frame; otherwise the AOV this image is, and whether its
        // EXR is written as half or as 32-bit float. Depth in metres and an integer identifier are
        // not representable in half -- a half carries integers exactly only to 2048, and a far
        // plane is hundreds of metres -- so those two are written wide and the rest are not.
        std::string aov;
        bool aovHalf = true;
        bool linear = false; // the beauty frame is `imageF` (ADR-3374)
        bool write = true;   // ... and goes to the encoders once hashed
    };
    // One auxiliary target to export: what to call it, where to get it, how it is laid out, and
    // what has to happen to it before it is a file somebody else can use.
    //
    // `decodeNormal` is not an optional nicety. The normal target is **octahedral**: the scene pass
    // writes `vec4(octEncode(n), roughness, flags)`, so its red and green are an encoded pair and
    // not the x and y of anything. Copied out raw it is a pass no compositor can read, and it looks
    // entirely plausible while being useless. The test that asserts a unit vector is what found it.
    struct AovSource {
        std::string name;
        const wgpu::Texture* texture = nullptr;
        gpu::ReadbackRing::Format format = gpu::ReadbackRing::Format::Rgba16Float;
        bool half = true;
        bool decodeNormal = false;
    };
    // The CPU half of `octDecode` in shaders/common.wgsl, applied in place to an RGBA float image:
    // rg is the encoded normal and b is roughness, and the result is xyz world normal with the
    // roughness moved into alpha -- which is the layout the name `normal` promises.
    static void decodeNormalRoughness(gpu::ImageF& image);
    // ADR-251: box-average a supersampled HDR frame down to the output size. Not static: it needs
    // `settings_.width`/`height` to know what it is resolving to.
    void resolveToOutput(gpu::ImageF& image);
    // True when the frame was encoded; false when the frame hook said Pending (the frame is held for the next step).
    [[nodiscard]] Result<bool> renderOne();
    FrameHook frameHook_;
    std::optional<FrameTime> heldFrame_;
    // ADR-2343: the GPU's per-frame time from the renderer's timestamp timeline, for the completion log.
    void sampleGpuTime();
    bool gpuBaselined_ = false;
    std::uint64_t gpuFramesSeen_ = 0;
    std::uint64_t gpuFramesTimed_ = 0;
    double gpuMsSum_ = 0.0;
    double gpuMsMax_ = 0.0; // ADR-2341: the frame a Pending hook holds, re-offered on the next step
    // The stages `start()` runs in one go and `startSlice` one at a time.
    [[nodiscard]] Result<void> startSetup();
    [[nodiscard]] Result<void> startWarmEngine(); // the engine's half, on the worker
    [[nodiscard]] Result<void> startWarmTarget();
    [[nodiscard]] Result<void> startRenderer();
    [[nodiscard]] Result<void> startRendererSetup();
    [[nodiscard]] Result<void> startOutputs();
    [[nodiscard]] Result<void> startPosition();
    void startEncoders();
    // Yielding: the queue-done future of the job's newest submission is complete (polled, never waited on), and the
    // discarded frames' futures that have landed are dropped.
    [[nodiscard]] bool gpuIdlePolled();
    [[nodiscard]] bool discardedLanded();
    // Yielding: a discarded frame of the pre-roll or the history may be submitted now (none of the job's is on the GPU).
    [[nodiscard]] bool mayRenderDiscarded();
    // The lit features this job's renderers start with (rendering::foreseenLitFeatures of the engine's snapshot).
    [[nodiscard]] std::uint32_t foreseenFeatures() const;
    // Yielding: the readbacks are in and the encoders have written every frame (polled).
    [[nodiscard]] bool outputSettled();
    bool yielding_ = false;
    double replayWindow_ = 0.0;
    ReplayWorker replay_; // destroyed after the destructor has stopped it and waited
    [[nodiscard]] bool windowed() const {
        return replayWindow_ > 0.0 && history_ == RenderHistory::Seek && settings_.startSeconds > replayWindow_;
    }
    enum class StartStage : std::uint8_t {
        Setup, Prime, WarmRenderer, WarmEngine, WarmSubmit, WarmWait, WarmCompile, Renderer, RendererSetup, Outputs, Position, Textures, Started
    };
    std::unique_ptr<rendering::RendererPrime> prime_; // yielding: StartStage::Prime
    int initPart_ = 0; // yielding: the next SceneRenderer::initPart of the renderer being made
    StartStage stage_ = StartStage::Setup;
    std::unique_ptr<rendering::SceneRenderer> warm_; // the warm-up's throwaway renderer, between yielding stages
    std::shared_ptr<gpu::SliceBook> sliceBook_ = std::make_shared<gpu::SliceBook>(); // setSliceBook
    // ADR-3374, yielding: the scene's mip chains, built once on worker threads and given to both renderers.
    std::shared_ptr<rendering::SceneMips> mips_;
    FrameTime warmTime_{};
    int warmFrames_ = 0;
    int warmPieces_ = 0;        // yielding: the frames that stopped part-way, measuring (ADR-1805)
    bool warmWaited_ = false;   // yielding: the warm-up drew before some of its programs were compiled
    bool warmMeasured_ = false; // yielding: it drew once more after that
    std::chrono::steady_clock::time_point warmCompileBegan_{}; // yielding: when the warm-up's variants were first waited on
    wgpu::Texture warmTarget_;
    std::optional<wgpu::Future> gpuIdle_; // yielding: the newest submission's queue-done future
    std::optional<std::chrono::steady_clock::time_point> baselineIdleAt_; // yielding: the ADR-2343 baseline's idle
    // Yielding: the temporal pre-roll's frames, rendered by `step` before the range (and before a Play history).
    std::uint32_t preRollTotal_ = 0;
    std::uint32_t preRollRendered_ = 0;
    std::uint32_t preRollSim_ = 0;
    double preRollStartSeconds_ = 0.0;
    std::uint64_t preRollRing_ = 0, preRollClouds_ = 0, preRollParticles_ = 0;
    std::chrono::steady_clock::time_point preRollBegan_{};
    std::uint64_t handedToEncoders_ = 0; // frames and AOVs queued for the encoders (written_ counts them out)
    // ADR-1932: the temporal history's pre-roll -- the frames before the range that the ring reads, rendered on the
    // real renderer and discarded, so a render of a range draws its first frame with the history a play-through had.
    [[nodiscard]] Result<std::uint32_t> temporalPreRoll();
    // ADR-2393: the spawn ring's S for every particle system at `atSeconds`, computed on the CPU by playing the engine
    // from 0 (no rendering) and handed to the particle renderer, so a range's slots, seeds and draw order are a render
    // from 0's.
    [[nodiscard]] Result<void> applySpawnBase(double atSeconds);
    [[nodiscard]] Result<void> renderDiscarded(bool simulateOnly = false, bool converge = true);
    // ADR-2235: a discarded frame has no readback to throttle it, so nothing held the CPU back -- a 43-frame pre-roll
    // queued every frame on the GPU at once and the range's first readback waited behind all of them, past the
    // ring's 10 s timeout (Neon Dreams at 1080p: "readback ring: timed out waiting for frame 0"). Each discarded
    // frame keeps its queue-done future here; renderDiscarded waits on the oldest past kDiscardedInFlight, and
    // drainDiscarded waits on all of them before the range's first frame.
    static constexpr std::size_t kDiscardedInFlight = 2;
    std::deque<wgpu::Future> discardedInFlight_;
    std::size_t discardedLimit_ = 0;
    bool simOnlyPreRoll_ = true;
    std::uint32_t preRollSimOnlyFrames_ = 0;
    std::size_t discardedPeak_ = 0;
    std::size_t discardedAtRangeStart_ = 0;
    [[nodiscard]] Result<void> drainDiscarded();
    // ADR-2159: where a `Play` render starts playing (the frame-aligned time at or below 0 + the history's length,
    // which is `startSeconds` minus a whole number of frames), and how many frames it discards before the range.
    [[nodiscard]] double playStartSeconds() const;
    [[nodiscard]] std::uint64_t playHistoryFrames() const;
    // The next frame of the job's clock, or of its take: the engine is updated to it.
    [[nodiscard]] Result<FrameTime> advance();
    // Hands completed readbacks to the encoders; `all` waits for every frame in flight first.
    [[nodiscard]] Result<void> drain(bool all);
    void handleFrame(gpu::ReadbackRing::Frame frame);
    [[nodiscard]] Result<void> finish();
    void encoderLoop();
    // ADR-3374: a frame's hash is a second pass over every byte of it, so it is taken on a thread of its own, in frame
    // order, between the readback and the encoders. The hashes are the ones taken on the render's thread before.
    void hasherLoop();
    void stopHasher(); // hashes what is left, then joins
    // ADR-320's tap, on the hasher's thread. `frame` is **const** on purpose: the one way a preview could reach the
    // deliverable is by converting the float image in place to save an allocation.
    void capturePreview(const Pending& frame, std::uint64_t hash);
    void fail(std::string message);

    const std::uint64_t id_;
    gpu::Context& context_;
    gpu::ShaderLibrary shaders_; // forRenders() of the one given
    std::unique_ptr<Engine> engine_;
    std::unique_ptr<TakeRender> take_; // after engine_, which it plays into
    RenderSettings settings_;
    std::filesystem::path baseDir_;
    std::filesystem::path output_;
    FolderWatch framesFolder_; // ADR-3414: held open, so the frames stay together when the project is renamed meanwhile
    [[nodiscard]] std::filesystem::path framesFolder() const;
    std::unique_ptr<rendering::SceneRenderer> renderer_;
    rendering::DebugViewOptions debug_{}; // `--debug-draw`; every flag false by default
    RenderHistory history_ = RenderHistory::Seek;
    std::uint64_t preRollFrames_ = 0;   // ADR-2235
    double preRollSeconds_ = 0.0;
    bool preRollSkipped_ = false;
    std::vector<std::string> missing_;
    std::string seamWarning_;
    std::uint64_t ringWraps_ = 0;     // ADR-2393: spawns withheld
    double spawnBaseSeconds_ = 0.0;   // ADR-2393: the CPU pass's wall time
    std::uint64_t historyTotal_ = 0;    // ADR-2159: frames to discard before the range (Play)
    std::uint64_t historyRendered_ = 0;
    // The 2D composition (ADR-083), installed as the renderer's overlay exactly as the live path
    // installs it. The offline frame is the live frame plus a fixed clock; the composition must
    // not be one of the differences.
    std::unique_ptr<rendering::CompositionRenderer> compositor_;
    std::unique_ptr<gpu::ReadbackRing> ring_; // after renderer_: destroyed (and flushed) first
    // ADR-242: a SECOND ring, deliberately not the beauty ring. That one hands frames back in
    // enqueue order and the job's sequence hash is built from that order, so interleaving five more
    // copies per frame into it would corrupt the determinism check -- the one thing an offline
    // render exists to be able to prove. Three slots, which is also the back-pressure: an AOV
    // enqueue blocks until a slot frees, which bounds how many float images can pile up at once.
    std::unique_ptr<gpu::ReadbackRing> aovRing_;
    std::vector<AovSource> aovs_;
    // ADR-186 says an offline render lifts the live distance limits, and the job logs that it is
    // doing so. A log line is not evidence that a thing happened -- this repository has an ADR
    // about a supersample fix that logged "2.00x" while doing nothing -- so the entity world's own
    // structural counters are carried out with the render and reported beside the frame count.
    // `coarse` or `skipped` above zero in a render means the lift did not reach the simulation,
    // whatever the log said.
    std::size_t entityCoarseMax_ = 0;
    std::size_t entitySkippedMax_ = 0;
    std::size_t entityFullMax_ = 0;
    // The rig half of the same question. `RigStats` has carried these three since ADR-086 and
    // nothing has ever read them either. A rig counted rateLimited or culled in a render is a
    // distant character posed at 15 Hz (feet sliding) or not posed at all (gliding in a frozen
    // pose) in the deliverable -- the *other* artifact reported, and not the one the entity
    // counters above can see.
    std::uint32_t rigRateLimitedMax_ = 0;
    std::uint32_t rigCulledMax_ = 0;
    std::uint32_t rigPosedMax_ = 0;
    // Where the AOV files go. For a sequence that is the output directory; for a VIDEO render
    // `output_` is a file, and writing `<movie.mov>/frame_000000.normal.exr` inside it is not a
    // path. A video with AOVs beside it is a real request -- the passes are for the compositor,
    // and the movie is for everyone else -- so the directory is resolved once, here.
    std::filesystem::path aovDir_;
    // ADR-277: the post chain's intermediates for the frame just submitted, read back and written
    // as scene-linear EXRs beside a manifest. Synchronous, and only when --post-stages named a
    // directory.
    [[nodiscard]] Result<void> writePostStages();
    // ADR-256: what `materials.json` said at `start()`. Kept so `finish()` can re-derive it and
    // say so if the scene's object set moved under the render -- a mapping that ships with the
    // frames can only be trusted if the frames it shipped with are the frames it described.
    std::string materialManifest_;
    wgpu::Texture ldr_;                       // tone-mapped RGBA8 target (CopySrc)
    wgpu::TextureView ldrView_;
    ContactSoundWork contactSounds_;
    RenderAudio videoAudio_; // before the writer, which reads it until it is done
    std::unique_ptr<assets::VideoWriter> video_;
    std::unique_ptr<FixedStepClock> clock_;
    double end_ = 0.0;
    std::uint64_t total_ = 0;
    std::uint64_t rendered_ = 0;
    std::uint64_t readBack_ = 0;
    double encoderWaitSeconds_ = 0.0; // render thread blocked on a full encoder queue
    std::uint64_t sequenceHash_ = 14695981039346656037ull;
    std::uint64_t lastHash_ = 0;
    GpuTimeWatch gpuWatch_;           // ADR-2445: each frame's GPU time, to tell a GPU failure from a cut to black
    std::uint64_t timingsSeen_ = 0;   // the timeline's completed-frame count at the last reading
    std::uint64_t timingsPaired_ = 0; // readings given to frames so far, in submission order
    std::optional<RenderRefusal> refusal_; // ADR-3274: why it was refused, or stopped by macOS
    // Whether this process may start a render now, and the frame just encoded was all submitted and run.
    [[nodiscard]] Result<void> mayStart();
    [[nodiscard]] Result<void> frameWentThrough(const rendering::SceneRenderer& renderer);
    void noteStopped();
    std::uint64_t abortsBefore_ = 0;
    gpu::ErrorWindow errors_;         // ADR-3274: the GPU errors since this job began
    std::uint64_t errorsSeen_ = 0;    // ... of which had been seen after the last frame
    void sampleGpuTimes();
    std::uint64_t blackFrames_ = 0; // ADR-2445: frames read back entirely black (a failure when all of them are, or after a lit one)
    std::vector<std::uint8_t> noiseCeilings_; // ADR-2471: per submitted frame, the most its grain and dither alone can write
    float lastMeanSample_ = 0.0f; // ADR-2421: a coarse mean of the last frame written, to catch a silent black frame
    std::vector<std::uint64_t> frameHashes_;
    std::vector<double> frameBrightness_;
    api::PictureChangeMeter pictureChange_;
    // ADR-320. `previewScratch_` is where the copy is built, outside the lock and reusing last
    // frame's allocation; `preview_` is what a caller takes. One frame of each, because the drop
    // policy is "keep the newest" -- a queue would grow whenever the UI is slower than the render,
    // which is every render.
    std::atomic<bool> previewEnabled_{false};
    mutable std::mutex previewMutex_;
    FramePreview preview_;
    FramePreview previewScratch_;
    bool previewFresh_ = false;
    std::uint64_t previewTapped_ = 0;
    std::uint64_t previewDropped_ = 0;
    double previewSeconds_ = 0.0;
    std::chrono::steady_clock::time_point startedAt_;
    bool started_ = false;
    bool done_ = false;
    std::atomic<bool> cancelled_{false};

    // Encoder threads: PNG frames are independent (any thread, any order); video frames must be
    // written in order by one thread, so the queue is consumed by one thread in that case.
    std::vector<std::thread> encoders_;
    mutable std::mutex mutex_;
    std::thread hasher_;
    std::condition_variable hashCv_;
    std::deque<Pending> hashQueue_;
    bool hashing_ = false;
    bool stopHasher_ = false;
    std::condition_variable cv_;
    std::condition_variable spaceCv_;
    std::deque<Pending> queue_;
    std::size_t queueLimit_ = 8;
    bool stopEncoders_ = false;
    std::uint64_t written_ = 0;
    std::string error_;
};

} // namespace avgen::app
