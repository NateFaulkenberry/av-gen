#pragma once

// `avgen::api::Session`: the one object every client goes through to operate the engine (ADR-2153,
// Engine API stage S1; the design is 113-engine-architecture/03-phase0-api-contracts/02-session-api.md).
//
// It holds:
//   - the tool registry, immutable after `create`: the engine tools, the Director tools and the session
//     tools (`session.info`, `transaction.*`), so every client sees the same catalogue;
//   - the session's permissions (`SessionPermissions`), fixed at `create` and only ever narrowed, and the
//     `PathPolicy` every path-taking tool resolves through;
//   - its own `SnapshotStore` (two sessions never share rollback points);
//   - the transaction sink (the snapshot sink by default; Studio installs the edit-history sink, so a
//     transaction is one Cmd+Z) and at most one explicit transaction;
//   - a reference to its `Host`'s `MainThreadQueue`, the only way into engine state.
//
// `call` is the one entry point, from any thread. It looks the tool up, validates the arguments and
// checks permissions on the CALLER's thread (the registry is immutable, so that is safe), then runs the
// body on the host thread through the queue -- inline when the caller is the host thread. Its result is
// a `CallResult`, whose `toWire()` is the envelope every external client will receive.
//
// Transactions (Part 1 section 8.3):
//   - **Implicit**: a `mutatesProject` call with no transaction named runs in one of its own; a failure
//     rolls it back.
//   - **Explicit**: `transaction.begin {label}` returns an id; calls name it in `CallOptions::transaction`;
//     `transaction.commit` / `transaction.rollback` close it. One per session. While one is open, a
//     mutating call that does not name it is refused (FailedPrecondition): a change made beside the
//     transaction would be rolled back with it, by a snapshot taken before it.
//   - A non-undoable mutating call inside an explicit transaction is refused unless the caller passes
//     `Irreversible::Accept`, which marks the transaction partial; commit and rollback then say what they
//     could not restore.
//   - Files a call writes go into a compensation log (api/compensation.hpp).
//
// Live policy (owner decision 3): a `HostPolicy::Live` session whose host reports a show running refuses
// a client other than the person's operator session (`exemptFromLivePolicy`; the assistant is under the policy, E5) with `Busy` for
// every tool whose catalogue `liveShow` tier (ADR-2411) is not `safe`: `paused` (an edit that snapshots the document
// until a values-only gesture, ADR-2418) and `never` (structural, job, project, seek, import, whole-document reads). Reads stay available.
//
// Jobs (ADR-2159, S6): the session owns the job RECORDS (`jobs()`, a thread-safe table) and a scratch directory for
// the project snapshots renders load; the host owns the GPU work (`Host::submitJob`). `job.wait` blocks the CALLER
// on the table -- `call` serves it on the caller's thread, never through the host queue -- unless the caller is the
// host thread itself, which then drives the jobs while it waits.
//
// Revisions (ADR-2154): a successful `mutatesProject` call bumps `Engine::revisions()` once, after its
// implicit transaction commits; an explicit transaction bumps once, at commit; a rollback (explicit, or a
// failed call's implicit one) restores the counters recorded at its begin; a failed call bumps nothing. A
// call whose own work already moved the counters (a save, an open, a command pushed onto Studio's edit
// history by its sink) is not bumped again.
//
// The time policy (ADR-2154) is the host's: `Host::offeredTimePolicies` says which parked policies its
// loop honours, and `transport.set_policy` refuses the others.

#include "ai/main_thread_queue.hpp"
#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "ai/transaction.hpp"
#include "api/compensation.hpp"
#include "app/camera_director.hpp"
#include "api/cpu_jobs.hpp"
#include "api/jobs.hpp"
#include "api/path_policy.hpp"
#include "api/show_state.hpp"
#include "api/view_host.hpp"
#include "assets/web_fetch.hpp"
#include "core/error.hpp"
#include "seq/timeline_groups.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::app {
class Engine;
enum class TimePolicy : std::uint8_t; // app/engine.hpp (ADR-2154)
struct ProjectRevisions;
} // namespace avgen::app

