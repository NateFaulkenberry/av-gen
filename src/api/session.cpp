#include "api/session.hpp"
#include "api/picture_tools.hpp"
#include "api/asset_root.hpp"
#include "api/camera_route_tools.hpp"

#include "ai/approval_tools.hpp"
#include "ai/director_tools.hpp"
#include "ai/engine_tools.hpp"
#include "ai/music_tools.hpp"
#include "ai/persistent_changes.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "control/control_map.hpp"
#include "params/modulation.hpp"
#include "params/serialization.hpp"
#include "scene/composition.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <unistd.h>
#include <cmath>
#include <ctime>
#include <fstream>
#include <set>
#include <span>

namespace avgen::api {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

std::atomic<std::uint64_t> gNextSession{1};

ai::ToolError err(ai::ToolErrorCode code, std::string message, std::string recovery = {}, json details = nullptr) {
    return ai::ToolError{code, std::move(message), std::move(recovery), std::move(details)};
}

// The session's own tools: they ARE the transaction machinery, so they are never wrapped in one. ADR-2159: the
// `job.*` tools read and cancel the session's job records, which no transaction covers either.
bool isSessionTool(const ai::Tool& tool) {
    const std::string domain = tool.definition.domain();
    return domain == "session" || domain == "transaction" || domain == "job";
}

// ADR-2154: an authored change to the composition's structure also bumps the scene revision.
app::RevisionScope revisionScope(const ai::Tool& tool) {
    return tool.definition.domain() == "scene" ||
                   tool.definition.annotations.effectiveExecutionClass() == ai::ExecutionClass::Structural
               ? app::RevisionScope::Scene
               : app::RevisionScope::Project;
}

// ADR-2155: what a GPU tool answers on a host that cannot render, when asked and when called.
constexpr std::string_view kNoGpuHost = "this host cannot render (no GPU half, or no device could be created)";

void collectStrings(const json& j, std::vector<std::string>& out) {
    if (j.is_string()) {
        out.push_back(j.get<std::string>());
    } else if (j.is_object() || j.is_array()) {
        for (const auto& v : j) {
            collectStrings(v, out);
        }
    }
}

json readJsonFile(const fs::path& path) {
    std::ifstream in(path);
    if (!in) {
        return nullptr;
    }
    json j = json::parse(in, nullptr, false);
    return j.is_discarded() ? json(nullptr) : j;
}

} // namespace

const char* clientKindName(ClientKind kind) {
    switch (kind) {
    case ClientKind::Studio: return "studio";
    case ClientKind::StudioAgent: return "studio-agent";
    case ClientKind::Cli: return "cli";
    case ClientKind::JsonRpc: return "json-rpc";
    case ClientKind::Mcp: return "mcp";
    case ClientKind::Test: return "test";
    }
    return "test";
}

const char* hostPolicyName(HostPolicy policy) {
    return policy == HostPolicy::Live ? "live" : "authoring";
}

json ClientInfo::toJson() const {
    return json{{"kind", clientKindName(kind)}, {"name", name}, {"version", version}};
}

json Actor::toJson() const {
    json j{{"role", role}};
    if (!delegation.empty()) {
        j["delegation"] = delegation;
    }
    return j;
}

Actor Session::effectiveActor(const CallOptions& options) const {
    const ClientInfo c = client();
    // Only a session the host made for Studio's own use may name an actor; a client of any other kind (JSON-RPC, MCP,
    // CLI) is named from what it is and what it called itself, so no client can pass as Studio's agent.
    if (isStudioClient(c.kind)) {
        if (options.actor && !options.actor->role.empty()) {
            return *options.actor;
        }
        return Actor{c.kind == ClientKind::Studio ? "person" : "assistant", {}};
    }
    return Actor{std::string(clientKindName(c.kind)) + ":" + c.name, {}};
}

json ToolAvailability::toJson(std::string_view name) const {
    json j{{"name", std::string(name)}, {"supported", supported}, {"available", available}, {"permitted", permitted}};
    if (!unavailableReason.empty()) {
        j["unavailableReason"] = unavailableReason;
    }
    if (!deniedReason.empty()) {
        j["deniedReason"] = deniedReason;
    }
    return j;
}

// ---- results ---------------------------------------------------------------------------------------

json CallResult::toWire() const {
    json changesJson = json::array();
    for (const ai::ChangeRecord& c : changes) {
        changesJson.push_back(json{{"target", c.target}, {"detail", c.detail}, {"clamped", c.clamped}});
    }
    json warningsJson = json::array();
    for (const Warning& w : warnings) {
        json entry{{"code", w.code}, {"message", w.message}};
        if (!w.pointer.empty()) {
            entry["pointer"] = w.pointer;
        }
        warningsJson.push_back(std::move(entry));
    }
    json j{{"success", success},
           {"result", success ? result : json(nullptr)},
           {"summary", summary},
           {"changes", std::move(changesJson)},
           {"warnings", std::move(warningsJson)},
           {"transaction", transaction ? json(*transaction) : json(nullptr)},
           {"job", job ? json(*job) : json(nullptr)}};
    if (!success && error) {
        json e{{"code", ai::toolErrorCodeName(error->code)}, {"message", error->message}, {"recovery", error->recovery}};
        if (error->details.is_object() && !error->details.empty()) {
            e["details"] = error->details;
        }
        j["error"] = std::move(e);
    }
    return j;
}

ai::ToolResult CallResult::toToolResult() const {
    ai::ToolResult r;
    r.success = success;
    r.value = success ? result : json::object();
    r.summary = summary;
    r.error = error;
    return r;
}

CallResult CallResult::refused(ai::ToolError error) {
    CallResult r;
    r.success = false;
    r.result = json::object();
    r.summary = error.message;
    r.error = std::move(error);
    return r;
}

// ---- the local host ----------------------------------------------------------------------------------

std::optional<ai::ToolError> Host::submitJob(JobSubmission /*submission*/) {
    return err(ai::ToolErrorCode::Unavailable, std::string(kNoGpuHost), "run it in avgen serve or avgen call",
               json{{"field", "gpu"}});
}

std::vector<app::TimePolicy> Host::offeredTimePolicies() { return {engine().timePolicy()}; }

// ADR-2167: session.info's `show`: the host's show with its reasons, and the machine GPU lock its show holds.
static json showInfoJson(Host& host) {
    const ShowState s = host.showState();
    json out{{"active", s.active},
             {"reasons", s.reasonsJson()},
             {"remainingSeconds", s.remainingSeconds ? json(*s.remainingSeconds) : json(nullptr)}};
    const std::optional<ShowLockState> lock = host.showLock();
    out["gpuLock"] = lock ? lock->toJson() : json(nullptr);
    return out;
}

void LocalHost::setPerformanceMode(bool on) {
    performanceMode_ = on;
    engine_->setPerforming(on);
}

ShowState LocalHost::showState() {
    ShowState s = show_ ? show_() : ShowState{};
    if (performanceMode_) {
        s.reasons.push_back(ShowReason::Performance);
        s.active = true;
    }
    return s;
}

Host::SceneHashAnswer Host::sceneHash() {
    SceneHashAnswer out;
    app::Engine& e = engine();
    if (e.composition() == nullptr) {
        return out;
    }
    out.edits = edits_;
    out.project = e.revisions().project;
    out.scene = e.revisions().scene;
    if (!showRunning()) {
        out.document = e.composition()->toJson();
    } else if (knownSceneHash_ && knownSceneHash_->edits == edits_ && knownSceneHash_->project == out.project &&
               knownSceneHash_->scene == out.scene) {
        out.hash = knownSceneHash_->hash;
    }
    return out;
}

void Host::rememberSceneHash(const SceneHashAnswer& of, const std::string& hash) {
    knownSceneHash_ = KnownSceneHash{hash, of.edits, of.project, of.scene};
}

ShowState Host::showState() {
    ShowState s;
    s.active = showRunning();
    if (s.active) {
        s.remainingSeconds = showRemainingSeconds();
    }
    return s;
}

std::vector<app::TimePolicy> LocalHost::offeredTimePolicies() {
    if (offered_.empty()) {
        return Host::offeredTimePolicies();
    }
    return offered_;
}

void LocalHost::installHooks(ai::ToolContext& ctx) {
    if (performance_) {
        ctx.setPerformanceSource(performance_);
    }
    if (recording_) {
        ctx.setRecordingHook(recording_);
    }
    if (watch_) {
        ctx.setWatchHook(watch_);
    }
    if (evaluation_) {
        ctx.setEvaluationHook(evaluation_);
    }
    if (profile_) {
        ctx.setProfileHook(profile_);
    }
    ctx.setDirector(&directorSeam());
}

// ---- registry ----------------------------------------------------------------------------------------

void registerAllTools(ai::ToolRegistry& registry) {
    ai::registerEngineTools(registry);
    ai::registerDirectorTools(registry);
    ai::registerMusicTools(registry);
    registerSessionTools(registry);
    registerRenderTools(registry);
    registerAssetTools(registry);
    registerReferenceTools(registry);
    registerPictureTools(registry); // ADR-3371
    registerFootageTools(registry);
    registerExportTool(registry);
    registerViewTools(registry);
    registerNavTools(registry);
    registerCrowdTools(registry);
    registerContactTools(registry);
    registerTimelineTools(registry);
    registerCameraRouteTools(registry);
    registerDocumentTools(registry);
    registerMaterialTools(registry);
    registerWaterTools(registry);
    registerShaderTools(registry);
    registerLookPickerTools(registry);
    registerOverlayTools(registry); // ADR-3393
    registerLiveTools(registry);
    registerHarmonyTools(registry);
}

