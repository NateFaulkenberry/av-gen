#pragma once

// What a tool is handed when it runs (ADR-094).
//
// A tool never reaches for a global. Everything it may touch arrives here, which is what makes the
// registry testable against a bare `app::Engine` with no window, no device and no provider.
//
// Two things in here exist because of §54 ("do not create mock or fake AV Gen APIs"):
//
//   - `PerformanceSnapshot` is a plain value, not `rendering::RenderStats`. This file compiles into
//     `avgen_core`, which cannot see `avgen_gpu` and should not: the tool layer is engine-semantic,
//     not renderer-specific. Whoever owns the renderer installs a `PerformanceSource` that fills
//     one in. Nobody installs one in a headless test, so `available` is false and the tool says
//     "no renderer in this session" -- which is the truth, rather than a plausible zero.
//
//   - `ChangeLog` records what actually changed, read back from the engine *after* the write.
//     A tool that reports the value it was asked for rather than the value that landed is how a
//     clamp, an automated override or a Replace-mode route becomes invisible.

#include "ai/tool_api.hpp"
#include "api/path_policy.hpp"
#include "app/offline_worker.hpp"
#include "app/picture_evenness.hpp"
#include "core/error.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <functional>
#include <nlohmann/json.hpp>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace avgen::directing {
struct Compilation;
struct Plan;
} // namespace avgen::directing

namespace avgen::world {
struct HeroPoint;
} // namespace avgen::world

namespace avgen::app {
class Engine;
struct DirectorState;
} // namespace avgen::app

namespace avgen::api {
class Session;
} // namespace avgen::api

namespace avgen::ai {

class SnapshotStore;

// ---- cancellation (§28) -------------------------------------------------------------------------

// Copyable by design: the orchestrator, the provider request and every queued tool call hold the
// same flag, so one Cancel reaches all of them. Cancellation that only stops the text arriving
// while background mutation continues is not cancellation.
class CancelToken {
public:
    CancelToken() : flag_(std::make_shared<std::atomic<bool>>(false)) {}

    void cancel() const { flag_->store(true, std::memory_order_relaxed); }
    [[nodiscard]] bool cancelled() const { return flag_->load(std::memory_order_relaxed); }
    void reset() const { flag_->store(false, std::memory_order_relaxed); }

private:
    std::shared_ptr<std::atomic<bool>> flag_;
};

// ---- performance (§23) ---------------------------------------------------------------------------

struct PassTime {
    std::string label;
    double milliseconds = 0.0;
};

struct PerformanceSnapshot {
    bool available = false;
    std::string unavailableReason = "no renderer is attached to this session";

    double fps = 0.0;
    double cpuFrameMs = 0.0;      // the main thread's own frame cost
    double frameIntervalMs = 0.0; // wall clock between presents
    double gpuFrameMs = -1.0;     // -1 when the device has no timestamp queries

    std::uint32_t drawCalls = 0;
    std::uint32_t triangles = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t visibleInstances = 0;
    std::uint64_t culledInstances = 0;
    std::uint32_t lights = 0;
    std::uint32_t entities = 0;
    std::uint32_t shadowDraws = 0;
    std::uint32_t particleSystems = 0;
    std::uint32_t proceduralObjects = 0;

    app::PictureReport pictures; // ADR-3364: the pictures' times on the display