namespace avgen::api {

// ADR-2320: `Studio` is the person's operator session; `StudioAgent` is the assistant Studio runs (the in-process
// control plane today, Claude Code through the attach endpoint later). They differ where the person and the agent
// must be told apart: only `Studio` may receive a grant or set performance mode, and `StudioAgent` never holds
// `liveControl`. ADR-2412 (E5): only `Studio` is exempt from the live policy; the assistant runs under it.
enum class ClientKind : std::uint8_t { Studio, StudioAgent, Cli, JsonRpc, Mcp, Test };
[[nodiscard]] const char* clientKindName(ClientKind kind);
// ADR-2320: Studio's own sessions (the person's and the assistant's): the only clients that may name an actor on a
// call (ADR-2405). It says who made the session, not who the live policy exempts (`exemptFromLivePolicy`, below).
[[nodiscard]] constexpr bool isStudioClient(ClientKind kind) {
    return kind == ClientKind::Studio || kind == ClientKind::StudioAgent;
}
// ADR-2412 (E5): the live policy exempts the person's operator session only, because Studio gates its own controls
// during a show (the interim rules F-12 removes). The assistant (`StudioAgent`) and every external client are under it.
[[nodiscard]] constexpr bool exemptFromLivePolicy(ClientKind kind) { return kind == ClientKind::Studio; }
// ADR-2412: whether a call's `showApproved` is honoured: the person's operator session only. The assistant cannot
// approve its own call, and an external client's flag is ignored (it is not even a wire field).
[[nodiscard]] constexpr bool maySetShowApproved(ClientKind kind) { return kind == ClientKind::Studio; }
// ADR-2320: whether a session of this kind may be given an operator grant (U-2: a folder the person picked in a
// dialog). Only the person's session; the grant code refuses every other kind, the assistant's included.
[[nodiscard]] constexpr bool mayReceiveGrants(ClientKind kind) { return kind == ClientKind::Studio; }
// ADR-2320 (E48): whether a session of this kind may put the host into performance mode. Only the person's.
[[nodiscard]] constexpr bool maySetPerformanceMode(ClientKind kind) { return kind == ClientKind::Studio; }
// The performance-mode setter ADR-2176 proposes. No such tool is registered yet; a session refuses it by name for
// every kind `maySetPerformanceMode` refuses, so the rule holds from the day the tool lands.
inline constexpr std::string_view kPerformanceModeSetter = "session.set_performance_mode";
// ADR-3203: the person's own writing of the project's creative direction (typing, Keep). Registered like any tool, but a
// session refuses it for every client kind but the person's own, and attach never offers it: an agent drafts with
// `project.set_creative_direction` and cannot mark text as the person's by any argument.
inline constexpr std::string_view kPersonCreativeDirectionTool = "project.write_creative_direction";
[[nodiscard]] constexpr bool mayWriteCreativeDirectionAsPerson(ClientKind kind) { return kind == ClientKind::Studio; }

struct ClientInfo {
    ClientKind kind = ClientKind::Test;
    std::string name;    // "avgen-studio", "poc-client"
    std::string version;
    [[nodiscard]] nlohmann::json toJson() const;
};

enum class HostPolicy : std::uint8_t {
    Authoring, // structural edits, seeks and jobs allowed
    Live,      // while the host reports a show running, a non-Studio client is refused (Busy) for those
};
[[nodiscard]] const char* hostPolicyName(HostPolicy policy);

enum class Irreversible : std::uint8_t { Refuse, Accept };

// ADR-2405: who made a call. `role` is "person", "assistant", an attached role ("art", "engine") or, for a client from
// outside the process, "<client kind>:<client name>". `delegation` names the Claude Code Agent call a role's work runs
// under (empty when unknown).
struct Actor {
    std::string role;
    std::string delegation;
    [[nodiscard]] nlohmann::json toJson() const;
    [[nodiscard]] bool operator==(const Actor&) const = default;
};

struct CallOptions {
    // ADR-2405: set by an in-process caller only (Studio's runner). It is honoured when the session's own client kind is
    // Studio or StudioAgent, a kind the transport fixes and `initialize` cannot change; every other session ignores it
    // and names the actor from its client info. No wire argument ever reaches this field.
    std::optional<Actor> actor;
    std::optional<std::string> transaction; // join this explicit transaction
    Irreversible irreversible = Irreversible::Refuse;
    ai::CancelToken cancel;
    std::chrono::milliseconds timeout{30'000}; // how long to wait for the host to service the call
    // ADR-2412 (E5): the operator has approved this call during a show. Honoured only for `ClientKind::Studio`
    // (`maySetShowApproved`); the assistant's and every external session ignore it.
    bool showApproved = false;
    // ADR-3356: a look at a private copy of the project (render.probe or render.coverage at a time) made for this key
    // replaces an earlier one made for the same key, queued or running: the same note field asking again.
    std::string supersedeKey;
    std::function<void(float, const std::string&)> onProgress;
};

struct Warning {
    std::string code;
    std::string message;
    std::string pointer;
};

struct CallResult {
    bool success = true;
    nlohmann::json result = nlohmann::json::object();
    std::string summary;
    std::vector<ai::ChangeRecord> changes;
    std::vector<Warning> warnings;
    std::optional<ai::ToolError> error;
    std::optional<std::string> transaction; // the one it ran in, implicit or explicit
    std::optional<std::string> job;         // set by the render tools and job.* (ADR-2159)