// ---- life cycle --------------------------------------------------------------------------------------

namespace {

// ADR-2161: the UTC second the session started, the process and the per-process counter. Two sessions in one process
// differ in the counter, two processes in the pid (or the second), so no random source is needed (core/rng.hpp).
std::string sessionUid(std::uint64_t id) {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char stamp[32];
    std::strftime(stamp, sizeof stamp, "%Y%m%dT%H%M%SZ", &tm);
    return fmt::format("s-{}-{}-{}", stamp, static_cast<long long>(::getpid()), id);
}

} // namespace

Session::Session(SessionOptions options, Host& host)
    : id_(gNextSession.fetch_add(1, std::memory_order_relaxed)), uid_(sessionUid(id_)), client_(std::move(options.client)),
      policy_(options.policy), webFetchPolicy_(std::move(options.webFetchPolicy)),
      keepsPlayingApart_(options.keepsPlayingApart),
      permissions_(std::move(options.permissions)), snapshots_(options.snapshotCapacity),
      host_(&host) {
    jobs_->setIdPrefix(uid_ + "/");
    registerAllTools(registry_);
    for (ai::Tool& tool : options.extraTools) {
        registry_.add(std::move(tool));
    }
    defaultSink_ = std::make_unique<ai::SnapshotTransactionSink>(host.engine(), snapshots_);
    implicitSink_ = std::make_unique<ai::SnapshotTransactionSink>(host.engine(), implicitSnapshots_);
    sink_ = defaultSink_.get();
}

ClientInfo Session::client() const {
    const std::lock_guard lock(clientMutex_);
    return client_;
}

void Session::identifyClient(std::string name, std::string version) {
    const std::lock_guard lock(clientMutex_);
    client_.name = std::move(name);
    client_.version = std::move(version);
}

Result<std::unique_ptr<Session>> Session::create(SessionOptions options, Host& host) {
    // ADR-2320 (E39): the assistant never holds live control, whatever the editor decided for the person.
    if (options.client.kind == ClientKind::StudioAgent) {
        options.permissions.liveControl = false;
    }
    for (const auto* roots : {&options.permissions.readRoots, &options.permissions.writeRoots, &options.permissions.settingsReadRoots}) {
        for (const fs::path& root : *roots) {
            if (root.empty() || root.is_relative()) {
                return fail("session root '{}' is not an absolute path: a root must not depend on the working "
                            "directory",
                            root.string());
            }
        }
    }
    std::unique_ptr<Session> session(new Session(std::move(options), host));
    log::info("api: session {} ({}) ready -- {} tool(s), policy {}", session->id_, clientKindName(session->client_.kind),
              session->registry_.size(), hostPolicyName(session->policy_));
    return session;
}

Session::~Session() {
    if (state() != SessionState::Closed) {
        close();
    }
    // The snapshots its renders loaded. A job still running in a host that outlives the session has its engine
    // loaded already; nothing reads the copy after the load.
    if (!scratch_.empty()) {
        std::error_code ec;
        fs::remove_all(scratch_, ec);
    }
}

Result<fs::path> Session::scratchDir() {
    const std::lock_guard lock(scratchMutex_);
    if (!scratch_.empty()) {
        return scratch_;
    }
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec);
    if (ec) {
        return fail("no temporary directory for the session's scratch files: {}", ec.message());
    }
    const fs::path dir = base / fmt::format("avgen-session-{}-{}", static_cast<long long>(::getpid()), id_);
    fs::create_directories(dir, ec);
    if (ec) {
        return fail("cannot create the session's scratch directory '{}': {}", dir.string(), ec.message());
    }
    scratch_ = fs::weakly_canonical(dir, ec);
    if (ec) {
        scratch_ = dir;
    }
    return scratch_;
}

void Session::close() {
    SessionState expected = SessionState::Ready;
    if (!state_.compare_exchange_strong(expected, SessionState::Closing)) {
        return;
    }
    // ADR-2159: this session's jobs stop with it (partial output is kept, as job.cancel keeps it).
    cpuJobs_.cancelAll(); // ADR-2440: a CPU job stops at its next checkpoint; the destructor joins it
    if (host_->queue().running()) {
        host_->cancelJobs(*jobs_);
    }
    if (explicit_) {
        if (host_->queue().running()) {
            // Host thread: roll back here, as the Orchestrator rolls back a cancelled task.
            const std::string id = explicit_->id;
            (void)rollbackTransaction(id);
        } else {
            // The queue has stopped: the engine is being torn down, and touching it is the race the queue
            // exists to prevent. The project is left as the transaction left it.
            log::warn("api: session {} closed with transaction '{}' open; the host stopped, so it is abandoned", id_,
                      explicit_->id);
            explicit_->txn->abandon();
            FileClaims::instance().rolledBack(transactionKey(explicit_->id));
            explicit_.reset();
        }
    }
    state_.store(SessionState::Closed, std::memory_order_release);
}

std::size_t Session::pump(double budgetMs) { return host_->queue().pump(budgetMs); }

SessionPermissions Session::permissions() const {
    const std::lock_guard lock(permissionsMutex_);
    return permissions_;
}

Result<void> Session::narrow(SessionPermissions narrower) {
    const std::lock_guard lock(permissionsMutex_);
    if (!narrower.within(permissions_)) {
        return fail("a session's permissions can be narrowed, never widened");
    }
    permissions_ = std::move(narrower);
    return {};
}

void Session::setReadAccessSource(ReadAccessSource source) {
    const std::lock_guard lock(readableMutex_);
    readAccessSource_ = std::move(source);
}

ReadAccessSource Session::readAccessSource() const {
    const std::lock_guard lock(readableMutex_);
    return readAccessSource_;
}

std::optional<std::vector<fs::path>> Session::readableFolders() const {
    const ReadAccessSource source = readAccessSource();
    if (!source) {
        return std::nullopt;
    }
    return source().folders;
}

Result<void> Session::grantWriteRoot(const fs::path& folder) {
    if (!mayReceiveGrants(client().kind)) {
        return fail("a {} session may not receive a folder grant", clientKindName(client().kind));
    }
    if (folder.empty() || !folder.is_absolute()) {
        return fail("a granted folder must be an absolute path, not '{}'", folder.string());
    }
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) {
        return fail("'{}' is not a folder", folder.string());
    }
    const fs::path root = folder.lexically_normal();
    const std::lock_guard lock(permissionsMutex_);
    for (const fs::path& existing : permissions_.writeRoots) {
        if (pathInside(root, existing)) {
            return {};
        }
    }
    permissions_.writeRoots.push_back(root);
    log::info("api: session {} may now write in {} (the person chose it)", id_, root.string());
    return {};
}

Result<void> Session::setTransactionSink(ai::TransactionSink* sink) {
    if (explicit_) {
        return fail("the transaction sink cannot change while transaction '{}' is open", explicit_->id);
    }
    sink_ = sink != nullptr ? sink : defaultSink_.get();
    return {};
}

PathPolicy Session::pathsNow() const { return PathPolicy(permissions(), &host_->engine(), readAccessSource()); }

std::string Session::transactionKey(const std::string& id) const { return fmt::format("s{}/{}", id_, id); }

bool Session::onHost(const std::function<void(app::Engine&)>& fn, const ai::CancelToken& cancel,
                     std::chrono::milliseconds timeout) {
    return host_->queue().run([&] { fn(host_->engine()); }, cancel, timeout);
}

// ---- refusals ----------------------------------------------------------------------------------------

std::optional<ai::ToolError> Session::permissionDenial(const ai::Tool& tool) const {
    const SessionPermissions perms = permissions();
    const ai::ToolAnnotations& a = tool.definition.annotations;
    const std::string& name = tool.definition.name;
    // ADR-2320 (E48): only the person's session may put the host into a show.
    if (name == kPerformanceModeSetter && !maySetPerformanceMode(client_.kind)) { // the kind never changes
        return err(ai::ToolErrorCode::PermissionDenied,
                   fmt::format("'{}' is the person's: a {} session may not set performance mode", name,
                               clientKindName(client_.kind)),
                   "performance mode is set from Studio's Perform controls", json{{"field", "client"}});
    }
    // ADR-3203: the person's own writing of the creative direction is the person's session's alone.
    if (name == kPersonCreativeDirectionTool && !mayWriteCreativeDirectionAsPerson(client_.kind)) {
        return err(ai::ToolErrorCode::PermissionDenied,
                   fmt::format("'{}' is the person's: a {} session may not write text as theirs", name,
                               clientKindName(client_.kind)),
                   "draft with project.set_creative_direction; the person keeps a draft as their own",
                   json{{"field", "client"}});
    }
    // "read" and "write" are not refused here: whether a path is inside a root is the PathPolicy's answer,
    // given when the tool resolves the path it was handed (a group node needs no file at all). A session
    // with no roots gets the same PermissionDenied from there, with the same recovery.
    for (const std::string& p : a.permissions) {
        if (p == "subprocess" && !perms.subprocess) {
            return err(ai::ToolErrorCode::PermissionDenied,
                       fmt::format("'{}' starts a child process, which this session may not", name),
                       "start the session with --allow-subprocess", json{{"field", "subprocess"}});
        }
        if (p == "network" && !perms.network) {
            return err(ai::ToolErrorCode::PermissionDenied,
                       fmt::format("'{}' fetches from the web, which this session may not", name),
                       "start the session with --allow-network", json{{"field", "network"}});
        }
        if (p == "gpu" && !perms.gpu) {
            return err(ai::ToolErrorCode::PermissionDenied, fmt::format("'{}' needs the GPU, which this session may "
                                                                        "not use",
                                                                        name),
                       "start a session with GPU access", json{{"field", "gpu"}});
        }
        if (p == "write" && perms.projectAccess != ProjectAccess::ReadWrite) {
            return err(ai::ToolErrorCode::PermissionDenied,
                       fmt::format("'{}' writes files, and this session is read-only", name),
                       "start a session with projectAccess read-write", json{{"field", "projectAccess"}});
        }
    }
    if (isSessionTool(tool)) {
        return std::nullopt;
    }
    if (perms.projectAccess != ProjectAccess::ReadWrite && (a.mutatesProject || a.mutatesSession)) {
        if (perms.projectAccess == ProjectAccess::None || a.mutatesProject || tool.definition.domain() == "project") {
            return err(ai::ToolErrorCode::PermissionDenied,
                       fmt::format("'{}' changes the project, and this session's project access is '{}'", name,
                                   projectAccessName(perms.projectAccess)),
                       "start a session with projectAccess read-write", json{{"field", "projectAccess"}});
        }
    }
    return std::nullopt;
}