    std::vector<PassTime> gpuPasses; // largest first; empty without timestamp queries
};

using PerformanceSource = std::function<PerformanceSnapshot()>;

// ---- what a tool changed --------------------------------------------------------------------------

// ADR-765: recording a live performance, requested by the assistant and done by the HOST. The
// recorder is application code (it loads scratch copies of the project on a thread of its own), so
// the core library sees only this seam: the host installs a hook that starts a recording and hands
// back a handle to watch. The recording's result is proposed like any plan -- the person approves.
class RecordingHandle {
public:
    virtual ~RecordingHandle() = default;
    [[nodiscard]] virtual bool done() const = 0;
    [[nodiscard]] virtual std::string phase() const = 0;
    // The recorded plan, once, after `done()`; or why there is none.
    [[nodiscard]] virtual Result<directing::Plan> take() = 0;
    virtual void cancel() = 0;
};
// ADR-767: the same seam for work that ANSWERS rather than proposes -- watching the film for what
// happens in it. The orchestrator waits for it off the main thread and returns its JSON as the
// tool's result.
class DeferredResult {
public:
    virtual ~DeferredResult() = default;
    [[nodiscard]] virtual bool done() const = 0;
    [[nodiscard]] virtual std::string phase() const = 0;
    [[nodiscard]] virtual Result<nlohmann::json> take() = 0;
    virtual void cancel() = 0;
    // Main thread, once, after `take` succeeded: what the answer means for the project. A watch's
    // means nothing (it is only an answer); an evaluation's is a record the project keeps (ADR-931).
    virtual void settle(app::Engine& engine, const nlohmann::json& value) {
        (void)engine;
        (void)value;
    }
};
// Main thread: starts watching a play of the engine's project from zero to `untilSeconds`.
using WatchHook = std::function<Result<std::shared_ptr<DeferredResult>>(app::Engine&, double untilSeconds)>;

// ADR-931: evaluating a plan -- a revision in the project, or a candidate nobody has approved -- by
// rendering a scratch copy of a span of the film and asking the evaluator (the Creative Critic). The
// host's, like the watcher: the core library only asks. The candidate is compiled into the SCRATCH
// copy; the person's project is not touched and nothing is proposed (the autonomy policy: iterate in
// scratch, propose only the winner, so the approval gate stops once rather than every iteration).
struct EvaluationRequest {
    nlohmann::json plan;    // the plan document evaluated, as the tool compiled it
    std::string planId;
    int revision = 0;       // the revision it is, or would become
    std::string candidate;  // the document's fingerprint: two candidates of one revision differ
    bool installed = false; // the plan is the project's own revision: render the project as it is
    double from = 0.0;      // the film-time span rendered and evaluated
    double until = 0.0;
    std::string mode = "preview"; // the Critic's depth: fast | preview | deep
    std::string label;      // what the caller calls this iteration
};
// Main thread: starts one evaluation. Its answer is the `EvaluationReport` as JSON; `settle` stores it
// in `Engine::directingEvaluations()`.
using EvaluationHook =
    std::function<Result<std::shared_ptr<DeferredResult>>(app::Engine&, const EvaluationRequest& request)>;

// ADR-1106: profiling the project for live performance -- `avgen --live-profile` on a scratch copy, in a child
// process, off the main thread (the way an evaluation runs the Critic). Its answer is the avgen.liveprofile/1 record.
struct ProfileRequest {
    std::string mode = "headless"; // headless | live
    double targetFps = 60.0;
    std::uint32_t width = 1920, height = 1080;
    double start = 0.0;
    std::string quality = "auto";
    bool deep = false;
    int verifyCandidates = 0;
    // ADR-1113 (Phase 5): the same child, asked for more.
    std::string compare;               // --compare: levers ("scale85,volumequarter") or "project"; empty = none
    bool optimize = false;             // --optimize: the combination search
    std::string heroPolicy = "protect";
    std::string maxRisk = "medium";
    bool critic = false;               // --ab-critic (optional; the Critic is never required)
    // What `settle` does to the project when the answer arrives (main thread): nothing, the search's chosen levers,
    // or the measured low-risk set -- each added to the project's live ceilings (ADR-1101), never the scene.
    enum class Apply { None, Chosen, LowRisk };
    Apply apply = Apply::None;
};
using ProfileHook = std::function<Result<std::shared_ptr<DeferredResult>>(app::Engine&, const ProfileRequest& request)>;

// Main thread: starts recording `compilation`'s live performances against the engine's project.
using RecordingHook =
    std::function<Result<std::shared_ptr<RecordingHandle>>(app::Engine&, const directing::Compilation&)>;

// G-9 D6: the Auto-director's own state, which the host keeps (Studio's Application, or the headless host's), and what only
// a host knows. `camera.direct` and its siblings call the same operations as the Camera menu on it.
struct DirectorSeam {
    app::DirectorState* state = nullptr;
    // The heroes of a generated world, which only Studio's World panel holds; used when the scene declares none.
    std::function<std::vector<world::HeroPoint>()> generatedHeroes;
    // Called on the main thread after a cut was made, resumed or handed back (Studio resets the renderer's history).
    std::function<void()> cameraChanged;
};

struct ChangeRecord {
    std::string target;   // parameter path, track target, route target, ...
    std::string detail;   // "0.5 -> 2.0", "route audio.bass -> nodes/glow/emissiveBoost"
    bool clamped = false; // the engine did not take the value as asked
};

class ChangeLog {
public:
    void note(std::string target, std::string detail, bool clamped = false) {
        records_.push_back(ChangeRecord{std::move(target), std::move(detail), clamped});
    }
    [[nodiscard]] const std::vector<ChangeRecord>& records() const { return records_; }
    [[nodiscard]] std::size_t size() const { return records_.size(); }
    void clear() { records_.clear(); }

private:
    std::vector<ChangeRecord> records_;
};

// ---- the context ------------------------------------------------------------------------------------

class ToolContext {
public:
    explicit ToolContext(app::Engine& engine) : engine_(&engine) {}

