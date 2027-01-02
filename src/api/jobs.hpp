#pragma once

// Render and capture jobs (ADR-2159, Engine API stage S6; 02-session-api.md sections 3.6 and 8).
//
// Ownership is split the way the plan splits it:
//   - the SESSION owns the job RECORDS (`JobTable`): id, the request, the snapshot it renders, outputs, progress,
//     the result, the error. The table is thread-safe: the reader thread of `avgen serve` waits on it
//     (`job.wait` blocks the caller, never the host thread), the host thread writes it;
//   - the HOST owns the GPU work: the device, the shaders, the `RenderJob` objects, the FIFO, the machine's GPU
//     lock, and the stepping between pumps (api/engine_host.hpp). It reaches the GPU through a `RenderBackend`,
//     which lives in the application layer (app/offline_render.hpp) because avgen_core cannot link a device.
//     A host without one cannot render, which is what keeps every CPU-only command device-free by construction.
//
//   render.* call --> Queued --> Preparing --> Running --> Succeeded
//                     (FIFO)     (load the     (slices      | Failed    (error; partial outputs listed)
//                                snapshot,     between      | Cancelled (job.cancel; partial outputs listed)
//                                GPU lock,     pumps)
//                                device,
//                                compile)

#include "ai/tool_api.hpp"
#include "api/picture_change.hpp"
#include "app/render_settings.hpp"
#include "core/error.hpp"
#include "core/project_folder.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ai {
class CancelToken;
} // namespace avgen::ai

namespace avgen::api {

enum class JobState : std::uint8_t { Queued, Preparing, Running, Succeeded, Failed, Cancelled };
[[nodiscard]] const char* jobStateName(JobState state);
[[nodiscard]] bool jobFinished(JobState state);

struct JobRecord {
    std::string id;     // "job-3"
    std::string tool;   // render.capture, render.start
    std::string kind;   // capture, sequence
    JobState state = JobState::Queued;
    std::string phase = "queued"; // what it is doing now, in words a client can show
    double progress = 0.0;        // 0..1 over the whole job
    std::uint64_t framesDone = 0; // frames of the range rendered
    std::uint64_t framesTotal = 0;
    nlohmann::json request = nlohmann::json::object(); // the normalised arguments
    std::string snapshot;                               // the project copy it renders (reported in provenance)
    // ADR-2163: what it renders, fixed at submit: engine, session, project revisions, transaction, document hashes,
    // snapshot, effective tier. `transaction.state` follows the transaction (open, committed, rolled-back).
    nlohmann::json provenance = nlohmann::json::object();
    // ADR-2180: waiting for another process's machine GPU lock. job.wait does not count this time against its
    // timeout: the lock wait has its own limit (AVGEN_GPU_LOCK_TIMEOUT), after which the job fails BUSY.
    bool waitingForLock = false;
    std::string lockHolder; // who holds it, as the lock says, while waitingForLock
    // ADR-2341: a hybrid job's trace as it runs: {active, stage, frame, samplesDone, samplesTotal, framesTraced}.
    // `active` is true while a frame traces on the CPU (the job keeps the GPU lock); `stage` is TraceJob's
    // name for what it is doing (building scene, building acceleration, rendering, denoising); `frame` the range frame
    // being traced. Null for a raster job.
    nlohmann::json trace = nullptr;
    nlohmann::json outputs = nlohmann::json::array();   // [{path, frame?, sha256, bytes}], partial ones too
    nlohmann::json result = nullptr;                    // on success: hashes, timing, lock, warnings
    std::optional<ai::ToolError> error;
    bool cancelRequested = false;
    std::chrono::system_clock::time_point created{};
    std::chrono::system_clock::time_point finished{};

    [[nodiscard]] nlohmann::json toJson() const;
};

// ADR-3414: every path in `value` that lies in a folder that was moved, with its new name.
void movePaths(nlohmann::json& value, const FolderMove& move);

class JobTable {
public:
    // Called (outside the table's lock) on every state or phase change, and on progress at most every
    // `kProgressPeriod`: the event a transport turns into `notifications/progress`.
    using Listener = std::function<void(const nlohmann::json& event)>;
    static constexpr std::chrono::milliseconds kProgressPeriod{250};