namespace {

// ADR-2409: the base components of the named parameters now (a missing path is skipped).
std::map<std::string, std::vector<float>> baseValues(app::Engine& engine, const std::vector<std::string>& paths) {
    std::map<std::string, std::vector<float>> out;
    const params::RunWrites::Authored keys(engine.keyWrites(), engine.params(), params::RunWrites::Authored::KeysOnly{});
    for (const std::string& path : paths) {
        if (const params::IParameter* p = engine.params().find(path); p != nullptr) {
            std::vector<float> components(p->componentCount());
            for (std::size_t i = 0; i < components.size(); ++i) {
                components[i] = p->baseComponent(i);
            }
            out[path] = std::move(components);
        }
    }
    return out;
}

// `affected` for a values transaction: the parameters whose base differs between two readings.
json valuesAffected(const std::map<std::string, std::vector<float>>& before,
                    const std::map<std::string, std::vector<float>>& after) {
    json changed = json::array();
    for (const auto& [path, was] : before) {
        const auto now = after.find(path);
        if (now != after.end() && now->second != was) {
            changed.push_back(path);
        }
    }
    json out;
    out["domains"] = changed.empty() ? json::array() : json::array({"parameters"});
    out["parameters"] = json{{"changed", changed}, {"added", json::array()}, {"removed", json::array()}};
    out["routes"] = json{{"added", json::array()}, {"removed", json::array()}, {"changed", json::array()}};
    out["nodes"] = json{{"added", json::array()}, {"removed", json::array()}, {"changed", json::array()}};
    out["scene"] = json{{"hashBefore", nullptr}, {"hashAfter", nullptr}};
    return out;
}

// ADR-2409: the one thing a values transaction lets a call write: a parameter in its scope.
std::optional<std::string> pathOutsideScope(const std::string& tool, const json& args,
                                            const std::vector<std::string>& scope) {
    if ((tool != "parameter.set" && tool != "parameter.reset") || !args.is_object() || !args.contains("path") ||
        !args.at("path").is_string()) {
        return std::string{};
    }
    const std::string path = args.at("path").get<std::string>();
    return std::find(scope.begin(), scope.end(), path) == scope.end() ? std::optional<std::string>(path)
                                                                      : std::nullopt;
}

// The parameters a call sets, when they are all it does: its rollback point and its undo step hold those alone, whatever the
// size of the scene. Nothing when the call may write more, or names what is not there.
std::optional<std::vector<std::string>> valuePathsOf(app::Engine& engine, const std::string& tool, const json& args) {
    std::vector<std::string> out;
    if (tool == "parameter.set" || tool == "parameter.reset") {
        out.push_back(args.value("path", std::string{}));
    } else if (tool == "environment.set") {
        if (const auto values = args.find("values"); values != args.end() && values->is_object()) {
            for (const auto& [path, value] : values->items()) {
                out.push_back(path);
            }
        }
    } else if (tool == "scene.set_node_transform" || tool == "scene.set_node_visible") {
        const scene::Composition* comp = engine.composition();
        const scene::CompositionNode* node = comp != nullptr ? comp->findNode(args.value("name", std::string{})) : nullptr;
        if (node == nullptr) {
            return std::nullopt;
        }
        const params::IParameter* const transform[] = {node->positionParam, node->rotationParam, node->scaleParam};
        const params::IParameter* const visible[] = {node->visibleParam};
        for (const params::IParameter* p : tool == "scene.set_node_visible" ? std::span<const params::IParameter* const>(visible)
                                                                           : std::span<const params::IParameter* const>(transform)) {
            if (p == nullptr) {
                return std::nullopt;
            }
            out.emplace_back(p->path());
        }
    }
    const bool all = std::all_of(out.begin(), out.end(), [&](const std::string& path) { return engine.params().find(path) != nullptr; });
    return !out.empty() && all ? std::optional(std::move(out)) : std::nullopt;
}

} // namespace

std::optional<ai::ToolError> Session::livePolicyRefusal(const ai::Tool& tool, const json* args, bool showApproved) {
    // ADR-3337: while a take plays, only reads are answered. Refused for every client and tier: the change would land in
    // the take's state and be thrown away when it stops.
    if (!tool.definition.annotations.readOnly && host_->watchingTake()) {
        return err(ai::ToolErrorCode::Busy,
                   fmt::format("'{}' is refused while a recorded take is playing in Studio: the change would be lost "
                               "when the take stops",
                               tool.definition.name),
                   "reads stay available; stop the take and call again; the call is not queued",
                   json{{"field", "policy"}});
    }
    // ADR-2397: a patch of the project document rewrites the audio, the source rack or the sequence, none of which a
    // show can take mid-frame. Refused for every client, Studio's own sessions and an approval included: this rule has
    // no exemption. A dry run builds a patched document (tens of milliseconds on a large project), so it is refused too.
    // It depends on the arguments, so it is not a tier; the tier rule below covers the rest of `document.patch`.
    if (args != nullptr && tool.definition.name == "document.patch" && args->is_object() &&
        args->value("document", std::string{}) == "project" && host_->showRunning()) {
        json details{{"field", "policy"}};
        if (const auto remaining = host_->showRemainingSeconds(); remaining && *remaining > 0.0) {
            details["retryAfterMs"] = static_cast<std::int64_t>(std::ceil(*remaining * 1000.0));
        }
        return err(ai::ToolErrorCode::Busy,
                   "'document.patch' on the project is refused while the host is running a show: it rewrites what the "
                   "audience is hearing and watching",
                   "reads stay available; retry when the show stops", std::move(details));
    }
    // ADR-3356: a look at the project at another moment builds a private copy of it and replays it, which competes with
    // the show's frames for the machine. The untimed look (the camera the last frame used) is a read and stays Safe;
    // this depends on the arguments, so it is not a tier. Refused before anything is copied.
    if (args != nullptr && tool.definition.name == "render.probe" && args->is_object() &&
        (args->contains("time") || args->contains("frame")) && host_->showRunning() && !exemptFromLivePolicy(client_.kind)) {
        json details{{"field", "policy"}};
        if (const auto remaining = host_->showRemainingSeconds(); remaining && *remaining > 0.0) {
            details["retryAfterMs"] = static_cast<std::int64_t>(std::ceil(*remaining * 1000.0));
        }
        return err(ai::ToolErrorCode::Busy,
                   "'render.probe' at a time is refused while the host is running a show: it builds a private copy of "
                   "the project, which competes with the show for the machine",
                   "ask without time or frame (the camera the last frame used), or retry when the show stops",
                   std::move(details));
    }
    // The kind never changes. ADR-2412 (E5): the assistant (`StudioAgent`) is under the policy like an external client;
    // only the person's operator session is exempt, and only it may approve a call (`showApproved`).
    if (policy_ != HostPolicy::Live || exemptFromLivePolicy(client_.kind) ||
        (showApproved && maySetShowApproved(client_.kind))) {
        return std::nullopt;
    }
    // ADR-2411 (E6): the tier is the tool's own, published in the catalogue. A tool nobody classified is held back as
    // `Never` (the sweep test keeps that from shipping).
    // ADR-2418: a tier may depend on one argument (a values gesture is Safe); the catalogue says which, not this code.
    const ai::LiveShowVerdict verdict = tool.definition.annotations.liveShowFor(args);
    const ai::LiveShow tier = verdict.tier;
    if (tier == ai::LiveShow::Safe || !host_->showRunning()) {
        return std::nullopt;
    }
    const std::string& name = tool.definition.name;
    json details{{"field", "policy"}, {"liveShow", ai::liveShowName(tier)}};
    if (const auto remaining = host_->showRemainingSeconds(); remaining && *remaining > 0.0) {
        details["retryAfterMs"] = static_cast<std::int64_t>(std::ceil(*remaining * 1000.0));
    }
    const std::string why = verdict.why.empty() ? "it is not safe while the show runs" : verdict.why;
    return err(ai::ToolErrorCode::Busy,
               fmt::format("'{}' is refused while the host is running a live show: {}", name, why),
               tier == ai::LiveShow::Paused
                   ? "waits for the show to stop; read-only calls stay available; a values-only gesture "
                     "(transaction.begin scope values) is allowed; the call is not queued"
                   : "waits for the show to stop; read-only calls stay available; the call is not queued",
               std::move(details));
}