    [[nodiscard]] app::Engine& engine() const { return *engine_; }

    [[nodiscard]] const CancelToken& cancel() const { return cancel_; }
    void setCancelToken(CancelToken token) { cancel_ = std::move(token); }
    // `project.save` may answer before the files are written: the caller follows Engine::pendingSaveTicket.
    void setSaveOffFrame(bool on) { saveOffFrame_ = on; }
    [[nodiscard]] bool saveOffFrame() const { return saveOffFrame_; }
    [[nodiscard]] bool cancelled() const { return cancel_.cancelled(); }

    // ADR-2153: where a client-supplied path may resolve, and the one way it is resolved. Set by the
    // session from its fixed permissions; a context nobody configured refuses every path, which is the
    // honest answer for a caller that was never told where it may read or write. Tools never resolve a
    // path themselves: `paths().forRead` / `forWrite`, so every tool refuses with the same codes and a
    // relative path means the same folder in every one of them.
    void setPaths(api::PathPolicy policy) { paths_ = std::move(policy); }
    [[nodiscard]] const api::PathPolicy& paths() const { return paths_; }

    // The session this call runs in (null for a bare context, as in a test that drives the registry
    // directly). The session tools (`session.*`, `transaction.*`) need it; engine tools do not.
    void setSession(api::Session* session) { session_ = session; }
    [[nodiscard]] api::Session* session() const { return session_; }

    // The session's own rollback points (`project.create_snapshot` and friends). Per session since
    // ADR-2153: two sessions never see each other's ids. Null when nobody provided one; the snapshot
    // tools then refuse with FailedPrecondition rather than keep a process-wide store.
    void setSnapshots(SnapshotStore* store) { snapshots_ = store; }
    [[nodiscard]] SnapshotStore* snapshots() const { return snapshots_; }

    // ---- files a call wrote (ADR-2153, the compensation log) --------------------------------------
    // A tool that writes a file says so here; the session decides what a rollback does about it. A
    // tool never deletes its own partial output on failure any more -- the session does, by the same
    // rules for every tool (api/compensation.hpp).
    enum class FileRole : std::uint8_t {
        ProjectAsset,    // a copy made into the project (an import): a rollback may delete it
        ProjectDocument, // a small file the project keeps (the asset manifest)
        RenderOutput,    // an artefact: a rollback never deletes it
    };
    struct FileEvent {
        enum class Kind : std::uint8_t {
            Created,     // did not exist before the call
            Replaced,    // existed; `previous` holds its bytes, so a rollback can put them back
            Overwritten, // existed; its previous bytes were not kept (a rollback cannot restore it)
            Used,        // an existing file the call now depends on (a duplicate import, a node's model)
        };
        Kind kind = Kind::Created;
        std::filesystem::path path;
        FileRole role = FileRole::ProjectAsset;
        std::string previous;
    };
    void noteCreatedFile(std::filesystem::path path, FileRole role = FileRole::ProjectAsset) {
        files_.push_back(FileEvent{FileEvent::Kind::Created, std::move(path), role, {}});
    }
    void noteReplacedFile(std::filesystem::path path, std::string previous, FileRole role = FileRole::ProjectDocument) {
        files_.push_back(FileEvent{FileEvent::Kind::Replaced, std::move(path), role, std::move(previous)});
    }
    void noteOverwrittenFile(std::filesystem::path path, FileRole role = FileRole::ProjectAsset) {
        files_.push_back(FileEvent{FileEvent::Kind::Overwritten, std::move(path), role, {}});
    }
    void noteUsedFile(std::filesystem::path path) {
        files_.push_back(FileEvent{FileEvent::Kind::Used, std::move(path), FileRole::ProjectAsset, {}});
    }
    [[nodiscard]] const std::vector<FileEvent>& files() const { return files_; }