    // The envelope (Part 1 section 5.3): success, result, summary, changes, warnings, transaction, job,
    // and on failure error {code, message, recovery, details?}. Every key is present on every call, so a
    // client never has to ask whether one is there.
    [[nodiscard]] nlohmann::json toWire() const;
    // The compact form a model sees (`ToolResult::toJson`): success, then result or error. In-process only.
    [[nodiscard]] ai::ToolResult toToolResult() const;
    [[nodiscard]] static CallResult refused(ai::ToolError error);
};

// What an in-process client (the Orchestrator) also needs and never goes on the wire: the observation a
// Director tool reads, and the proposal and deferred handles it leaves behind.
struct CallArtifacts {
    nlohmann::json observation;                                 // in
    std::optional<ai::ToolContext::Proposal> proposal;          // out
    std::shared_ptr<ai::RecordingHandle> deferredProposal;      // out
    std::shared_ptr<ai::DeferredResult> deferredResult;         // out
    std::function<ai::ToolResult()> rest; // ADR-3362: the call's file work, which `Session::call` runs and clears
};

class JobTable;

// A render handed to a host: the record it reports into, and what to render.
struct JobSubmission {
    std::shared_ptr<JobTable> table;
    RenderRequest request;
};

// What owns the Engine and its thread. Studio's is a `LocalHost` over `Application::engine_`; the EngineHost
// (`avgen serve`, `avgen call`) adds lazy GPU and render jobs (ADR-2159).
class Host {
public:
    virtual ~Host() = default;
    [[nodiscard]] virtual app::Engine& engine() = 0; // host thread only
    [[nodiscard]] virtual ai::MainThreadQueue& queue() = 0;
    // Puts the host's hooks into a call's context: the performance source, the recorder, the watcher, the
    // evaluator, the profiler. Host thread. A hook the host does not have is simply not installed, and
    // the tool that needs it says so.
    virtual void installHooks(ai::ToolContext& ctx) = 0;
    // The live policy's question (host thread): is a show running right now?
    [[nodiscard]] virtual bool showRunning() { return false; }
    // When it will stop, if the host knows (seconds); for `details.retryAfterMs`.
    [[nodiscard]] virtual std::optional<double> showRemainingSeconds() { return std::nullopt; }
    // ADR-2167: the show with its reasons (api/show_state.hpp). The default is the two answers above, with no
    // reasons; a host that knows them says so. `showRunning()` is `showState().active` on every host here.
    [[nodiscard]] virtual ShowState showState();
    // ADR-3337: Studio is playing a recorded take, so what the engine holds is the take's, not the project: it is put
    // back when the take stops, and a change made now would be lost with it.
    [[nodiscard]] virtual bool watchingTake() { return false; }
    // U-4 (ADR-2391): the assistant's current task, its hold and the decision it waits on, for `session.info`. Null:
    // none (a host with no assistant, or no task).
    [[nodiscard]] virtual nlohmann::json assistantInfo() { return nullptr; }
    // ADR-2167: the machine GPU lock as the host's show holds it; nothing on a host that never has a show.
    [[nodiscard]] virtual std::optional<ShowLockState> showLock() { return std::nullopt; }
    // Whether this host can run GPU work (ADR-2155). When it cannot, a tool whose permissions include "gpu"
    // answers `Unavailable` ("this host cannot render ..."), in its capability answer and when called.
    // ADR-2159: an EngineHost with a GPU half says true (Studio's LocalHost stays false until stage S10).
    [[nodiscard]] virtual bool canRender() { return false; }
    // ADR-2159. Host thread. Queues a GPU job whose record is already in `submission.table`; the host reports
    // into it from then on. A refusal (Busy: the queue is full; Unavailable: no GPU) leaves the record alone.
    [[nodiscard]] virtual std::optional<ai::ToolError> submitJob(JobSubmission submission);
    // Host thread: one slice of job work. True while jobs remain. A caller that waits for a job ON the host
    // thread (`avgen call`'s `job.wait`) drives them through this.
    virtual bool stepJobs() { return false; }
    // Host thread: stop every job reporting into `table` (its session is closing).
    virtual void cancelJobs(const JobTable& /*table*/) {}
    // ADR-2154: the time policies this host's loop honours, which `transport.set_policy` may choose
    // between. Never empty: a host offers at least the one it runs (the default: the engine's setting).
    [[nodiscard]] virtual std::vector<app::TimePolicy> offeredTimePolicies();
    // ADR-3362: the open scene's document hash for a caller that only compares it. Host thread. During a show the scene is
    // not serialised: the answer is the one worked out before, while nothing was edited since, else nothing. Otherwise
    // `document` is filled for the caller to hash on its own thread and hand back through `rememberSceneHash`.
    struct SceneHashAnswer {
        std::string hash;           // known already
        nlohmann::json document;    // or: hash this (null: there is no scene, or it is not known now)
        std::uint64_t edits = 0;
        std::uint64_t project = 0, scene = 0; // the engine's revisions it was read at
    };
    [[nodiscard]] SceneHashAnswer sceneHash();
    void rememberSceneHash(const SceneHashAnswer& of, const std::string& hash);
    // Host thread: a call changed the project (inside a transaction the revisions move only at its commit).
    void noteEdit() { ++edits_; }
    // ADR-2204: the host's viewport, for `view.*` and `render.* camera: "viewport"`. Null: this host has none.
    [[nodiscard]] virtual ViewHost* view() { return nullptr; }

private:
    std::uint64_t edits_ = 0;
    struct KnownSceneHash {
        std::string hash;
        std::uint64_t edits = 0;
        std::uint64_t project = 0, scene = 0; // the engine's revisions it was read at
    };
    std::optional<KnownSceneHash> knownSceneHash_;
};

// A host over an engine someone else owns, with its own queue and the hooks an application installs.
// Studio's (Application sets the hooks and the show predicate), a headless run's, and the tests'.
class LocalHost final : public Host {
public:
    explicit LocalHost(app::Engine& engine) : engine_(&engine) {}