std::string Session::unavailability(const ai::Tool& tool, ai::ToolContext& ctx) {
    if (std::find(tool.definition.annotations.permissions.begin(), tool.definition.annotations.permissions.end(),
                  "gpu") != tool.definition.annotations.permissions.end() &&
        !host_->canRender()) {
        return std::string(kNoGpuHost);
    }
    for (const std::string& r : tool.definition.annotations.requirements) {
        if (r == "composition" && host_->engine().composition() == nullptr) {
            return "no composition is loaded";
        }
        if (r == "performance" && !ctx.hasPerformanceSource()) {
            return "no renderer is attached to this host";
        }
        if (r == "recording" && !ctx.recordingHook()) {
            return "this host has no recorder installed";
        }
        if (r == "watch" && !ctx.watchHook()) {
            return "this host has no watcher installed";
        }
        if (r == "evaluation" && !ctx.evaluationHook()) {
            return "this host has no evaluator installed";
        }
        if (r == "profile" && !ctx.profileHook()) {
            return "this host has no live profiler installed";
        }
        if (r == "viewport" && host_->view() == nullptr) {
            return "this host has no viewport";
        }
    }
    return {};
}

void Session::prepareContext(ai::ToolContext& ctx, const PathPolicy& paths) {
    ctx.setPaths(paths);
    ctx.setSession(this);
    ctx.setSnapshots(&snapshots_);
    host_->installHooks(ctx);
}

// ---- the entry point -----------------------------------------------------------------------------------

CallResult Session::call(std::string_view toolName, const json& args, const CallOptions& options,
                         CallArtifacts* artifacts) {
    if (state() != SessionState::Ready) {
        return CallResult::refused(err(ai::ToolErrorCode::FailedPrecondition, "the session is closing",
                                       "start a new session"));
    }
    // The caller's thread: the registry is immutable and validation is pure, so a malformed call is
    // refused without costing the host thread anything.
    const ai::Tool* tool = registry_.find(toolName);
    if (tool == nullptr) {
        return CallResult::refused(ai::ToolRegistry::unknownTool(toolName));
    }
    if (auto e = ai::ToolRegistry::checkArguments(*tool, args)) {
        return CallResult::refused(std::move(*e));
    }
    if (auto e = permissionDenial(*tool)) {
        return CallResult::refused(std::move(*e));
    }
    // ADR-2159: `job.wait` blocks the caller on the job table, never the host thread -- unless the caller IS the
    // host thread (a one-shot client), which runs the body inline and drives the jobs while it waits.
    if (tool->definition.name == "job.wait" && !host_->queue().onPumpingThread()) {
        return waitOnCaller(args, options);
    }
    CallResult out;
    CallArtifacts own;
    CallArtifacts& left = artifacts != nullptr ? *artifacts : own;
    ai::ToolContext::OffloadFn offload;
    std::optional<std::shared_future<void>> pending;
    std::uint64_t asked = 0;
    bool ran = host_->queue().run(
        [&] {
            asked = host_->engine().seenCopiesStarted();
            out = runOnHost(*tool, args, options, &left, pending, &offload);
        },
        options.cancel, options.timeout);
    // ADR-3342: the call reads a copy that is still being built. It is waited for here, on the caller's thread, and the
    // call run again. A caller on the host thread is not made to wait: it is told to ask again.
    for (int attempt = 0; ran && pending && !host_->queue().onPumpingThread() && attempt < 3; ++attempt) {
        const auto deadline = std::chrono::steady_clock::now() + options.timeout;
        while (pending->wait_for(std::chrono::milliseconds(20)) != std::future_status::ready) {
            if (options.cancel.cancelled() || std::chrono::steady_clock::now() > deadline) {
                return CallResult::refused(err(ai::ToolErrorCode::Cancelled,
                                               fmt::format("'{}' stopped waiting for the scene to be read", toolName),
                                               "retry; nothing was applied"));
            }
        }
        pending.reset();
        ran = host_->queue().run(
            [&] {
                host_->engine().setSeenOwed(asked);
                out = runOnHost(*tool, args, options, &left, pending, &offload);
                host_->engine().setSeenOwed(std::nullopt);
            },
            options.cancel, options.timeout);
    }
    if (!ran) {
        return CallResult::refused(err(ai::ToolErrorCode::Cancelled,
                                       fmt::format("'{}' did not run: the call was cancelled or the host did not "
                                                   "service it in time",
                                                   toolName),
                                       "retry; nothing was applied"));
    }
    if (auto rest = std::exchange(left.rest, {})) {
        // ADR-3362: a read's file work, here on the caller's thread: the host thread (Studio's frames) is not held by it.
        const ai::ToolResult r = rest();
        out.success = r.success;
        out.result = r.success ? r.value : json::object();
        out.summary = r.summary;
        out.error = r.error;
    }
    if (offload) {
        return finishOffloaded(std::move(out), std::move(offload), options);
    }
    return out;
}