    void setPerformanceSource(PerformanceSource source) { performance_ = std::move(source); }

    // ADR-765. Null when the host records nothing (a headless session with no recorder installed).
    void setRecordingHook(RecordingHook hook) { recordingHook_ = std::move(hook); }
    [[nodiscard]] const RecordingHook& recordingHook() const { return recordingHook_; }
    // A tool that started a recording hands it back here; the orchestrator waits for it OFF the main
    // thread and proposes its result, so the editor keeps drawing for the seconds it takes.
    void deferProposal(std::shared_ptr<RecordingHandle> handle) { deferred_ = std::move(handle); }
    [[nodiscard]] const std::shared_ptr<RecordingHandle>& deferredProposal() const { return deferred_; }

    // ADR-767: watching the film. The hook is the host's; a tool that started a watch hands the
    // handle back here and the orchestrator returns its answer.
    void setWatchHook(WatchHook hook) { watchHook_ = std::move(hook); }
    [[nodiscard]] const WatchHook& watchHook() const { return watchHook_; }
    // ADR-931: evaluating. Null when the host installed no evaluator; `director.evaluate` then says so
    // rather than passing anything silently.
    void setEvaluationHook(EvaluationHook hook) { evaluationHook_ = std::move(hook); }
    [[nodiscard]] const EvaluationHook& evaluationHook() const { return evaluationHook_; }
    void setProfileHook(ProfileHook hook) { profileHook_ = std::move(hook); } // ADR-1106
    [[nodiscard]] const ProfileHook& profileHook() const { return profileHook_; }
    // ADR-3356: a read that has to look at a private copy of the project (an offline engine built, replayed and read:
    // seconds on a large project) takes its copy on the host thread, here, and hands the looking over. The session runs
    // `fn` on the offline worker while the caller waits, so the call still answers once, and the host thread is free
    // meanwhile. Only for a tool that changes nothing: its answer arrives with an empty `changes`.
    using OffloadFn = std::function<ToolResult(app::OfflineEnv&)>;
    void offload(OffloadFn fn) { offload_ = std::move(fn); }
    // The session that calls the tool says it will run an offered look off the host thread (`Session::call`). Without
    // it (a bare context, a test) `look` runs the work here, on a private worker state, and returns its answer.
    void setCanOffload(bool on) { canOffload_ = on; }
    [[nodiscard]] ToolResult look(OffloadFn fn) {
        if (canOffload_ && !app::offline::runInline()) {
            offload_ = std::move(fn);
            return ToolResult::ok(nlohmann::json::object(), "looking at the project");
        }
        core::ReplayControl control;
        app::OfflineViews views;
        app::OfflineEnv env{control, views};
        return fn(env);
    }
    [[nodiscard]] OffloadFn takeOffload() { return std::exchange(offload_, nullptr); }
    // ADR-3362: the part of a read that needs no engine (walking folders, parsing files). The body does what needs the
    // host thread, hands the rest here and returns; `Session::call` runs it on the caller's thread and its answer is the
    // call's. False (a bare context): the body runs it itself.
    [[nodiscard]] bool finishElsewhere(std::function<ToolResult()> rest) {
        if (!canFinishElsewhere_) {
            return false;
        }
        rest_ = std::move(rest);
        return true;
    }
    void setCanFinishElsewhere(bool can) { canFinishElsewhere_ = can; }
    [[nodiscard]] std::function<ToolResult()> takeRest() { return std::exchange(rest_, {}); }
    void deferResult(std::shared_ptr<DeferredResult> handle) { deferredResult_ = std::move(handle); }
    [[nodiscard]] const std::shared_ptr<DeferredResult>& deferredResult() const { return deferredResult_; }
    // The last observation this task's watch returned (its `observation` object), attached to a plan
    // that places items on events and carries none of its own.
    void setObservation(nlohmann::json observation) { observation_ = std::move(observation); }
    // G-9 D6. Null for a bare context (a test that drives the registry directly); the director tools then say so.
    void setDirector(DirectorSeam* seam) { director_ = seam; }
    [[nodiscard]] DirectorSeam* director() const { return director_; }
    // ADR-2405: who is making this call ({role, delegation}), set by the session from its own state and never from the
    // call's arguments. Null for a bare context. A tool that records provenance (a job, an imported asset) reads it.
    void setActor(nlohmann::json actor) { actor_ = std::move(actor); }
    [[nodiscard]] const nlohmann::json& actor() const { return actor_; }
    [[nodiscard]] const nlohmann::json& observation() const { return observation_; }
    [[nodiscard]] PerformanceSnapshot performance() const {
        return performance_ ? performance_() : PerformanceSnapshot{};
    }
    [[nodiscard]] bool hasPerformanceSource() const { return static_cast<bool>(performance_); }