    [[nodiscard]] app::Engine& engine() override { return *engine_; }
    [[nodiscard]] ai::MainThreadQueue& queue() override { return queue_; }
    void installHooks(ai::ToolContext& ctx) override;
    [[nodiscard]] bool showRunning() override { return showState().active; }
    [[nodiscard]] std::optional<double> showRemainingSeconds() override { return showState().remainingSeconds; }
    // The provider's show, plus `performance` while performance mode is on (ADR-2176).
    [[nodiscard]] ShowState showState() override;
    // Empty (the default): only the engine's current setting -- a headless run's Offline engine is
    // ticked by its fixed-step loop and honours nothing else. Studio offers StoppedAmbient and
    // StoppedFrozen; a test may offer Stepped.
    [[nodiscard]] std::vector<app::TimePolicy> offeredTimePolicies() override;
    void setOfferedTimePolicies(std::vector<app::TimePolicy> offered) { offered_ = std::move(offered); }
    // ADR-2204: Studio's Application (or a test's fake); not owned, and it outlives the host.
    void setViewHost(ViewHost* view) { view_ = view; }
    [[nodiscard]] ViewHost* view() override { return view_; }

    void setPerformanceSource(ai::PerformanceSource source) { performance_ = std::move(source); }
    void setRecordingHook(ai::RecordingHook hook) { recording_ = std::move(hook); }
    void setWatchHook(ai::WatchHook hook) { watch_ = std::move(hook); }
    void setEvaluationHook(ai::EvaluationHook hook) { evaluation_ = std::move(hook); }
    void setProfileHook(ai::ProfileHook hook) { profile_ = std::move(hook); }
    // G-9 D6: Studio installs its own director state (the one its Camera menu acts on); a host with none (`avgen serve`,
    // a test) acts on a state of its own, so the director tools work everywhere there is a scene.
    void setDirectorSeam(ai::DirectorSeam seam) { director_ = std::move(seam); }
    [[nodiscard]] ai::DirectorSeam& directorSeam() { return director_.state != nullptr ? director_ : ownSeam_; }
    [[nodiscard]] nlohmann::json assistantInfo() override { return assistantInfo_ ? assistantInfo_() : nlohmann::json(nullptr); }
    // Studio's ControlPlane installs it; cleared (empty) when the plane is destroyed.
    void setAssistantInfo(std::function<nlohmann::json()> info) { assistantInfo_ = std::move(info); }
    // A show that is running or not, with no reasons (the tests' form).
    void setShowPredicate(std::function<bool()> running, std::function<std::optional<double>()> remaining = {}) {
        show_ = [running = std::move(running), remaining = std::move(remaining)] {
            ShowState s;
            s.active = running && running();
            if (s.active && remaining) {
                s.remainingSeconds = remaining();
            }
            return s;
        };
    }
    // ADR-2167: the show with its reasons (Studio's: transport, live input, outputs, share).
    void setShowState(std::function<ShowState()> show) { show_ = std::move(show); }
    void setWatchingTake(std::function<bool()> watching) { watchingTake_ = std::move(watching); }
    [[nodiscard]] bool watchingTake() override { return watchingTake_ && watchingTake_(); }
    // ADR-2176: explicit performance mode, the operator's statement that this is a show whatever is open. Host
    // thread. The live workspace will set it; no tool sets it yet (ADR-2176 proposes the contract of one).
    void setPerformanceMode(bool on); // and tells the engine, which then puts off what would hold up a frame
    [[nodiscard]] bool performanceMode() const { return performanceMode_; }

private:
    app::Engine* engine_;
    ai::MainThreadQueue queue_;
    ai::PerformanceSource performance_;
    ai::RecordingHook recording_;
    ai::WatchHook watch_;
    ai::EvaluationHook evaluation_;
    ai::ProfileHook profile_;
    app::DirectorState ownDirector_;
    ai::DirectorSeam ownSeam_{&ownDirector_, {}, {}};
    ai::DirectorSeam director_;
    std::function<ShowState()> show_;
    std::function<bool()> watchingTake_;
    std::function<nlohmann::json()> assistantInfo_;
    bool performanceMode_ = false;
    std::vector<app::TimePolicy> offered_;
    ViewHost* view_ = nullptr; // ADR-2204
};

struct SessionOptions {
    ClientInfo client;
    SessionPermissions permissions;
    HostPolicy policy = HostPolicy::Authoring;
    std::size_t snapshotCapacity = ai::SnapshotStore::kDefaultCapacity;
    // Tools added to this session's registry beside the standard ones (a test's probe). They are part of
    // the immutable registry from `create` on, like every other tool.
    std::vector<ai::Tool> extraTools;
    // ADR-3102: how reference.fetch_image may reach the web. Null (every host AV Gen ships) is the default policy:
    // https, public addresses only. Only a test sets one, to reach its own local server; a hygiene test checks that
    // nothing under src/ does.
    std::shared_ptr<const assets::WebFetchPolicy> webFetchPolicy;
    // ADR-3342: an agent's session on an engine somebody may be playing. While it works, MIDI and OSC are kept apart
    // from the project. Set for Studio's assistant.
    bool keepsPlayingApart = false;
};

enum class SessionState : std::uint8_t { Ready, Closing, Closed };

// One tool's three answers (spec section 5, "Capability discovery").
struct ToolAvailability {
    bool supported = false; // in this build's catalogue
    bool available = false; // usable in this host now: its hooks installed, a composition when it needs one
    bool permitted = false; // this session's permissions allow it
    std::string unavailableReason;
    std::string deniedReason;
    [[nodiscard]] nlohmann::json toJson(std::string_view name) const;
};

class Session {
public:
    // The next `project.save` of a Studio session is written off the frame (the person's Cmd+S). Any other session
    // ignores it: an agent's or the CLI's save answers when the files are there.
    void deferNextSave() { deferSave_ = true; }
    // Builds the per-session state. Does not open a project or touch the GPU. Fails when the permissions
    // name a relative root (a root must not depend on the working directory either).
    [[nodiscard]] static Result<std::unique_ptr<Session>> create(SessionOptions options, Host& host);
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // ---- catalogue (any thread; immutable after create) ----
    [[nodiscard]] const ai::ToolRegistry& tools() const { return registry_; }