CallResult Session::runOnHost(const ai::Tool& tool, const json& args, const CallOptions& options,
                              CallArtifacts* artifacts, std::optional<std::shared_future<void>>& pending,
                              ai::ToolContext::OffloadFn* offload) {
    if (state() == SessionState::Closed) {
        return CallResult::refused(err(ai::ToolErrorCode::FailedPrecondition, "the session is closed",
                                       "start a new session"));
    }
    if (auto e = livePolicyRefusal(tool, &args, options.showApproved)) {
        return CallResult::refused(std::move(*e));
    }
    const ai::ToolAnnotations& a = tool.definition.annotations;
    if (std::find(a.permissions.begin(), a.permissions.end(), "gpu") != a.permissions.end() && !host_->canRender()) {
        return CallResult::refused(err(ai::ToolErrorCode::Unavailable,
                                       fmt::format("'{}' needs the GPU: {}", tool.definition.name, kNoGpuHost),
                                       "run it in avgen serve or avgen call (their host renders), on a machine with a GPU",
                                       json{{"field", "gpu"}}));
    }
    // ADR-3342: from an agent's call on, what is played stays apart from what the call reads and writes.
    if (keepsPlayingApart_ && effectiveActor(options).role != "person") {
        host_->engine().noteAgentCall();
    }
    const std::string& name = tool.definition.name;
    const bool sessionTool = isSessionTool(tool);
    // ADR-2159: a render job changes neither the project nor anything a transaction restores (it reads a snapshot
    // and writes files outside the document), so a client may preview an open transaction's state.
    // ADR-3371: a crop of a picture is the same, and an approval is the person's word, which no transaction takes back.
    const bool renderJob = a.effectiveExecutionClass() == ai::ExecutionClass::Job && !a.mutatesProject &&
                           (tool.definition.domain() == "render" || tool.definition.domain() == "picture");
    const bool mutating = !a.readOnly && !sessionTool && !renderJob && !ai::isApprovalTool(name);

    OpenTransaction* joined = nullptr;
    if (options.transaction) {
        if (!explicit_ || explicit_->id != *options.transaction) {
            return CallResult::refused(err(
                ai::ToolErrorCode::FailedPrecondition, fmt::format("there is no open transaction '{}'", *options.transaction),
                "transaction.status reports the open one; transaction.begin opens one",
                json{{"field", "transaction"}}));
        }
        joined = &*explicit_;
    } else if (explicit_ && mutating) {
        return CallResult::refused(err(
            ai::ToolErrorCode::FailedPrecondition,
            fmt::format("transaction '{}' is open, and '{}' does not name it", explicit_->id, name),
            "pass the open transaction's id with the call, or commit or roll it back first: a change made beside it "
            "would be rolled back with it",
            json{{"field", "transaction"}}));
    }
    if (joined != nullptr && joined->valuesScope && mutating) {
        // ADR-2409: a values transaction holds only its parameters' bases, so a rollback could not undo anything else.
        if (const auto outside = pathOutsideScope(name, args, joined->valuePaths)) {
            return CallResult::refused(err(
                ai::ToolErrorCode::FailedPrecondition,
                outside->empty() ? fmt::format("transaction '{}' has values scope: '{}' writes more than its parameters",
                                               joined->id, name)
                                 : fmt::format("transaction '{}' has values scope, and '{}' is not one of its "
                                               "parameters",
                                               joined->id, *outside),
                "a values transaction takes parameter.set and parameter.reset on the paths it named at begin; "
                "begin a document transaction for anything else",
                json{{"field", "scope"}}));
        }
    }
    bool accepted = false;
    if (joined != nullptr && mutating && !a.undoable) {
        if (options.irreversible != Irreversible::Accept) {
            return CallResult::refused(err(
                ai::ToolErrorCode::FailedPrecondition,
                fmt::format("'{}' cannot be undone by a rollback, and transaction '{}' would report it restored", name,
                            joined->id),
                "pass irreversible: accept to run it anyway (the transaction is then partial), or run it outside the "
                "transaction",
                json{{"field", "irreversible"}}));
        }
        accepted = true;
    }

    std::unique_ptr<ai::Transaction> implicit;
    std::string implicitId;
    // An implicit transaction's rollback point is kept apart from the session's own (`project.list_snapshots`):
    // one per mutating call would push a client's checkpoints out of the ring. A host that installed its own
    // sink (Studio's edit history) gets it, so an external client's call is one undo there too.
    ai::TransactionSink& implicitSink = sink_ == defaultSink_.get() ? *implicitSink_ : *sink_;
    if (joined == nullptr && a.mutatesProject && !sessionTool && implicitSink.available()) {
        implicitId = fmt::format("txn-{}", nextTransaction_++);
        // The history entry is named for what the tool does, its catalogue title ("Import an analysis stem"), never
        // for its dotted name (ADR-2434).
        const std::string label = tool.definition.title.empty() ? name : tool.definition.title;
        const auto values = args.is_object() ? valuePathsOf(host_->engine(), name, args) : std::nullopt;
        implicit = values ? std::make_unique<ai::Transaction>(implicitSink, label, *values)
                          : std::make_unique<ai::Transaction>(implicitSink, label);
    }
    const std::string key = joined != nullptr ? transactionKey(joined->id)
                            : implicit        ? transactionKey(implicitId)
                                              : std::string{};

    app::Engine& engine = host_->engine();
    // ADR-2154: the counters before the call. A failed call puts them back with its rollback; a successful
    // mutating one bumps once, unless its own work moved them (a save, an open, a pushed edit).
    const app::ProjectRevisions revisionsBefore = engine.revisions();
    ai::ToolContext ctx(engine);
    prepareContext(ctx, pathsNow());
    ctx.setCancelToken(options.cancel);
    ctx.setCanOffload(offload != nullptr); // ADR-3356: `Session::call` finishes a look on the caller's thread
    if (name == "project.save") {
        ctx.setSaveOffFrame(std::exchange(deferSave_, false) && client_.kind == ClientKind::Studio);
    }
    const Actor actor = effectiveActor(options);
    ctx.setActor(actor.toJson());
    ctx.onProgress = options.onProgress;
    ctx.setCanFinishElsewhere(artifacts != nullptr && a.readOnly);
    if (artifacts != nullptr) {
        ctx.setObservation(artifacts->observation);
    }
    const ai::ToolResult r = [&] {
        // ADR-3276: a tool that changes more of the scene than the project carries has the next save write the scene,
        // without having to say so itself. An instant tool writes values only.
        std::optional<app::Engine::SceneEditScope> sceneEdit;
        if (a.mutatesProject && a.effectiveExecutionClass() != ai::ExecutionClass::Instant) {
            // The rollback point just taken has the scene as it is; a transaction that was open already does not.
            sceneEdit.emplace(engine, implicit ? implicitSink.sceneAtBegin() : nullptr);
        }
        const bool before = engine.personReading();
        engine.setPersonReading(actor.role == "person"); // ADR-3342
        ai::ToolResult result = ai::ToolRegistry::run(tool, args, ctx);
        engine.setPersonReading(before);
        return result;
    }();
    if (joined != nullptr && a.mutatesProject) {
        engine.noteTransactionEdit(); // a failed one too: nothing puts back what it did before it failed
    }
    if (offload != nullptr && r.success && !a.mutatesProject) {
        *offload = ctx.takeOffload();
    }

    CompensationLog callFiles(key);
    for (const ai::ToolContext::FileEvent& event : ctx.files()) {
        callFiles.record(event);
    }
    if ((pending = engine.takeSeenPending())) {
        // It stopped before reading: whatever it began goes back, and the answer is made when the copy is there.
        if (offload != nullptr) {
            *offload = {}; // ADR-3356: nothing is looked at from a call that is to be asked again
        }
        if (implicit) {
            implicit->rollback();
            engine.restoreProjectRevisions(revisionsBefore);
        }
        static_cast<void>(callFiles.rollback([this](const fs::path& p) { return referencedOutside(p); }));
        return CallResult::refused(err(ai::ToolErrorCode::Busy,
                                       "the scene is being read without the live playing; nothing was applied",
                                       "ask again in a moment",
                                       json{{"field", "playing"}, {"retryAfterMs", 500}}));
    }

    CallResult out;
    out.success = r.success;
    out.result = r.success ? r.value : json::object();
    // ADR-2159: a render tool's job id is also the envelope's `job`, so a client finds it in one place.
    if (r.success && (a.effectiveExecutionClass() == ai::ExecutionClass::Job || tool.definition.domain() == "job") &&
        r.value.is_object() && r.value.contains("job") && r.value.at("job").is_string()) {
        out.job = r.value.at("job").get<std::string>();
    } else if (r.success && tool.definition.domain() == "job" && r.value.is_object() && r.value.contains("id") &&
               r.value.at("id").is_string()) {
        out.job = r.value.at("id").get<std::string>();
    }
    out.summary = r.summary;
    out.error = r.error;
    out.changes = ctx.changes().records();
    if (r.success) {
        for (const ai::ToolContext::CallWarning& w : ctx.warnings()) {
            out.warnings.push_back(Warning{w.code, w.message, w.pointer});
        }
    }
    if (artifacts != nullptr) {
        artifacts->proposal = ctx.proposal();
        artifacts->deferredProposal = ctx.deferredProposal();
        artifacts->deferredResult = ctx.deferredResult();
        artifacts->rest = r.success ? ctx.takeRest() : std::function<ai::ToolResult()>{};
    }
    if (r.success && a.mutatesProject) {
        host_->noteEdit();
    }
    const auto referenced = [this](const fs::path& p) { return referencedOutside(p); };
    if (!r.success) {
        // A failed call leaves nothing behind: its snapshot (when it had its own) goes back first, so the
        // file check sees the document as restored, then its own files.
        if (implicit) {
            implicit->rollback();
            engine.restoreProjectRevisions(revisionsBefore);
        }
        const auto files = callFiles.rollback(referenced);
        if (!files.kept.empty() || !files.deleted.empty()) {
            out.warnings.push_back(Warning{"call.filesRolledBack",
                                           fmt::format("{} file(s) deleted, {} kept", files.deleted.size(),
                                                       files.kept.size()),
                                           {}});
        }
        if (joined != nullptr) {
            ++joined->calls;
        }
    } else if (joined != nullptr) {
        ++joined->calls;
        if (mutating || !out.changes.empty() || out.job) {
            json entry{{"seq", joined->callLog.size() + 1}, {"tool", name}, {"actor", actor.toJson()}, {"ok", true}};
            json changes = json::array();
            for (const ai::ChangeRecord& c : out.changes) {
                changes.push_back(json{{"target", c.target}, {"detail", c.detail}});
            }
            entry["changes"] = std::move(changes);
            json files = json::array();
            for (const ai::ToolContext::FileEvent& e : ctx.files()) {
                if (e.kind != ai::ToolContext::FileEvent::Kind::Used) {
                    // ADR-2523: keyed as the transaction's file log keys it, or attribution cannot match the two.
                    files.push_back(CompensationLog::keyOf(e.path).string());
                }
            }
            entry["files"] = std::move(files);
            if (out.job) {
                entry["job"] = *out.job;
            }
            joined->callLog.push_back(std::move(entry));
        }
        if (engine.revisions().savedAt != revisionsBefore.savedAt) {
            // A save inside the request (ADR-3157: the orchestrator's `project.save`) wrote everything before it: nothing
            // is owed for those calls, only for what comes after.
            joined->pendingBump = false;
            joined->pendingScene = false;
        }
        if (a.mutatesProject) {
            // Bumped once, at commit. A call that moved the counters itself (a save inside the transaction
            // records everything before it) resets the debt to what came after it.
            if (engine.revisions() == revisionsBefore) {
                joined->pendingBump = true;
                joined->pendingScene = joined->pendingScene || revisionScope(tool) == app::RevisionScope::Scene;
                // ADR-3156: the project is unsaved from the first change, not from the commit. A request that runs for
                // minutes (a Create request, a decision it waits on) has edited the project the whole time, and the
                // unsaved flag, the title's marker and the close question must say so. Marked once: a project already
                // unsaved needs nothing, and the commit still bumps once for the whole request.
                if (!engine.revisions().dirty() || engine.savePending()) {
                    static_cast<void>(engine.bumpProjectRevisionFromHistory(revisionScope(tool)));
                }
            } else {
                joined->pendingBump = false;
                joined->pendingScene = false;
            }
        }
        joined->files.absorb(std::move(callFiles));
        if (accepted) {
            joined->partial = true;
            if (std::find(joined->irreversible.begin(), joined->irreversible.end(), name) == joined->irreversible.end()) {
                joined->irreversible.push_back(name);
            }
            out.warnings.push_back(Warning{"transaction.partial",
                                           fmt::format("'{}' is outside what transaction '{}' can roll back", name,
                                                       joined->id),
                                           {}});
        }
    } else {
        if (implicit) {
            implicit->commit();
        }
        if (a.mutatesProject && !sessionTool && engine.revisions() == revisionsBefore) {
            engine.bumpProjectRevision(revisionScope(tool));
        }
        callFiles.commit();
        FileClaims::instance().committed(key);
    }
    if (joined != nullptr) {
        out.transaction = joined->id;
    } else if (implicit) {
        out.transaction = implicitId;
    }
    return out;
}

CallResult Session::finishOffloaded(CallResult out, ai::ToolContext::OffloadFn work, const CallOptions& options) {
    // The look runs on the worker with what the host thread copied; its answer is handed back through this.
    auto answer = std::make_shared<ai::ToolResult>();
    auto fn = std::make_shared<ai::ToolContext::OffloadFn>(std::move(work));
    const auto job = host_->engine().offlineWorker().submit(
        [answer, fn](app::OfflineEnv& env) { *answer = (*fn)(env); }, options.supersedeKey,
        client_.kind == ClientKind::Studio);
    while (!job->wait(std::chrono::milliseconds(25))) {
        if (options.cancel.cancelled() || state() != SessionState::Ready) {
            // The caller went away (or the session is closing): the look stops at its next step and the answer is
            // not waited for; it frees what it holds when it ends.
            job->cancel();
            return CallResult::refused(err(ai::ToolErrorCode::Cancelled, "the look at the project was cancelled",
                                           "ask again when it is wanted"));
        }
    }
    if (!job->ran()) {
        return CallResult::refused(err(ai::ToolErrorCode::Cancelled,
                                       "the look at the project did not finish: the call was cancelled, or the "
                                       "project was closed or replaced meanwhile",
                                       "ask again about the project that is open"));
    }
    out.success = answer->success;
    out.result = answer->success ? answer->value : nlohmann::json::object();
    out.summary = answer->summary;
    out.error = answer->error;
    return out;
}