    // A change proposed for approval (spec §19): the Director's `propose_plan` leaves its plan here
    // rather than changing anything, and the orchestrator carries it to the task, which then waits
    // in `AwaitingApproval`. One per call; a later proposal in the same task replaces an earlier one.
    struct Proposal {
        nlohmann::json plan;  // the plan document, as proposed
        std::string planId;
        std::string diff;     // the dry run's diff, exactly as the person will read it
        nlohmann::json issues = nlohmann::json::array();
    };
    void propose(Proposal proposal) { proposal_ = std::move(proposal); }
    [[nodiscard]] const std::optional<Proposal>& proposal() const { return proposal_; }

    [[nodiscard]] ChangeLog& changes() { return changes_; }
    [[nodiscard]] const ChangeLog& changes() const { return changes_; }

    // ADR-2179: a warning about a call that SUCCEEDED (a route that binds and does nothing), carried in the call
    // envelope's `warnings` beside the result, so a client need not watch the log for it.
    struct CallWarning {
        std::string code;
        std::string message;
        std::string pointer;
    };
    void warn(std::string code, std::string message, std::string pointer = {}) {
        warnings_.push_back(CallWarning{std::move(code), std::move(message), std::move(pointer)});
    }
    [[nodiscard]] const std::vector<CallWarning>& warnings() const { return warnings_; }

    // Progress for a long tool (addendum §17). Optional: a tool that cannot measure itself simply
    // never calls it, exactly as `app::JobContext` does, rather than inventing a fraction.
    std::function<void(float fraction, const std::string& note)> onProgress;
    void progress(float fraction, std::string note) const {
        if (onProgress) {
            onProgress(fraction, note);
        }
    }

private:
    app::Engine* engine_ = nullptr;
    CancelToken cancel_;
    api::PathPolicy paths_;
    api::Session* session_ = nullptr;
    nlohmann::json actor_ = nullptr;
    SnapshotStore* snapshots_ = nullptr;
    std::vector<FileEvent> files_;
    std::vector<CallWarning> warnings_;
    PerformanceSource performance_;
    RecordingHook recordingHook_;
    std::shared_ptr<RecordingHandle> deferred_;
    DirectorSeam* director_ = nullptr; // G-9 D6
    WatchHook watchHook_;
    EvaluationHook evaluationHook_;
    ProfileHook profileHook_;
    bool saveOffFrame_ = false;
    std::shared_ptr<DeferredResult> deferredResult_;
    OffloadFn offload_;
    bool canOffload_ = false;
    bool canFinishElsewhere_ = false;
    std::function<ToolResult()> rest_; // ADR-3362
    nlohmann::json observation_;
    ChangeLog changes_;
    std::optional<Proposal> proposal_;
};

} // namespace avgen::ai