    // ---- the one entry point (any thread) ----
    [[nodiscard]] CallResult call(std::string_view tool, const nlohmann::json& args = nlohmann::json::object(),
                                  const CallOptions& options = {},
                                  CallArtifacts* artifacts = nullptr);
    // Runs `fn` against the engine on the host thread (inline when already there). For an in-process
    // client's own engine reads between calls (the Orchestrator's ambient context). False when the host did
    // not service it.
    [[nodiscard]] bool onHost(const std::function<void(app::Engine&)>& fn, const ai::CancelToken& cancel = {},
                              std::chrono::milliseconds timeout = std::chrono::milliseconds{30'000});

    // ---- state (any thread) ----
    [[nodiscard]] SessionState state() const { return state_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t id() const { return id_; }
    // ADR-2161: unique beyond this process, with no random source: "s-<UTC start>-<pid>-<id>". Job ids are
    // "<uid>/job-N".
    [[nodiscard]] const std::string& uid() const { return uid_; }
    // The client as it is now: a protocol adapter names it after `initialize` (identifyClient).
    [[nodiscard]] ClientInfo client() const;
    // ADR-2161: the name and version a client gave in `initialize` (the kind is the transport's and stays).
    void identifyClient(std::string name, std::string version);
    [[nodiscard]] HostPolicy policy() const { return policy_; }
    [[nodiscard]] SessionPermissions permissions() const;
    // Takes permissions away. Refused (and nothing changes) when `narrower` is not within the current ones.
    [[nodiscard]] Result<void> narrow(SessionPermissions narrower);
    // ADR-2662 (U-2): the operator grant. A folder the PERSON chose in a native dialog becomes a write root of this
    // session (New Project's location, Save As's). Refused for every kind `mayReceiveGrants` refuses (the assistant's,
    // every external client's), for a relative path, and for a path that is not an existing folder. Not a tool: no
    // client can ask for it over the wire. A folder already inside a write root is accepted and changes nothing.
    [[nodiscard]] Result<void> grantWriteRoot(const std::filesystem::path& folder);
    // What the person lets Studio's agents read (Settings > Claude > Readable folders) and the places that stay closed,
    // as Studio's ControlPlane works them out at the moment of asking: the same answer each Claude launch is given.
    // project.list lists the projects found in the folders, marked not writable; every path a tool reads is judged with it
    // (PathPolicy, ADR-3192: the tools that look at one file or copy it in reach the folders, every other read tool does
    // not, and nothing is ever written there). Unset for every session but Studio's assistant.
    void setReadAccessSource(ReadAccessSource source);
    // Those folders; nullopt when no source was set.
    [[nodiscard]] std::optional<std::vector<std::filesystem::path>> readableFolders() const;

    // ADR-2163 (host thread): a job submitted now joins the open explicit transaction, if any: its id goes in the
    // transaction's `jobs` (commit and rollback report them in `affected.jobs` and set each job's
    // provenance.transaction.state). Returns {id, label, state: "open"}, or null when none is open.
    nlohmann::json recordJobInTransaction(const std::string& jobId);

    // ---- jobs (ADR-2159; any thread) ----
    [[nodiscard]] JobTable& jobs() { return *jobs_; }
    [[nodiscard]] const std::shared_ptr<JobTable>& jobTable() const { return jobs_; }
    // ADR-2440: CPU jobs (asset.inspect, asset.preview, project.validate background) report into `jobs()` from worker
    // threads this runner owns; they stop and are joined when the session closes.
    [[nodiscard]] CpuJobRunner& cpuJobs() { return cpuJobs_; }
    // ADR-3102: the policy reference.fetch_image fetches under (SessionOptions::webFetchPolicy, or the default).
    [[nodiscard]] assets::WebFetchPolicy webFetchPolicy() const {
        return webFetchPolicy_ ? *webFetchPolicy_ : assets::WebFetchPolicy{};
    }
    // Where this session's render snapshots go: a folder of its own under the system temp directory, made on
    // first use and removed when the session is destroyed. Never inside a project or a root.
    [[nodiscard]] Result<std::filesystem::path> scratchDir();

    // ---- host-thread state ----
    [[nodiscard]] ai::SnapshotStore& snapshots() { return snapshots_; }
    // Null restores the default snapshot sink. Refused while an explicit transaction is open.
    [[nodiscard]] Result<void> setTransactionSink(ai::TransactionSink* sink);
    [[nodiscard]] ai::TransactionSink& transactionSink() const { return *sink_; }
    [[nodiscard]] Host& host() { return *host_; }

    // Host thread, once per frame: runs queued calls under the budget.
    std::size_t pump(double budgetMs = ai::MainThreadQueue::kDefaultBudgetMs);
    // Refuses new calls, rolls back an open explicit transaction (or abandons it when the host's queue has
    // stopped: the engine is going away), and closes. Host thread. Never saves the project.
    void close();

    // ---- what the session tools call (host thread, inside a call) ----
    // `scope` "document" (the default) holds the whole document; "values" (ADR-2409, E40) holds only the base values of
    // `valuePaths`, and refuses any call that writes anything else.
    [[nodiscard]] ai::ToolResult beginTransaction(const std::string& label, const std::string& scope = "document",
                                                  const std::vector<std::string>& valuePaths = {});
    [[nodiscard]] ai::ToolResult commitTransaction(const std::string& id);
    [[nodiscard]] ai::ToolResult rollbackTransaction(const std::string& id);
    [[nodiscard]] ai::ToolResult transactionStatus(const std::string& id) const;
    // ADR-2771: what the open transaction has changed so far that stays in the project (project.changes), measured
    // from the engine against the document at begin.
    [[nodiscard]] ai::ToolResult persistentChanges(const nlohmann::json& args = nlohmann::json::object());
    [[nodiscard]] nlohmann::json info(const nlohmann::json& toolNames);
    // ADR-2154: {policy, effective, offered[], renderTime}, and the host's choice of a parked policy.
    [[nodiscard]] nlohmann::json timePolicyJson();
    [[nodiscard]] ai::ToolResult setTimePolicy(const std::string& name);
    [[nodiscard]] ToolAvailability availability(std::string_view tool);
    // "s3/txn-2": a transaction's process-wide name, which the file claims are recorded under.
    [[nodiscard]] std::string transactionKey(const std::string& id) const;
    // ADR-2405: the actor a call by this session runs as (see CallOptions::actor).
    [[nodiscard]] Actor effectiveActor(const CallOptions& options) const;

private:
    bool deferSave_ = false; // deferNextSave
    Session(SessionOptions options, Host& host);

    struct OpenTransaction {
        std::string id;
        std::string label;
        std::unique_ptr<ai::Transaction> txn;
        nlohmann::json before; // the captured document at begin, for `affected` (ADR-2174)
        // ADR-2409: a values transaction holds these instead of `before`: the named parameters' bases at begin.
        bool valuesScope = false;
        std::vector<std::string> valuePaths;
        std::map<std::string, std::vector<float>> valuesBefore;
        // ADR-2174: the jobs started inside it -- the outputs a rollback leaves showing a state that no longer exists.
        // Filled when jobs carry session-unique ids (API level 3, phase B); empty until then.
        std::vector<std::string> jobs;
        std::string rollbackPoint;
        bool partial = false;
        int calls = 0;
        // ADR-2405: one entry per mutating call that joined it: {seq, tool, actor, ok, changes[{target, detail}], job?}.
        nlohmann::json callLog = nlohmann::json::array();
        std::vector<std::string> irreversible; // tools accepted that a rollback cannot reach
        CompensationLog files;
        // ADR-2154: the counters at begin (a rollback restores them), and whether a call inside made an
        // authored change its own work did not already account for (commit bumps once for it).
        std::uint64_t revisionsProject = 0;
        std::uint64_t revisionsScene = 0;
        std::uint64_t revisionsSavedAt = 0;
        std::uint64_t approvedChanges = 0; // ADR-3371: Engine::approvedChanges at begin
        bool pendingBump = false;
        bool pendingScene = false;
    };

    // Each runs on the caller's thread and refuses before the queue is involved.
    [[nodiscard]] std::optional<ai::ToolError> permissionDenial(const ai::Tool& tool) const;
    // Host thread.
    [[nodiscard]] std::optional<ai::ToolError> livePolicyRefusal(const ai::Tool& tool, const nlohmann::json* args = nullptr,
                                                                 bool showApproved = false);
    [[nodiscard]] std::string unavailability(const ai::Tool& tool, ai::ToolContext& ctx);
    void prepareContext(ai::ToolContext& ctx, const PathPolicy& paths);
    // `pending`: set when the call has to wait, away from the host thread, for the copy it reads (ADR-3342).
    [[nodiscard]] CallResult runOnHost(const ai::Tool& tool, const nlohmann::json& args, const CallOptions& options,
                                       CallArtifacts* artifacts, std::optional<std::shared_future<void>>& pending,
                                       ai::ToolContext::OffloadFn* offload = nullptr);
    // ADR-3356: the second half of a call whose tool handed its looking to the offline worker: waits here, on the
    // caller's thread, and puts the answer in the envelope `out` the host thread made.
    [[nodiscard]] CallResult finishOffloaded(CallResult out, ai::ToolContext::OffloadFn work, const CallOptions& options);
    [[nodiscard]] nlohmann::json transactionJson(const OpenTransaction& t) const;
    // ADR-2405: affected.attribution -- who named each target in `affected` (a join on the call log).
    [[nodiscard]] static nlohmann::json attribution(const nlohmann::json& affected, const nlohmann::json& callLog);
    void markTransactionJobs(const std::vector<std::string>& jobs, const char* state);
    [[nodiscard]] bool referencedOutside(const std::filesystem::path& file);
    [[nodiscard]] PathPolicy pathsNow() const;
    [[nodiscard]] ReadAccessSource readAccessSource() const;
    // `job.wait` on a thread that is not the host's: blocks on the job table.
    [[nodiscard]] CallResult waitOnCaller(const nlohmann::json& args, const CallOptions& options);

    std::uint64_t id_;
    std::string uid_;
    mutable std::mutex clientMutex_;
    ClientInfo client_;
    HostPolicy policy_;
    std::shared_ptr<const assets::WebFetchPolicy> webFetchPolicy_;
    bool keepsPlayingApart_ = false; // ADR-3342
    mutable std::mutex permissionsMutex_;
    mutable std::mutex readableMutex_;
    ReadAccessSource readAccessSource_;
    SessionPermissions permissions_;
    ai::ToolRegistry registry_;
    ai::SnapshotStore snapshots_;
    std::unique_ptr<ai::SnapshotTransactionSink> defaultSink_;
    // Implicit per-call transactions' rollback points: never listed, never more than one in use.
    ai::SnapshotStore implicitSnapshots_{2};
    std::unique_ptr<ai::SnapshotTransactionSink> implicitSink_;
    ai::TransactionSink* sink_ = nullptr;
    std::optional<OpenTransaction> explicit_;
    std::uint64_t nextTransaction_ = 1;
    Host* host_;
    std::atomic<SessionState> state_{SessionState::Ready};
    std::shared_ptr<JobTable> jobs_ = std::make_shared<JobTable>();
    CpuJobRunner cpuJobs_; // after jobs_: destroyed first, so no worker outlives the table it reports to
    std::mutex scratchMutex_;
    std::filesystem::path scratch_;
};

// The standard registry: the engine tools, the Director tools and the session tools, registered in place
// (some tools keep a reference to the registry they are in, so it must not move afterwards).
void registerAllTools(ai::ToolRegistry& registry);
// The session tools alone (api/session_tools.cpp).
void registerSessionTools(ai::ToolRegistry& registry);
// `render.capture`, `render.start` and `job.*` (api/render_tools.cpp, ADR-2159).
void registerRenderTools(ai::ToolRegistry& registry);
// ADR-3360: what a rehearsal's answer depends on (the routes and the MIDI mappings), so that one made before an edit is
// known to be of another scene, and one made before an edit that was undone is good again.
[[nodiscard]] std::string liveFingerprint(app::Engine& engine);
// ADR-2440..2444: asset.inspect and asset.preview, the CPU-job asset tools (api/asset_tools.cpp).
void registerAssetTools(ai::ToolRegistry& registry);
// ADR-3102: reference.fetch_image (api/reference_tools.cpp).
void registerReferenceTools(ai::ToolRegistry& registry);
// ADR-3296: footage.look, footage.split, footage.read (api/footage_tools.cpp).
void registerFootageTools(ai::ToolRegistry& registry);
// ADR-3413: project.export (api/export_tool.cpp).
void registerExportTool(ai::ToolRegistry& registry);
// ADR-2204: view.get_state, view.set_mode (api/view_tools.cpp).
void registerViewTools(ai::ToolRegistry& registry);
void registerNavTools(ai::ToolRegistry& registry);   // ADR-2225 piece E
void registerCrowdTools(ai::ToolRegistry& registry); // ADR-2225 piece E
void registerContactTools(ai::ToolRegistry& registry); // ADR-3233
// ADR-2971: timeline.list_groups, create_group, move, rename_group, delete_group, fold, group_activity, organise; and
// ADR-3001: timeline.find_tracks; ADR-3013: timeline.color_group (api/timeline_tools.cpp).
void registerTimelineTools(ai::ToolRegistry& registry);
// ADR-2972: who a call arranges the timeline's groups as -- the person (and a bare context) as the owner, every Claude
// role and outside client as an agent.
[[nodiscard]] seq::Arranger timelineArranger(const nlohmann::json& actor);
// ADR-2972: a `timelineGroups` block about to replace `before`, stamped with who arranges it; refused when an agent's
// edit changes what the owner arranged. An agent's edit also marks the request's organising pass (ADR-2973).
[[nodiscard]] std::optional<ai::ToolResult> arrangeTimelineGroups(ai::ToolContext& ctx, const seq::TimelineGroups& before,
                                                                  nlohmann::json& block);
// `job.wait`'s answer for a record, shared by the tool body (host thread) and `Session::waitOnCaller`.
[[nodiscard]] CallResult jobWaitResult(const JobRecord& record, bool timedOut);
// ADR-2157: `document.get`, `document.validate`, `document.patch` and `project.validate`
// (api/document_tools.cpp).
void registerDocumentTools(ai::ToolRegistry& registry);
// A scene edit made by a tool that is not document.patch itself: the same RFC 6902 patch, checks, rebuild, override and
// route keeping and unsaved-document marking, answered as document.patch answers; the caller notes its own change.
[[nodiscard]] ai::ToolResult applySceneDocumentPatch(const nlohmann::json& patch, bool dryRun, ai::ToolContext& ctx);
// material.set_textures (api/material_tools.cpp).
void registerMaterialTools(ai::ToolRegistry& registry);
// scene.create_water and scene.set_water (api/water_tools.cpp, ADR-3171).
void registerWaterTools(ai::ToolRegistry& registry);
// shader.check, shader.add, shader.remove, shader.set and shader.list (api/shader_tools.cpp, ADR-3186).
void registerShaderTools(ai::ToolRegistry& registry);
// ADR-3391: look_picker.* (src/api/look_picker_tools.cpp).
void registerLookPickerTools(ai::ToolRegistry& registry);
// ADR-3393: overlay.* (src/api/overlay_tools.cpp).
void registerOverlayTools(ai::ToolRegistry& registry);
// project.set_live_mode and the midi.* tools (api/live_tools.cpp, ADR-3320).
void registerLiveTools(ai::ToolRegistry& registry);
// harmony.get, harmony.set and harmony.remove (api/harmony_tools.cpp, ADR-3398).
void registerHarmonyTools(ai::ToolRegistry& registry);
// A render job as render.capture submits it (api/render_tools.cpp), with `amend` run on the project copy it renders
// before the job is queued (ADR-3187: shader.check puts its candidate layer in the copy).
[[nodiscard]] ai::ToolResult submitRenderJob(const nlohmann::json& args, ai::ToolContext& ctx, const std::string& tool,
                                             RenderRequest request, const std::filesystem::path& reported,
                                             const std::function<Result<void>(const std::filesystem::path&)>& amend);
//
// {project, scene, savedAt, dirty}: how session.info, project.diff_saved and the transaction results
// report `Engine::revisions()` (ADR-2154).
[[nodiscard]] nlohmann::json revisionsJson(const app::ProjectRevisions& revisions);
// ADR-2163: the content hash `document.get` reports ("sha256:" of the canonical dump), shared with render provenance
// and output.list so a client can compare them.
[[nodiscard]] std::string documentHash(const nlohmann::json& document);

} // namespace avgen::api