CallResult Session::waitOnCaller(const json& args, const CallOptions& options) {
    const std::string id = args.value("id", std::string{});
    const auto timeout = std::chrono::milliseconds(std::max<std::int64_t>(0, args.value("timeoutMs", std::int64_t{30'000})));
    const auto record = jobs_->wait(id, timeout, &options.cancel);
    if (!record) {
        return CallResult::refused(err(ai::ToolErrorCode::NotFound, fmt::format("no job '{}' in this session", id),
                                       "job.list reports this session's jobs", json{{"field", "id"}}));
    }
    return jobWaitResult(*record, !jobFinished(record->state));
}

// ---- files -------------------------------------------------------------------------------------------

bool Session::referencedOutside(const fs::path& file) {
    app::Engine& engine = host_->engine();
    std::error_code ec;
    const fs::path target = fs::weakly_canonical(file, ec);
    if (ec) {
        return false;
    }
    const fs::path projectDir = PathPolicy(permissions(), &engine).projectFolder();
    fs::path sceneDir;
    if (!engine.compositionPath().empty()) {
        sceneDir = fs::absolute(engine.compositionPath(), ec).parent_path();
    }
    const auto names = [&](const fs::path& candidate) {
        std::error_code e;
        return !candidate.empty() && fs::weakly_canonical(candidate, e) == target && !e;
    };
    const auto matches = [&](const std::string& s, const fs::path& base) {
        if (s.empty() || s.size() > 4096) {
            return false;
        }
        // ADR-2156: an asset id names a file too -- in a document, the folder its own registry is anchored to
        // (the scene's), and through the tools, the project's. Both are tested, so a save that wrote the id a
        // node was made from keeps the file a rollback would otherwise delete.
        if (s.starts_with("asset://project/")) {
            const auto underAnchor = [&](const fs::path& anchor) {
                return !anchor.empty() && names(assets::AssetRegistry(anchor).resolve(fs::path(s)));
            };
            return underAnchor(base) || underAnchor(projectDir) || underAnchor(sceneDir);
        }
        const fs::path p(s);
        if (p.is_absolute()) {
            return names(p);
        }
        return (!base.empty() && names(base / p)) || (!projectDir.empty() && names(projectDir / p)) ||
               (!sceneDir.empty() && names(sceneDir / p));
    };
    if (names(engine.audioPath()) || names(engine.environmentPath())) {
        return true;
    }
    // ADR-2158: the analysis stems are session state no snapshot restores, so a stem still in the list keeps its
    // file (deleting it would leave the project naming a missing file).
    for (const app::Engine::StemState& stem : engine.stems()) {
        if (names(stem.source.file)) {
            return true;
        }
    }
    // The document as restored: the parameter domain, the composition and the sequence.
    std::vector<std::string> strings;
    collectStrings(ai::SnapshotStore::captureDocument(engine), strings);
    for (const std::string& s : strings) {
        if (matches(s, sceneDir)) {
            return true;
        }
    }
    // What is saved on disk: a save inside the transaction cannot be un-written.
    for (const fs::path& onDisk : {engine.projectPath(), engine.compositionPath()}) {
        if (onDisk.empty()) {
            continue;
        }
        const fs::path dir = fs::absolute(onDisk, ec).parent_path();
        std::vector<std::string> saved;
        collectStrings(readJsonFile(onDisk), saved);
        for (const std::string& s : saved) {
            if (matches(s, dir)) {
                return true;
            }
        }
    }
    return false;
}

// ---- explicit transactions ---------------------------------------------------------------------------------

// ADR-2163: a job a transaction started says what became of the state it rendered.
void Session::markTransactionJobs(const std::vector<std::string>& jobs, const char* state) {
    for (const std::string& id : jobs) {
        jobs_->update(id, [&](JobRecord& r) {
            if (r.provenance.contains("transaction") && r.provenance["transaction"].is_object()) {
                r.provenance["transaction"]["state"] = state;
            }
        });
    }
}

json Session::transactionJson(const OpenTransaction& t) const {
    return json{{"id", t.id},
                {"label", t.label},
                {"state", "open"},
                {"partial", t.partial},
                {"calls", t.calls},
                {"callLog", t.callLog},
                {"irreversible", t.irreversible},
                {"createdFiles", t.files.createdFiles()},
                {"rollbackPoint", t.rollbackPoint.empty() ? json(nullptr) : json(t.rollbackPoint)},
                {"backedBy", std::string(sink_->kind())},
                {"scope", t.valuesScope ? "values" : "document"}};
}

// ADR-2405: for each target the transaction's `affected` names, the actors whose calls named it (in `changes`, `files` or
// as a job), or ["unattributed"]. A route is matched by its target parameter; a node by its name appearing in a change
// target ("nodes/<name>..." or "scene/nodes/<name>..." or the bare name). `unnamedCalls` lists the mutating calls that
// named nothing at all: the candidates for a target left "unattributed".
json Session::attribution(const json& affected, const json& callLog) {
    const auto actorsFor = [&](const auto& matches) {
        std::vector<std::string> roles;
        for (const json& call : callLog) {
            if (matches(call)) {
                const std::string role = call.at("actor").value("role", std::string{});
                if (std::find(roles.begin(), roles.end(), role) == roles.end()) {
                    roles.push_back(role);
                }
            }
        }
        return roles.empty() ? json::array({"unattributed"}) : json(roles);
    };
    const auto named = [](const json& call, const std::function<bool(const std::string&)>& test) {
        for (const json& c : call.at("changes")) {
            const std::string target = c.value("target", std::string{});
            if (target == "*" || test(target)) { // "*": a call that replaced the whole scene (world.generate)
                return true;
            }
        }
        return false;
    };
    const auto nodeMention = [](const std::string& target, const std::string& node) {
        return target == node || target.find("nodes/" + node) != std::string::npos ||
               target.find("/" + node + "/") != std::string::npos || target.starts_with(node + "/") ||
               target.find("[" + node + "]") != std::string::npos;
    };
    json out{{"parameters", json::object()}, {"routes", json::array()}, {"nodes", json::object()},
             {"files", json::object()},      {"jobs", json::object()},   {"unnamedCalls", json::array()}};
    const json& params = affected.at("parameters");
    for (const char* kind : {"changed", "added", "removed"}) {
        for (const json& p : params.at(kind)) {
            const std::string path = p.get<std::string>();
            out["parameters"][path] = actorsFor([&](const json& call) {
                // A parameter of a node the call created or deleted is named by "nodes/<node>".
                const std::size_t first = path.starts_with("nodes/") ? 6 : 0;
                const std::string node = path.substr(first, path.find('/', first) - first);
                return named(call, [&](const std::string& t) { return t == path || t == "nodes/" + node; });
            });
        }
    }
    const json& routes = affected.at("routes");
    for (const char* kind : {"changed", "added", "removed"}) {
        for (const json& r : routes.at(kind)) {
            const std::string target = r.value("target", std::string{});
            out["routes"].push_back(json{{"route", r}, {"actors", actorsFor([&](const json& call) {
                                                           return named(call, [&](const std::string& t) {
                                                               return t == target;
                                                           });
                                                       })}});
        }
    }
    const json& nodes = affected.at("nodes");
    for (const char* kind : {"changed", "added", "removed"}) {
        for (const json& n : nodes.at(kind)) {
            const std::string name = n.get<std::string>();
            out["nodes"][name] = actorsFor([&](const json& call) {
                return named(call, [&](const std::string& t) { return nodeMention(t, name); });
            });
        }
    }
    const json& files = affected.at("files");
    for (const char* kind : {"created", "replaced", "overwritten", "deleted"}) {
        for (const json& f : files.at(kind)) {
            const std::string path = f.is_string() ? f.get<std::string>() : f.dump();
            out["files"][path] = actorsFor([&](const json& call) {
                for (const json& cf : call.value("files", json::array())) {
                    if (cf == f) {
                        return true;
                    }
                }
                return false;
            });
        }
    }
    for (const json& j : affected.at("jobs")) {
        out["jobs"][j.get<std::string>()] = actorsFor([&](const json& call) { return call.value("job", std::string{}) == j.get<std::string>(); });
    }
    for (const json& call : callLog) {
        if (call.at("changes").empty() && call.at("files").empty() && !call.contains("job")) {
            out["unnamedCalls"].push_back(json{{"seq", call.at("seq")}, {"tool", call.at("tool")}, {"actor", call.at("actor")}});
        }
    }
    return out;
}

ai::ToolResult Session::beginTransaction(const std::string& label, const std::string& scope,
                                         const std::vector<std::string>& valuePaths) {
    if (explicit_) {
        return ai::ToolResult::failure(ai::ToolErrorCode::FailedPrecondition,
                                       fmt::format("transaction '{}' is already open", explicit_->id),
                                       "a session has one explicit transaction at a time: commit or roll it back first",
                                       json{{"field", "transaction"}});
    }
    if (!sink_->available()) {
        return ai::ToolResult::failure(ai::ToolErrorCode::Unavailable, "this session has no way to roll back",
                                       "the host installed no transaction sink");
    }
    if (scope != "document" && scope != "values") {
        return ai::ToolResult::failure(ai::ToolErrorCode::InvalidArguments,
                                       fmt::format("unknown scope '{}'", scope), "scope is \"document\" or \"values\"",
                                       json{{"field", "scope"}});
    }
    const bool values = scope == "values";
    if (values) {
        if (valuePaths.empty()) {
            return ai::ToolResult::failure(ai::ToolErrorCode::InvalidArguments,
                                           "a values transaction names the parameters it holds",
                                           "pass parameters: [the parameter paths]", json{{"field", "parameters"}});
        }
        for (const std::string& path : valuePaths) {
            if (host_->engine().params().find(path) == nullptr) {
                return ai::ToolResult::failure(ai::ToolErrorCode::NotFound,
                                               fmt::format("no parameter '{}'", path),
                                               "call parameter.search to find the canonical path",
                                               json{{"field", "parameters"}});
            }
        }
    } else if (!valuePaths.empty()) {
        return ai::ToolResult::failure(ai::ToolErrorCode::InvalidArguments,
                                       "parameters belong to scope \"values\"", "drop parameters, or set scope",
                                       json{{"field", "parameters"}});
    }
    OpenTransaction t;
    t.id = fmt::format("txn-{}", nextTransaction_++);
    t.label = label.empty() ? t.id : label;
    if (values) {
        // ADR-2409 (E40): no whole-document capture, here or in the sink: O(named parameters).
        t.valuesScope = true;
        t.valuePaths = valuePaths;
        std::sort(t.valuePaths.begin(), t.valuePaths.end());
        t.valuePaths.erase(std::unique(t.valuePaths.begin(), t.valuePaths.end()), t.valuePaths.end());
        t.valuesBefore = baseValues(host_->engine(), t.valuePaths);
        t.txn = std::make_unique<ai::Transaction>(*sink_, t.label, t.valuePaths);
    } else {
        // Measured before the sink opens, so the change list is taken against the same instant the rollback
        // point is (the Orchestrator's order since ADR-094).
        t.before = ai::SnapshotStore::captureDocument(host_->engine());
        t.txn = std::make_unique<ai::Transaction>(*sink_, t.label);
    }
    t.rollbackPoint = sink_->rollbackPoint();
    t.files = CompensationLog(transactionKey(t.id));
    const app::ProjectRevisions& revisions = host_->engine().revisions();
    t.revisionsProject = revisions.project;
    t.revisionsScene = revisions.scene;
    t.revisionsSavedAt = revisions.savedAt;
    t.approvedChanges = host_->engine().approvedChanges();
    explicit_ = std::move(t);
    if (keepsPlayingApart_) {
        host_->engine().setAgentTransaction(true);
    }
    return ai::ToolResult::ok(transactionJson(*explicit_), fmt::format("opened {}", explicit_->id));
}

ai::ToolResult Session::commitTransaction(const std::string& id) {
    if (!explicit_ || explicit_->id != id) {
        return ai::ToolResult::failure(ai::ToolErrorCode::FailedPrecondition,
                                       fmt::format("there is no open transaction '{}'", id),
                                       "transaction.status reports the open one", json{{"field", "id"}});
    }
    OpenTransaction& t = *explicit_;
    // ADR-2174: what the transaction changed, per resource, and the files and jobs it made. ADR-2409: a values
    // transaction compares only its parameters.
    json affected = t.valuesScope ? valuesAffected(t.valuesBefore, baseValues(host_->engine(), t.valuePaths))
                                  : ai::SnapshotStore::affected(t.before, ai::SnapshotStore::captureDocument(host_->engine()));
    affected["files"] = json{{"created", t.files.createdFiles()},
                             {"replaced", t.files.replacedFiles()},
                             {"overwritten", t.files.unrestorable()},
                             {"deleted", json::array()}};
    affected["jobs"] = t.jobs;
    affected["attribution"] = attribution(affected, t.callLog);
    const std::size_t changedCount = affected["parameters"]["changed"].size() + affected["parameters"]["added"].size() +
                                     affected["parameters"]["removed"].size();
    json out = transactionJson(t);
    app::Engine& engine = host_->engine();
    const app::ProjectRevisions revisionsBefore = engine.revisions();
    t.txn->commit();
    // ADR-2154: once for the whole transaction, unless the commit itself recorded it (Studio's sink
    // pushes the transaction onto the edit history, which bumps).
    if (t.pendingBump && engine.revisions() == revisionsBefore) {
        engine.bumpProjectRevision(t.pendingScene ? app::RevisionScope::Scene : app::RevisionScope::Project);
    }
    if (engine.revisions().savedAt != t.revisionsSavedAt && engine.revisions().dirty()) {
        // A save ran inside the request, so the file holds what the request had done by then. The commit's own history
        // entry (the whole request as one undo) bumped the revision after it; when nothing came after the save the
        // document is the saved one, and the project is clean (ADR-3157).
        static_cast<void>(engine.compareWithSaved(app::UnrecordedChange::Report));
    }
    out["revisions"] = revisionsJson(engine.revisions());
    out["state"] = "committed";
    out["affected"] = std::move(affected);
    markTransactionJobs(t.jobs, "committed");
    out["editState"] = sink_->committedEditState();
    sink_->noteAffected(out["affected"]); // ADR-2406: the history entry this made shows it on hover
    // What a later undo of this transaction will not reach: the calls it accepted as irreversible, and any
    // file it overwrote without keeping a copy.
    out["notRestorable"] = json{{"tools", t.irreversible}, {"files", t.files.unrestorable()}};
    t.files.commit();
    FileClaims::instance().committed(transactionKey(t.id));
    explicit_.reset();
    if (keepsPlayingApart_) {
        host_->engine().setAgentTransaction(false);
    }
    const json& domains = out["affected"]["domains"];
    std::string touched;
    for (const json& d : domains) {
        touched += (touched.empty() ? "" : ", ") + d.get<std::string>();
    }
    return ai::ToolResult::ok(std::move(out), fmt::format("committed {}: {} parameter value(s) changed{}", id,
                                                          changedCount,
                                                          touched.empty() ? std::string{} : " (" + touched + ")"));
}

ai::ToolResult Session::rollbackTransaction(const std::string& id) {
    if (!explicit_ || explicit_->id != id) {
        return ai::ToolResult::failure(ai::ToolErrorCode::FailedPrecondition,
                                       fmt::format("there is no open transaction '{}'", id),
                                       "transaction.status reports the open one", json{{"field", "id"}});
    }
    OpenTransaction& t = *explicit_;
    json out = transactionJson(t);
    // ADR-2174: what the rollback changes back -- the state now against the state restored.
    const json undone = t.valuesScope ? json() : ai::SnapshotStore::captureDocument(host_->engine());
    const auto valuesUndone = t.valuesScope ? baseValues(host_->engine(), t.valuePaths)
                                            : std::map<std::string, std::vector<float>>{};
    // The document first, so the file check reads the project as it is restored.
    t.txn->rollback();
    // ADR-2154: the counters as they were at begin, so the project is exactly as clean or dirty as it was.
    // Unless a save ran inside (accepted as irreversible): the disk then holds the document from the middle
    // of the transaction, not the one restored, so it is dirty.
    app::Engine& engine = host_->engine();
    const bool savedInside = engine.revisions().savedAt != t.revisionsSavedAt;
    engine.restoreProjectRevisions(app::ProjectRevisions{t.revisionsProject, t.revisionsScene, t.revisionsSavedAt});
    // ADR-3371: nor does a rollback take back what the person approved meanwhile, which is then still to be saved.
    if (savedInside || engine.approvedChanges() != t.approvedChanges) {
        engine.bumpProjectRevision();
    }
    const CompensationLog::Outcome files = t.files.rollback([this](const fs::path& p) { return referencedOutside(p); });
    FileClaims::instance().rolledBack(transactionKey(t.id));
    out["state"] = "rolled-back";
    out["revisions"] = revisionsJson(engine.revisions());
    json affected = t.valuesScope ? valuesAffected(valuesUndone, baseValues(engine, t.valuePaths))
                                  : ai::SnapshotStore::affected(undone, ai::SnapshotStore::captureDocument(engine));
    affected["files"] = json{{"created", json::array()},
                             {"replaced", files.restored},
                             {"overwritten", json::array()},
                             {"deleted", files.deleted}};
    affected["jobs"] = t.jobs;
    affected["attribution"] = attribution(affected, t.callLog);
    out["affected"] = std::move(affected);
    markTransactionJobs(t.jobs, "rolled-back");
    out["files"] = files.toJson();
    out["notRestored"] = json{{"tools", t.irreversible}, {"files", files.kept}};
    explicit_.reset();
    if (keepsPlayingApart_) {
        host_->engine().setAgentTransaction(false);
    }
    // The summary is built before `out` is moved (the unsequenced read capability.list once shipped).
    const std::string summary = fmt::format("rolled back {}{}", id, out.value("partial", false) ? " (partial)" : "");
    return ai::ToolResult::ok(std::move(out), summary);
}

ai::ToolResult Session::transactionStatus(const std::string& id) const {
    if (!explicit_) {
        if (!id.empty()) {
            return ai::ToolResult::failure(ai::ToolErrorCode::NotFound, fmt::format("no open transaction '{}'", id),
                                           "it was committed or rolled back; transaction.begin opens a new one",
                                           json{{"field", "id"}});
        }
        return ai::ToolResult::ok(json{{"state", "none"}}, "no transaction open");
    }
    if (!id.empty() && explicit_->id != id) {
        return ai::ToolResult::failure(ai::ToolErrorCode::NotFound, fmt::format("no open transaction '{}'", id),
                                       fmt::format("the open one is '{}'", explicit_->id), json{{"field", "id"}});
    }
    return ai::ToolResult::ok(transactionJson(*explicit_), fmt::format("{} open", explicit_->id));
}

namespace {
std::string rehearsalState(app::Engine& engine, const JobTable& jobs); // below, with the fingerprint
}

ai::ToolResult Session::persistentChanges(const json& args) {
    json changes = json::array();
    if (explicit_ && !explicit_->valuesScope) {
        changes = ai::persistentChanges(
            ai::SnapshotStore::affected(explicit_->before, ai::SnapshotStore::captureDocument(host_->engine())));
    }
    json out = ai::compactChanges(changes, args);
    // ADR-3360: a live project's keys are not done until they have been played. A warning, not a refusal: a rehearsal
    // cannot run during a show.
    const std::string rehearsal = rehearsalState(host_->engine(), jobs());
    if (!rehearsal.empty()) {
        out["liveRehearsal"] = rehearsal;
    }
    const std::size_t count = changes.size();
    const std::size_t shown = out.at("changes").size();
    std::string summary = count == 0 ? std::string("this request has changed nothing that stays in the project")
                                     : fmt::format("{} change(s) that stay in the project", count);
    if (shown < out.at("matches").get<std::size_t>()) {
        summary += fmt::format(" ({} listed, {} more: page with offset, or filter by kind or target)", shown,
                               out.at("matches").get<std::size_t>() - shown);
    }
    if (!rehearsal.empty()) {
        summary += "; " + rehearsal;
    }
    return ai::ToolResult::ok(std::move(out), summary);
}

std::string liveFingerprint(app::Engine& engine) {
    json all{{"midi", engine.control().map().toJson()}, {"routes", json::array()}};
    for (const params::ModRoute& route : engine.modulator().routes()) {
        all["routes"].push_back(params::routeToJson(route));
    }
    return documentHash(all);
}

namespace {

std::string rehearsalState(app::Engine& engine, const JobTable& jobs) {
    // Every mapping that plays, as the live path resolves them: the scene's, the person's and this machine's.
    const auto mappings = control::resolveMidiMappings(engine.control().activeMap(), engine.midiSceneKey());
    const bool keys = std::any_of(mappings.begin(), mappings.end(), [](const control::ResolvedMapping& r) {
        return r.state == control::MidiMappingState::Active && (r.binding->kind == control::MidiBindKind::Note ||
                                                              r.binding->kind == control::MidiBindKind::NoteEvent);
    });
    if (!keys || !engine.projectIsLive()) {
        return {};
    }
    const std::string now = liveFingerprint(engine);
    const std::vector<JobRecord> all = jobs.list();
    for (auto it = all.rbegin(); it != all.rend(); ++it) {
        if (it->tool != "rehearsal.run" || it->state != JobState::Succeeded ||
            it->provenance.value("liveFingerprint", std::string{}) != now || !it->result.is_object()) {
            continue;
        }
        const json report = it->result.value("rehearsal", json::object());
        if (!report.contains("keys")) {
            continue; // a phrase presses only some of the keys
        }
        const auto dead = report.at("keys").at("dead").value("count", 0);
        const auto weak = report.at("keys").at("weak").value("count", 0);
        if (dead == 0 && weak == 0) {
            return {};
        }
        return fmt::format("the last rehearsal found {} dead and {} weak key(s): fix them, or say so", dead, weak);
    }
    return "the live keys and routes have not been rehearsed as they are now: run rehearsal.run with sweep: true";
}

} // namespace

// ---- discovery -----------------------------------------------------------------------------------------------

std::string documentHash(const json& document) { return "sha256:" + sha256Hex(document.dump()); }

json Session::recordJobInTransaction(const std::string& jobId) {
    if (!explicit_) {
        return nullptr;
    }
    explicit_->jobs.push_back(jobId);
    return json{{"id", explicit_->id}, {"label", explicit_->label}, {"state", "open"}};
}

json revisionsJson(const app::ProjectRevisions& r) {
    return json{{"project", r.project}, {"scene", r.scene}, {"savedAt", r.savedAt}, {"dirty", r.dirty()}};
}

json Session::timePolicyJson() {
    app::Engine& engine = host_->engine();
    json offered = json::array();
    for (const app::TimePolicy p : host_->offeredTimePolicies()) {
        offered.push_back(app::timePolicyName(p));
    }
    return json{{"policy", app::timePolicyName(engine.timePolicy())},
                {"effective", app::timePolicyName(engine.effectiveTimePolicy())},
                {"offered", std::move(offered)},
                {"renderTime", engine.lastRenderTime()}};
}

ai::ToolResult Session::setTimePolicy(const std::string& name) {
    const auto policy = app::parseTimePolicy(name);
    if (!policy) {
        return ai::ToolResult::failure(ai::ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a time policy", name),
                                       "one of running, stopped-frozen, stopped-ambient, stepped, offline",
                                       json{{"field", "policy"}});
    }
    const std::vector<app::TimePolicy> offered = host_->offeredTimePolicies();
    if (std::find(offered.begin(), offered.end(), *policy) == offered.end()) {
        std::string list;
        for (const app::TimePolicy p : offered) {
            list += (list.empty() ? "" : ", ") + std::string(app::timePolicyName(p));
        }
        return ai::ToolResult::failure(ai::ToolErrorCode::FailedPrecondition,
                                       fmt::format("this host does not offer the '{}' time policy", name),
                                       fmt::format("choose one it offers: {}", list),
                                       json{{"field", "policy"}, {"offered", timePolicyJson().at("offered")}});
    }
    if (auto r = host_->engine().setTimePolicy(*policy); !r) {
        return ai::ToolResult::failure(ai::ToolErrorCode::FailedPrecondition, r.error().message,
                                       "choose a policy this host offers", json{{"field", "policy"}});
    }
    return ai::ToolResult::ok(timePolicyJson(), fmt::format("time policy {}", name));
}

ToolAvailability Session::availability(std::string_view name) {
    ToolAvailability out;
    const ai::Tool* tool = registry_.find(name);
    if (tool == nullptr) {
        out.unavailableReason = "not in this build's catalogue";
        out.deniedReason = out.unavailableReason;
        return out;
    }
    out.supported = true;
    ai::ToolContext ctx(host_->engine());
    prepareContext(ctx, pathsNow());
    out.unavailableReason = unavailability(*tool, ctx);
    if (out.unavailableReason.empty()) {
        if (auto live = livePolicyRefusal(*tool)) {
            out.unavailableReason = live->message;
        }
    }
    out.available = out.unavailableReason.empty();
    if (auto denied = permissionDenial(*tool)) {
        out.deniedReason = denied->message;
    }
    out.permitted = out.deniedReason.empty();
    return out;
}

json Session::info(const json& toolNames) {
    app::Engine& engine = host_->engine();
    const PathPolicy paths = pathsNow();
    json permissionsJson = paths.permissionsJson();
    const fs::path folder = paths.projectFolder();
    json project{{"state", engine.projectPath().empty() ? "none" : "open"},
                 {"file", engine.projectPath().empty() ? json(nullptr) : json(engine.projectPath().string())},
                 {"folder", folder.empty() ? json(nullptr) : json(folder.string())},
                 {"writable", paths.projectWritable()},
                 {"hasComposition", engine.composition() != nullptr}};
    project.update(assetRootReport(engine, paths)); // ADR-2208: the asset root and what is broken under it
    std::size_t available = 0;
    std::size_t permitted = 0;
    json unavailable = json::array();
    json denied = json::array();
    for (const ai::Tool* tool : registry_.all()) {
        const ToolAvailability a = availability(tool->definition.name);
        if (a.available) {
            ++available;
        } else {
            unavailable.push_back(json{{"name", tool->definition.name}, {"reason", a.unavailableReason}});
        }
        if (a.permitted) {
            ++permitted;
        } else {
            denied.push_back(json{{"name", tool->definition.name}, {"reason", a.deniedReason}});
        }
    }
    json out{{"session", id_},
             {"state", state() == SessionState::Ready ? "ready" : "closing"},
             {"uid", uid_},
             {"client", client().toJson()},
             {"policy", hostPolicyName(policy_)},
             {"showRunning", policy_ == HostPolicy::Live && host_->showRunning()},
             {"show", showInfoJson(*host_)},
             {"assistant", host_->assistantInfo()},
             {"permissions", std::move(permissionsJson)},
             {"version", version().toJson()},
             {"project", std::move(project)},
             {"revisions", revisionsJson(engine.revisions())},
             {"timePolicy", timePolicyJson()},
             {"transaction", explicit_ ? transactionJson(*explicit_) : json(nullptr)},
             {"transactionSink", std::string(sink_->kind())},
             {"rollbackPoints", snapshots_.size()},
             {"tools", json{{"supported", registry_.size()},
                            {"available", available},
                            {"permitted", permitted},
                            {"unavailable", std::move(unavailable)},
                            {"notPermitted", std::move(denied)}}}};
    if (toolNames.is_array()) {
        json detail = json::array();
        for (const json& n : toolNames) {
            if (n.is_string()) {
                detail.push_back(availability(n.get<std::string>()).toJson(n.get<std::string>()));
            }
        }
        out["toolDetail"] = std::move(detail);
    }
    return out;
}

} // namespace avgen::api