    // A new Queued record. Returns its id.
    [[nodiscard]] std::string create(std::string tool, std::string kind, nlohmann::json request,
                                     std::string snapshot);
    // Changes a record under the lock, then wakes waiters and tells the listener. False for an unknown id.
    bool update(const std::string& id, const std::function<void(JobRecord&)>& change);
    [[nodiscard]] std::optional<JobRecord> get(const std::string& id) const;
    [[nodiscard]] std::vector<JobRecord> list() const;
    // Asks a job to stop. False when there is no such job or it has already finished.
    bool requestCancel(const std::string& id);
    [[nodiscard]] bool cancelRequested(const std::string& id) const;
    // ADR-3414: the project's folder was renamed or moved: the records' paths in it (the request, the outputs, the result).
    void projectMoved(const FolderMove& move);
    // Forgets a record (a submission the host refused: the call failed, so no job exists).
    void discard(const std::string& id);
    // Blocks the CALLING thread until the job finishes, `timeout` passes or `cancel` fires. The record as it is
    // then; nothing for an unknown id.
    // ADR-2180: with `exemptLockWait` (job.wait's), time the job spends waiting for another process's GPU lock does
    // not use up `timeout`; without it (a host thread's short nap between its own steps) the timeout is wall time.
    [[nodiscard]] std::optional<JobRecord> wait(const std::string& id, std::chrono::milliseconds timeout,
                                                const ai::CancelToken* cancel = nullptr,
                                                bool exemptLockWait = true) const;
    // Jobs not yet finished.
    [[nodiscard]] std::size_t unfinished() const;
    void setListener(Listener listener);
    // ADR-2161: ids are "<prefix>job-N"; the session sets its uid as the prefix so ids are unique beyond it.
    void setIdPrefix(std::string prefix);

private:
    mutable std::mutex mutex_;
    mutable std::condition_variable changed_;
    std::map<std::string, JobRecord> jobs_;
    std::vector<std::string> order_;
    std::map<std::string, std::chrono::steady_clock::time_point> lastProgressEvent_;
    std::uint64_t next_ = 1;
    std::string prefix_;
    std::shared_ptr<Listener> listener_;
};

// ---- the GPU half's seam ---------------------------------------------------------------------------------

enum class RenderFormat : std::uint8_t { Png, Exr, Video };
[[nodiscard]] const char* renderFormatName(RenderFormat format);

// `play`: render (and discard) every frame from 0 up to the range's start, so the first frame has the history a
// play-through had. `seek`: jump to the start (the engine's seek, plus RenderJob's temporal pre-roll).
enum class RenderHistory : std::uint8_t { Play, Seek };
[[nodiscard]] const char* renderHistoryName(RenderHistory history);

// ADR-2341: which renderer a job draws with. `raster` is every job before it. `hybrid` is traced-opaque mode
// (ADR-2254..2259): the CPU path tracer draws the opaque surfaces and the raster everything else around them.
// `pathtrace` (the tracer alone) is listed by render.renderers and capability.list but is not a job renderer yet:
// `avgen --pathtrace` renders it.
enum class Renderer : std::uint8_t { Raster, Hybrid };
[[nodiscard]] const char* rendererName(Renderer renderer);

// A hybrid job's trace: the project's "pathtrace" block (ADR-366) with the request's `pathtrace` object on top,
// validated at submit as PathTraceSettings validates the block.
struct RenderTrace {
    std::uint32_t samples = 32;
    std::uint32_t bounces = 3;
    std::uint64_t seed = 0x853c49e6748fea9bULL;
    std::uint32_t threads = 0; // 0: every core
    bool denoise = false;
};

// What a job that is still being prepared says it is doing; written by the worker, read by the host each frame.
struct JobNote {
    std::mutex mutex;
    std::string text;
    double progress = 0.0; // 0..1 of the whole job
};

struct RenderRequest {
    std::string jobId;
    bool capture = false;                 // one frame, written to `file`
    std::filesystem::path project;        // the snapshot (a project copy in the session's scratch directory)
    std::filesystem::path outputDir;      // where the RenderJob writes: the sequence folder, or a staging folder
    std::filesystem::path file;           // capture: the PNG/EXR to deliver; video: the movie
    RenderFormat format = RenderFormat::Png;
    double startSeconds = 0.0;
    double endSeconds = 0.0;              // exclusive
    double fps = 24.0;
    std::uint32_t width = 960;
    std::uint32_t height = 540;
    std::string tier;                     // empty: the project's
    RenderHistory history = RenderHistory::Play;
    // ADR-2206: what the render looks through and which view it draws. Both ride on the request, never in the
    // snapshot. `cameraSource` is how the caller named the camera: shot, viewport, named, pose or move (ADR-2770: a camera move that belongs to this render).
    app::RenderCamera camera;
    std::string cameraSource = "shot";
    rendering::ViewMode view = rendering::ViewMode::Full;
    Renderer renderer = Renderer::Raster;
    RenderTrace trace; // renderer: hybrid only
    std::filesystem::path takeDir;        // ADR-3340: the take to render; empty: the project's own clock
    double takeOffsetMs = 0.0;
    bool preRoll = true;                  // ADR-2235: false skips the seek path's pre-roll (quick previews; recorded)
    // ADR-3187 (shader.check): the shader layer of this name in the snapshot is compiled and probed alone, off-screen,
    // before the capture; a layer that fails is reported in the outcome's `shaderCheck` and nothing is rendered.
    std::string shaderProbe;
    // ADR-3352: a preview replays at most this much before its frame (seconds; 0: all of it, from 0).
    double replayWindowSeconds = 0.0;
    // ADR-3360, rehearsal.run: the tool's arguments. The job plays the made-up notes into its own copy, compares, and
    // draws the strongest moment with them (`file`) and without (beside it). Null for any other job.
    std::shared_ptr<const nlohmann::json> rehearsal;
    std::shared_ptr<std::atomic<bool>> stop; // set when the rehearsal must end: a cancel, or a show starting
    std::shared_ptr<JobNote> note;           // null: the job says nothing while it is prepared
};

// ADR-3352. What is replayed before a preview's frame when it is not all of it, and how far in a still keeps the frame a
// sequence has: a song's length and more.
inline constexpr double kPreviewReplaySeconds = 60.0;
inline constexpr double kExactStillSeconds = 600.0;
// The bound for a frame at `seconds` that is exact up to `exactSeconds`; 0 when it is exact.
[[nodiscard]] constexpr double previewReplayWindow(double seconds, double exactSeconds) {
    return seconds > exactSeconds ? kPreviewReplaySeconds : 0.0;
}
// The sentence a tool that evaluates such a frame without drawing it answers with.
inline constexpr const char* kPreviewReplayNote =
    "this is far into the project, so it was worked out from the last 60 seconds only: characters and anything else that "
    "builds up over time may not stand exactly where a render has them";

// ADR-2206: {source, name?, pose?, move?} -- how a render request named its camera (api/render_tools.cpp).
[[nodiscard]] nlohmann::json renderCameraJson(const RenderRequest& request);

struct GpuJobProgress {
    std::string phase;            // "history", "rendering", "finishing"
    std::uint64_t framesDone = 0; // of the range
    std::uint64_t framesTotal = 0;
    std::uint64_t historyDone = 0; // discarded frames before the range (history: play)
    std::uint64_t historyTotal = 0;
    std::uint64_t framesWritten = 0;
    // ADR-2341, a hybrid job: a frame's trace runs on the CPU (the job has settled its GPU work and keeps the
    // machine's GPU lock), in TraceJob's stage names, with the frame's samples so far.
    // A job of several parts says which it is on, and how far through the whole of it is.
    std::string note;
    double overall = 0.0;
    bool tracing = false;
    std::string traceStage;          // building scene, building acceleration, rendering, denoising
    std::uint64_t framesTraced = 0;
    std::uint32_t samplesDone = 0;   // of the frame being traced
    std::uint32_t samplesTotal = 0;  // per frame
};

struct GpuJobOutcome {
    bool cancelled = false;
    std::string error; // empty on success
    std::vector<std::uint64_t> frameHashes;
    std::vector<double> frameBrightness; // ADR-3206: per frame, 0..255 as written; empty for EXR
    PictureChange pictureChange;         // ADR-3209: of the same frames
    std::uint64_t sequenceHash = 0;
    std::uint64_t framesWritten = 0;
    std::uint64_t gpuErrors = 0;
    std::uint64_t pipelinesCreated = 0; // pipeline creations that landed during start, compiled or from a cache
    std::vector<rendering::DraftFeatureState> draftFeatures; // ADR-2206: the treatments a Draft render drew with
    // ADR-2341, a hybrid job: {renderer, samples, bounces, seed, threads, denoise, framesTraced, traceSeconds,
    // denoiseSeconds, interruptions, drawnPlain (ADR-3345: names)} and `coverage`, the first traced frame's capability rows as render.coverage reports them.
    // Null for a raster job.
    nlohmann::json trace = nullptr;
    std::uint64_t preRollFrames = 0;    // ADR-2235: frames played and discarded before a seek range
    double preRollSeconds = 0.0;
    bool preRollSkipped = false;        // the request said preRoll: false
    std::vector<std::string> missing;   // ADR-3448: what that left out of the picture ("mist"); empty: nothing
    double replayedSeconds = 0.0;       // ADR-3352: a preview drawn from this much before its frame; 0: exact
    // ADR-3274: what it was drawn at: the project's render supersample, and the size inside. 0: it never started.
    float supersample = 0.0f;
    std::uint32_t drawnWidth = 0;
    std::uint32_t drawnHeight = 0;
    // ADR-3187: a shader.check job's probe (rendering::ShaderProbeResult::toJson); null for any other job.
    nlohmann::json shaderCheck = nullptr;
    nlohmann::json rehearsal = nullptr;               // ADR-3360: what the notes did
    std::vector<std::filesystem::path> extraOutputs;  // files the job placed itself
};

// ADR-3274: a render refused, or stopped by macOS, for the GPU's sake: the code and the recovery a client is given.
struct GpuJobRefusal {
    ai::ToolErrorCode code = ai::ToolErrorCode::FailedPrecondition;
    std::string message;
    std::string recovery;
    nlohmann::json details = nullptr;
};

// What a pipeline compile is doing, reported about every 30 ms while a job's start waits for one.
struct CompileProgress {
    std::uint64_t started = 0; // pipeline creations begun in this process
    std::uint64_t landed = 0;  // of those, finished
    std::string waitingFor;    // the pipeline being waited on, when known
};
using CompileWaitFn = std::function<void(const CompileProgress&)>;

// One render on the device. Host thread only.
class GpuRenderJob {
public:
    virtual ~GpuRenderJob() = default;
    // Builds the renderer, warms up, positions the engine. The GPU lock is held. While it waits for a pipeline to
    // compile it calls `onCompileWait` (on this thread), which the host uses to report progress and keep pumping.
    [[nodiscard]] virtual Result<void> start(const CompileWaitFn& onCompileWait) = 0;
    // The same a stage at a time (a yielding job, stepped by a window's frame loop): true once started, false while a
    // stage waits for the GPU or has spent about `budgetSeconds`. A job that does not yield starts whole.
    [[nodiscard]] virtual Result<bool> startSlice(const CompileWaitFn& onCompileWait, double /*budgetSeconds*/) {
        if (auto r = start(onCompileWait); !r) {
            return std::unexpected(r.error());
        }
        return true;
    }
    // Renders for about `budgetSeconds`. True when the job is complete, failed or cancelled.
    [[nodiscard]] virtual bool step(double budgetSeconds) = 0;
    virtual void cancel() = 0;
    // ADR-2341: a show started. CPU work the job runs between steps (a hybrid frame's trace) stops at its next check,
    // as for a cancel, and is redone from the start of the frame when the job is next stepped. Nothing else changes.
    virtual void interrupt() {}
    // ADR-3354: the job's start runs on a worker thread of its own (its engine is played forward to the start). `replaying`
    // is true while it does; a cancelled job is kept until it is false and is then destroyed on the host's thread.
    // `interrupt` holds it, and the next `startSlice` lets it go on. `scope` runs around the work on that thread, before
    // the first `startSlice`. `startPhase` says what the start is doing, for the job's status; empty: nothing to say.
    [[nodiscard]] virtual bool replaying() const { return false; }
    virtual void setReplayScope(std::function<void(const std::function<void()>&)> /*scope*/) {}
    [[nodiscard]] virtual std::string startPhase() const { return {}; }
    [[nodiscard]] virtual GpuJobProgress progress() const = 0;
    [[nodiscard]] virtual GpuJobOutcome outcome() const = 0;
    // Why it was refused or stopped, when that has an answer of its own; empty for any other failure.
    [[nodiscard]] virtual std::optional<GpuJobRefusal> refusal() const { return std::nullopt; }
};

class RenderBackend {
public:
    virtual ~RenderBackend() = default;
    // Creates the device and the shader library the first time (the GPU lock is held). Idempotent.
    [[nodiscard]] virtual Result<void> ensureDevice() = 0;
    [[nodiscard]] virtual bool deviceCreated() const = 0;
    // A job over the request: the CPU half only (a fresh Offline engine loaded from the snapshot,
    // `requireProjectScene`). No device is touched until `start`.
    [[nodiscard]] virtual Result<std::unique_ptr<GpuRenderJob>> create(const RenderRequest& request) = 0;
};

using RenderBackendFactory = std::function<std::unique_ptr<RenderBackend>()>;

// ADR-2163: the render manifest beside every output.
inline constexpr const char* kRenderManifestFormat = "avgen-render";
inline constexpr int kRenderManifestVersion = 1;
inline constexpr const char* kSequenceManifestName = "avgen-render.json";
inline constexpr const char* kFileManifestSuffix = ".avgen-render.json";
[[nodiscard]] std::filesystem::path renderManifestPath(bool singleFile, const std::filesystem::path& file,
                                                       const std::filesystem::path& folder);

// "%016x", the form the logs and every result use for a 64-bit frame hash (a JSON number would lose bits).
[[nodiscard]] std::string hashHex(std::uint64_t hash);

} // namespace avgen::api
