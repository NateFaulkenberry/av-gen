#include "ai/tool_runner.hpp"
#include "ai/approval_tools.hpp"

#include "ai/director_tools.hpp"
#include "ai/web_tools.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "core/log.hpp"
#include "directing/compiler.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <set>

namespace avgen::ai {
using nlohmann::json;

namespace {

// The application an art tool runs, as the person knows it ("Blender").
std::string appTitleOf(std::string_view tool) {
    const ArtToolSpec* spec = findArtTool(tool);
    return spec == nullptr ? std::string("the art application") : artAppTitle(spec->app);
}

json envelopeOf(const ToolResult& r) {
    api::CallResult c;
    c.success = r.success;
    c.result = r.success ? r.value : json::object();
    c.summary = r.summary;
    c.error = r.error;
    return c.toWire();
}

json refusal(ToolErrorCode code, std::string message, std::string recovery = {}) {
    return api::CallResult::refused(ToolError{code, std::move(message), std::move(recovery), nullptr}).toWire();
}

// A short subject for a call, for the thread's activity row: the first of the usual "which thing" arguments, then its
// value when it is a scalar ("fog.color -> [1, 0.6, 0.3]"). Cut at 72 bytes on a character boundary.
std::string callTarget(const std::string& tool, const json& arguments) {
    if (isWebTool(tool)) {
        return readingAddress(arguments); // whole: it is where something could be sent out
    }
    if (!arguments.is_object()) {
        return {};
    }
    const auto scalar = [](const json& v) -> std::string {
        if (v.is_string()) {
            return v.get<std::string>();
        }
        if (v.is_number() || v.is_boolean() || v.is_array()) {
            return v.dump();
        }
        return {};
    };
    std::string what;
    for (const char* key : {"path", "name", "id", "node", "target", "preset", "query", "key", "kind"}) {
        if (const auto it = arguments.find(key); it != arguments.end()) {
            what = scalar(*it);
            if (!what.empty()) {
                break;
            }
        }
    }
    if (const auto it = arguments.find("value"); it != arguments.end()) {
        const std::string v = scalar(*it);
        if (!v.empty()) {
            what += (what.empty() ? "" : " -> ") + v;
        }
    }
    constexpr std::size_t kMax = 72;
    if (what.size() > kMax) {
        std::size_t cut = kMax;
        while (cut > 0 && (static_cast<unsigned char>(what[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        what = what.substr(0, cut) + "...";
    }
    return what;
}

} // namespace

ToolRunner::ToolRunner(api::Session& session) : session_(&session) {
    worker_ = std::thread([this] { work(false); });
    artWorker_ = std::thread([this] { work(true); });
}

ToolRunner::~ToolRunner() {
    std::deque<Pending> left;
    std::shared_ptr<ArtLane> lane;
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        left.swap(queue_);
        for (Pending& p : artQueue_) {
            left.push_back(std::move(p));
        }
        artQueue_.clear();
        lane = artLane_;
    }
    changed_.notify_all();
    if (lane) {
        lane->cancelRunning(); // a Blender run must not hold the shutdown
    }
    for (Pending& p : left) {
        p.reply(refusal(ToolErrorCode::Cancelled, "the assistant is shutting down"));
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (artWorker_.joinable()) {
        artWorker_.join();
    }
}

api::AttachCallHook ToolRunner::hook() {
    return [this](const api::AttachCall& call, api::AttachReply reply) {
        // U-4: a write that arrives while the task is Held is refused at once, not queued behind the call that waits
        // for the person. Reads still queue and run in order. ADR-2419: so is any Blender run while a show holds it.
        const ArtToolSpec* art = findArtTool(call.tool);
        if (art != nullptr && art->launchesApp) {
            std::optional<json> refused;
            {
                const std::lock_guard lock(mutex_);
                if (!stopping_ && task_ != nullptr && showHeld_) {
                    refused_.push_back(call.tool);
                    refreshHoldLocked();
                    refused = holdRefusalLocked(call.tool).toWire();
                }
            }
            if (refused) {
                reply(std::move(*refused));
                return;
            }
        }
        if (const Tool* t = session_->tools().find(call.tool); t != nullptr && !t->definition.annotations.readOnly) {
            std::optional<json> refused;
            {
                const std::lock_guard lock(mutex_);
                if (!stopping_ && task_ != nullptr && (showHeld_ || decision_)) {
                    refused_.push_back(call.tool);
                    refreshHoldLocked();
                    refused = holdRefusalLocked(call.tool).toWire();
                }
            }
            if (refused) {
                reply(std::move(*refused));
                return;
            }
        }
        {
            const std::lock_guard lock(mutex_);
            if (!stopping_) {
                (art != nullptr ? artQueue_ : queue_).push_back(Pending{call, std::move(reply)});
                changed_.notify_all();
                return;
            }
        }
        reply(refusal(ToolErrorCode::Cancelled, "the assistant is shutting down"));
    };
}

void ToolRunner::setDelegations(std::shared_ptr<DelegationLedger> ledger) {
    const std::lock_guard lock(mutex_);
    ledger_ = std::move(ledger);
}

void ToolRunner::setArtLane(std::shared_ptr<ArtLane> lane) {
    const std::lock_guard lock(mutex_);
    artLane_ = std::move(lane);
}

namespace {

// ADR-2521: the iteration's transaction opens on its first write of either kind. A session write (an import: a file
// copied into the project and the manifest rewritten) joins it as a project write does, so the change list names its
// files and their agent, and the iteration's undo takes them away. A render job writes nothing a transaction restores
// (the session's own rule, ADR-2159) and opens nothing.
bool opensTransaction(const ToolDefinition& tool) {
    const ToolAnnotations& a = tool.annotations;
    if (a.readOnly) {
        return false;
    }
    if (a.mutatesProject) {
        return true;
    }
    // ADR-3371: nor does a crop of a picture, or an approval (no undo takes one back).
    const bool renderJob = a.effectiveExecutionClass() == ExecutionClass::Job && (tool.domain() == "render" || tool.domain() == "picture");
    return a.mutatesSession && !renderJob && tool.domain() != "transaction" && !isApprovalTool(tool.name);
}

// ADR-2413: the per-role totals the outcome carries. `attribution` is the engine's (`affected.attribution`): for each
// target, the roles whose calls named it. Tokens, calls and time are the ledger's (the stream and the runner).
json byAgentOf(const DelegationLedger& ledger, const json& affected, double orchestratorSeconds) {
    std::map<std::string, AgentTotals> totals = ledger.totals();
    totals[kOrchestratorRole]; // always present
    std::map<std::string, std::set<std::string>> targets;
    std::map<std::string, std::set<std::string>> jobs;
    const json attribution = affected.is_object() ? affected.value("attribution", json::object()) : json::object();
    const auto collect = [&](const json& actorsOf, const std::string& prefix, std::map<std::string, std::set<std::string>>& into) {
        if (!actorsOf.is_object()) {
            return;
        }
        for (const auto& [name, actors] : actorsOf.items()) {
            for (const json& a : actors) {
                into[a.get<std::string>()].insert(prefix + name);
            }
        }
    };
    collect(attribution.value("parameters", json::object()), "parameter:", targets);
    collect(attribution.value("nodes", json::object()), "node:", targets);
    collect(attribution.value("files", json::object()), "file:", targets);
    collect(attribution.value("jobs", json::object()), "job:", jobs);
    int route = 0;
    for (const json& r : attribution.value("routes", json::array())) {
        for (const json& a : r.value("actors", json::array())) {
            targets[a.get<std::string>()].insert("route:" + std::to_string(route));
        }
        ++route;
    }
    json out = json::object();
    for (auto& [role, t] : totals) {
        if (role == kOrchestratorRole) {
            t.seconds = orchestratorSeconds;
        }
        out[role] = json{{"toolCalls", t.toolCalls},
                         {"changedTargets", targets[role].size()},
                         {"jobs", jobs[role].size()},
                         {"tokens", tokensJson(t)},
                         {"seconds", t.seconds}};
    }
    return out;
}

} // namespace

void ToolRunner::begin(std::shared_ptr<AgentTask> task) {
    const std::lock_guard lock(mutex_);
    task_ = std::move(task);
    held_ = false;
    admitted_ = true;
    closing_ = false;
    cutOff_.clear();
    showHeld_ = false;
    showEnded_ = false;
    showReasons_.clear();
    refused_.clear();
    decision_.reset();
    answer_.reset();
    heldTotal_ = 0.0;
    heldClock_.reset();
    transaction_.clear();
    snapshotId_.clear();
    changes_.clear();
    toolCalls_ = 0;
    turn_.store(0, std::memory_order_relaxed);
    began_ = std::chrono::steady_clock::now();
}

void ToolRunner::expectInit() {
    const std::lock_guard lock(mutex_);
    admitted_ = false;
}

void ToolRunner::admit() {
    {
        const std::lock_guard lock(mutex_);
        admitted_ = true;
    }
    changed_.notify_all();
}

void ToolRunner::hold(std::string why) {
    const std::lock_guard lock(mutex_);
    heldWhy_ = why.empty() ? std::string("the Claude account reached its usage limit") : std::move(why);
    held_ = true;
}

void ToolRunner::release() {
    const std::lock_guard lock(mutex_);
    held_ = false;
}

std::vector<std::string> ToolRunner::takeCutOff() {
    const std::lock_guard lock(mutex_);
    std::vector<std::string> out;
    out.swap(cutOff_);
    return out;
}

bool ToolRunner::idleLocked() const { return queue_.empty() && !running_ && artQueue_.empty() && !artRunning_; }

bool ToolRunner::idle() const {
    const std::lock_guard lock(mutex_);
    return idleLocked();
}

bool ToolRunner::waitIdle(std::chrono::milliseconds timeout) const {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, timeout, [&] { return idleLocked(); });
}

bool ToolRunner::transactionOpen() const {
    const std::lock_guard lock(mutex_);
    return !transaction_.empty();
}

int ToolRunner::toolCalls() const {
    const std::lock_guard lock(mutex_);
    return toolCalls_;
}

void ToolRunner::work(bool art) {
    std::deque<Pending>& queue = art ? artQueue_ : queue_;
    bool& running = art ? artRunning_ : running_;
    for (;;) {
        Pending pending;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [&] {
                return stopping_ || (!queue.empty() && (admitted_ || closing_ || task_ == nullptr));
            });
            if (stopping_) {
                return;
            }
            pending = std::move(queue.front());
            queue.pop_front();
            running = true;
            if (art) {
                artTool_ = pending.call.tool;
                artCut_.store(false);
            }
        }
        runOne(pending, art);
        {
            const std::lock_guard lock(mutex_);
            running = false;
            if (art) {
                artTool_.clear();
            }
        }
        changed_.notify_all();
    }
}

namespace {

// What a tool says about Settings names Claude's page; Gemini's person has the same settings on Gemini's.
json geminiSettings(json value) {
    if (value.is_structured()) {
        for (json& v : value) {
            v = geminiSettings(std::move(v));
        }
    } else if (value.is_string()) {
        constexpr std::string_view kFrom = "Settings > Claude";
        std::string text = value.get<std::string>();
        bool changed = false;
        for (std::size_t at = 0; (at = text.find(kFrom, at)) != std::string::npos; changed = true) {
            text.replace(at, kFrom.size(), "Settings > Gemini");
        }
        if (changed) {
            value = std::move(text);
        }
    }
    return value;
}

} // namespace

void ToolRunner::runOne(Pending& pending, bool art) {
    const api::AttachCall& call = pending.call;
    // ADR-2413: which delegation this call belongs to, from the stream (never from the connection or the arguments); empty
    // for the orchestrator and whenever the stream cannot vouch for the id.
    std::shared_ptr<DelegationLedger> ledger;
    {
        const std::lock_guard lock(mutex_);
        ledger = ledger_;
    }
    const std::string delegation = ledger ? ledger->resolve(call.role, call.toolUseId) : std::string{};
    if (ledger) {
        ledger->noteCall(call.role, delegation);
    }
    std::shared_ptr<AgentTask> task;
    std::string refusedWhy;
    std::string heldWhy;
    {
        const std::lock_guard lock(mutex_);
        task = task_;
    }
    // ADR-2419: an art tool that launches an application is checked before the launch; every other write is checked by the engine's
    // live policy (ADR-2418), whose refusal holds the request in invoke().
    const ArtToolSpec* artSpec = findArtTool(call.tool);
    const bool launchesApp = artSpec != nullptr && artSpec->launchesApp;
    if (task != nullptr && launchesApp && !task->finished()) {
        checkShowNow(*task);
    }
    bool holdRefused = false;
    {
        std::unique_lock lock(mutex_);
        task = task_;
        if (const Tool* t = session_->tools().find(call.tool);
            task != nullptr && t != nullptr &&
            ((!t->definition.annotations.readOnly && (showHeld_ || decision_)) || (launchesApp && showHeld_))) {
            refused_.push_back(call.tool);
            refreshHoldLocked();
            holdRefused = true;
        }
        if (holdRefused) {
            refusedWhy = "hold";
        } else if (task == nullptr || task->finished() || closing_) {
            refusedWhy = "none";
        } else if (task->cancel().cancelled()) {
            refusedWhy = "cancelled";
        } else if (held_) {
            cutOff_.push_back(call.tool);
            heldWhy = heldWhy_;
            refusedWhy = "held";
        }
    }
    if (refusedWhy == "none") {
        pending.reply(refusal(ToolErrorCode::FailedPrecondition, "no request is running in AV Gen Studio",
                              "wait for the person's next request"));
        return;
    }
    if (refusedWhy == "cancelled") {
        pending.reply(refusal(ToolErrorCode::Cancelled, "the person stopped this request", "stop"));
        return;
    }
    if (refusedWhy == "hold") {
        pending.reply(holdRefusal(call.tool).toWire());
        return;
    }
    if (refusedWhy == "held") {
        pending.reply(refusal(ToolErrorCode::Busy, "the request is paused: " + heldWhy,
                              "stop; the request resumes when the person continues it"));
        return;
    }
    const Tool* definition = session_->tools().find(call.tool);
    if (definition != nullptr && opensTransaction(definition->definition)) {
        openTransaction(*task);
    }
    if (task->state() != TaskState::Held) {
        task->setState(TaskState::ExecutingTools);
    }
    const bool dryRun = call.arguments.is_object() && call.arguments.contains("dryRun") &&
                        call.arguments.at("dryRun").is_boolean() && call.arguments.at("dryRun").get<bool>();
    {
        Activity a;
        a.kind = ActivityKind::ToolStarted;
        a.title = call.tool;
        a.detail = isWebTool(call.tool) ? readingWords(call.arguments) : definition != nullptr ? definition->definition.title : "unknown tool";
        a.iteration = turn_.load(std::memory_order_relaxed);
        a.agent = call.role;
        a.delegation = delegation;
        a.target = callTarget(call.tool, call.arguments);
        a.mutates = definition != nullptr && definition->definition.annotations.mutatesProject;
        a.dryRun = dryRun;
        task->append(std::move(a));
    }
    const auto began = std::chrono::steady_clock::now();
    bool success = false;
    std::string summary;
    json envelope = invoke(call, delegation, *task, success, summary);
    if (task->assistant() == AssistantKind::Gemini) {
        envelope = geminiSettings(std::move(envelope));
    }
    const double durationMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    {
        const std::lock_guard lock(mutex_);
        ++toolCalls_;
    }
    task->countToolCall();
    {
        Activity a;
        a.kind = success ? ActivityKind::ToolCompleted : ActivityKind::ToolFailed;
        a.title = call.tool;
        a.detail = summary;
        a.durationMs = durationMs;
        a.success = success;
        a.iteration = turn_.load(std::memory_order_relaxed);
        a.agent = call.role;
        a.delegation = delegation;
        a.target = callTarget(call.tool, call.arguments);
        a.mutates = definition != nullptr && definition->definition.annotations.mutatesProject;
        a.dryRun = dryRun;
        task->append(std::move(a));
    }
    bool otherLaneRunning = false;
    {
        const std::lock_guard lock(mutex_);
        otherLaneRunning = art ? running_ : artRunning_;
    }
    if (!task->finished() && task->state() == TaskState::ExecutingTools && !otherLaneRunning) {
        task->setState(TaskState::WaitingForModel);
    }
    pending.reply(std::move(envelope));
}

void ToolRunner::openTransaction(AgentTask& task) {
    if (!transaction_.empty()) {
        return;
    }
    api::CallOptions options;
    options.cancel = task.cancel();
    const api::CallResult begun = session_->call("transaction.begin", json{{"label", task.prompt()}}, options);
    if (!begun.success) {
        // Cancelled, or the session has no way to roll back: the iteration runs without one, as it always has.
        if (begun.error && begun.error->code != ToolErrorCode::Cancelled) {
            log::warn("ai: {} runs without a transaction: {}", task.id(), begun.summary);
        }
        return;
    }
    const std::string id = begun.result.at("id").get<std::string>();
    std::string point;
    if (const auto p = begun.result.find("rollbackPoint"); p != begun.result.end() && p->is_string()) {
        point = p->get<std::string>();
    }
    {
        const std::lock_guard lock(mutex_);
        transaction_ = id;
        snapshotId_ = point;
    }
    Activity a;
    a.kind = ActivityKind::TransactionOpened;
    a.title = "Rollback point taken";
    a.detail = begun.result.value("backedBy", std::string{});
    task.append(std::move(a));
}

json ToolRunner::invoke(const api::AttachCall& call, const std::string& delegation, AgentTask& task, bool& success,
                        std::string& summary) {
    const auto finish = [&](ToolResult r) {
        success = r.success;
        summary = r.success ? r.summary : (r.error ? r.error->message : r.summary);
        return envelopeOf(r);
    };
    // The iteration owns its transaction (ADR-2153). A model that tried to open, close or abandon it would take the
    // iteration's rollback away from it. The endpoint never offers these; refused here too.
    if (isArtTool(call.tool)) {
        return invokeArt(call, delegation, task, success, summary);
    }
    if (call.tool.rfind("transaction.", 0) == 0) {
        return finish(ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                          fmt::format("'{}' is not available to the assistant: its request already runs "
                                                      "in one transaction",
                                                      call.tool),
                                          "make the changes; the request commits or rolls them back as one"));
    }
    std::string transaction;
    {
        const std::lock_guard lock(mutex_);
        transaction = transaction_;
    }
    api::CallOptions options;
    options.cancel = task.cancel();
    if (!transaction.empty()) {
        options.transaction = transaction;
    }
    options.irreversible = api::Irreversible::Accept;
    // ADR-2405: the role comes from the connection's ticket (never from anything the model wrote); the session honours it
    // because this is its StudioAgent client. The delegation instance is the runner's join of the call's `claudecode/toolUseId`
    // with the stream (ADR-2413), vouched for by the ledger or empty.
    if (!call.role.empty()) {
        options.actor = api::Actor{call.role, delegation};
    }
    options.onProgress = [&task, &call, &delegation](float fraction, const std::string& note) {
        Activity a;
        a.kind = ActivityKind::ToolProgress;
        a.title = call.tool;
        a.detail = note;
        a.progress = fraction;
        a.agent = call.role;
        a.delegation = delegation;
        task.append(std::move(a));
    };
    api::CallArtifacts artifacts;
    artifacts.observation = task.observation();
    // Q5: the arguments go as the model wrote them. A lifecycle tool's refusal to discard unsaved work is the
    // engine's default and stays (and the endpoint does not offer the lifecycle tools at all).
    const api::CallResult called = callGated(call, task, options, &artifacts);
    if (!called.success && called.error && called.error->code == ToolErrorCode::Cancelled) {
        return finish(ToolResult::failure(ToolErrorCode::Cancelled,
                                          fmt::format("'{}' did not run: the request was cancelled or the application "
                                                      "did not service it in time",
                                                      call.tool)));
    }
    {
        const std::lock_guard lock(mutex_);
        for (const ChangeRecord& record : called.changes) {
            changes_.note(record.target, record.detail, record.clamped);
        }
    }
    if (artifacts.proposal) {
        task.setProposal(*artifacts.proposal);
    }
    const auto cancelled = [&] { return task.cancel().cancelled() || call.cancel.cancelled(); };
    const std::shared_ptr<RecordingHandle>& deferred = artifacts.deferredProposal;
    const std::shared_ptr<DeferredResult>& answer = artifacts.deferredResult;
    if (answer) {
        // ADR-767: the tool started work that answers (a watch). Waited for here, off the main thread.
        std::string last;
        while (!answer->done()) {
            if (cancelled()) {
                answer->cancel();
            }
            if (const std::string phase = answer->phase(); phase != last) {
                last = phase;
                Activity a;
                a.kind = ActivityKind::ToolProgress;
                a.title = call.tool;
                a.detail = phase;
                a.agent = call.role;
        a.delegation = delegation;
                task.append(std::move(a));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
        auto value = answer->take();
        if (!value) {
            return finish(ToolResult::failure(ToolErrorCode::Internal, value.error().message));
        }
        // ADR-931: what the answer means for the project (an evaluation is kept), on the main thread.
        (void)session_->onHost([&](app::Engine& engine) { answer->settle(engine, *value); });
        if (value->contains("observation")) {
            task.setObservation((*value)["observation"]);
        }
        if (value->contains("summary") && (*value)["summary"].is_string()) {
            return finish(ToolResult::ok(*value, (*value)["summary"].get<std::string>()));
        }
        const std::size_t count = value->contains("observation") ? (*value)["observation"]["events"].size() : 0;
        return finish(ToolResult::ok(*value, fmt::format("{} event(s) observed", count)));
    }
    if (deferred) {
        // ADR-765: the tool started a recording. Waited for HERE, on the runner's worker, so the main thread keeps
        // pumping frames; its phases are the tool's progress.
        std::string last;
        while (!deferred->done()) {
            if (cancelled()) {
                deferred->cancel();
            }
            if (const std::string phase = deferred->phase(); phase != last) {
                last = phase;
                Activity a;
                a.kind = ActivityKind::ToolProgress;
                a.title = call.tool;
                a.detail = phase;
                a.agent = call.role;
        a.delegation = delegation;
                task.append(std::move(a));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
        auto plan = deferred->take();
        if (!plan) {
            return finish(ToolResult::failure(ToolErrorCode::Internal, "recording failed: " + plan.error().message));
        }
        std::optional<Result<ToolContext::Proposal>> proposed;
        (void)session_->onHost([&](app::Engine& engine) { proposed = proposalFor(engine, *plan); });
        if (!proposed || !*proposed) {
            return finish(ToolResult::failure(ToolErrorCode::Internal,
                                              proposed ? "the recording cannot be proposed: " + proposed->error().message
                                                       : std::string("the recording could not be proposed")));
        }
        task.setProposal(**proposed);
        json out{{"recorded", true}, {"planId", (*proposed)->planId}, {"tier", plan->toJson()["tier"]},
                 {"diff", (*proposed)->diff}};
        return finish(ToolResult::ok(out, fmt::format("recorded '{}'; proposed for approval", (*proposed)->planId)));
    }
    // What a waited-for job says it made for the person to see joins the agent's own files, as an art tool's does (ADR-3298).
    if (called.success && call.tool == "job.wait" && called.result.is_object()) {
        if (const auto made = called.result.find("result"); made != called.result.end() && made->is_object() && made->contains("produced")) {
            const std::lock_guard lock(mutex_);
            if (ledger_) {
                ledger_->noteProduced(delegation, (*made)["produced"]);
            }
        }
    }
    success = called.success;
    summary = called.success ? called.summary : (called.error ? called.error->message : called.summary);
    // ADR-2418 (F-12): the engine's live policy (ADR-2412) is the one show check. Its refusal of this call says a show is
    // running now, so the request is held from here, and the call is listed among the writes the person's card names.
    if (!called.success && called.error && called.error->code == ToolErrorCode::Busy &&
        called.error->details.is_object() && called.error->details.value("field", std::string{}) == "policy") {
        checkShowNow(task);
        const std::lock_guard lock(mutex_);
        if (showHeld_) {
            refused_.push_back(call.tool);
            refreshHoldLocked();
        }
    }
    return called.toWire();
}

// ADR-2419: one art tool on the art lane. Not `Session::call`: the lane runs blender-mcp in its sandbox, and the engine's
// own record of the iteration is the `asset.import` that brings a produced file in.
json ToolRunner::invokeArt(const api::AttachCall& call, const std::string& delegation, AgentTask& task, bool& success,
                           std::string& summary) {
    std::shared_ptr<ArtLane> lane;
    std::shared_ptr<DelegationLedger> ledger;
    {
        const std::lock_guard lock(mutex_);
        lane = artLane_;
        ledger = ledger_;
    }
    if (!lane) {
        const api::CallResult off = api::CallResult::refused(
            ToolError{ToolErrorCode::Unavailable, "there is no art lane in this session", "", nullptr});
        success = false;
        summary = off.error->message;
        return off.toWire();
    }
    const auto cancelled = [&] { return task.cancel().cancelled() || call.cancel.cancelled() || artCut_.load(); };
    // ADR-3122: the delegation owns the application's session (Houdini keeps its scene between its calls).
    api::CallResult r = lane->call(call.tool, call.arguments, cancelled, task.id() + "/" + delegation);
    json produced = r.success ? r.result.value("produced", json::array())
                              : (r.error && r.error->details.is_object() ? r.error->details.value("produced", json::array())
                                                                         : json::array());
    if (ledger) {
        ledger->noteProduced(delegation, produced);
    }
    if (artCut_.load() && !r.success) {
        // Cut off by the show: listed with the writes the show refused, and answered as the hold.
        {
            const std::lock_guard lock(mutex_);
            refused_.push_back(call.tool);
            refreshHoldLocked();
        }
        Activity a;
        a.kind = ActivityKind::Note;
        a.title = "Cut off by the show";
        const std::string appTitle = appTitleOf(call.tool);
        a.detail = fmt::format("'{}' was stopped when the show started: {} does not run during a show", call.tool, appTitle);
        a.success = false;
        a.agent = call.role;
        a.delegation = delegation;
        task.append(std::move(a));
        api::CallResult held = holdRefusal(call.tool);
        if (held.error) {
            held.error->message = fmt::format("'{}' was cut off: a show started, and {} does not run during one",
                                              call.tool, appTitle);
            held.error->details["cutOff"] = true;
            held.error->details["produced"] = produced;
        }
        success = false;
        summary = held.error ? held.error->message : held.summary;
        return held.toWire();
    }
    success = r.success;
    summary = r.success ? r.summary : (r.error ? r.error->message : r.summary);
    return r.toWire();
}

// ---- U-4: holds and decisions (ADR-2391) ---------------------------------------------------------------------------

bool ToolRunner::holdable(TaskState state) {
    return state == TaskState::Preparing || state == TaskState::WaitingForModel || state == TaskState::ExecutingTools ||
           state == TaskState::Held;
}

double ToolRunner::heldSecondsLocked() const {
    double total = heldTotal_;
    if (heldClock_) {
        total += std::chrono::duration<double>(std::chrono::steady_clock::now() - *heldClock_).count();
    }
    return total;
}

double ToolRunner::heldSeconds() const {
    const std::lock_guard lock(mutex_);
    return heldSecondsLocked();
}

// Under `mutex_`. Derives the task's hold (and its state) from the runner's flags.
void ToolRunner::refreshHoldLocked() {
    if (task_ == nullptr) {
        return;
    }
    AgentTask& task = *task_;
    const bool held = showHeld_ || decision_.has_value();
    if (held && !heldClock_) {
        heldClock_ = std::chrono::steady_clock::now();
        holdSince_ = task.elapsedSeconds();
    } else if (!held && heldClock_) {
        heldTotal_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - *heldClock_).count();
        heldClock_.reset();
    }
    if (held && holdable(task.state())) {
        TaskHold h;
        h.reason = decision_ ? TaskHold::Reason::Decision : TaskHold::Reason::Show;
        h.decision = decision_;
        h.showReasons = showHeld_ ? showReasons_ : std::vector<std::string>{};
        h.showEnded = showHeld_ && showEnded_;
        h.refused = refused_;
        h.since = holdSince_;
        task.setHold(std::move(h));
        if (task.state() != TaskState::Held) {
            task.setState(TaskState::Held);
        }
    } else if (!held && task.state() == TaskState::Held) {
        task.setHold(std::nullopt);
        task.setState(running_ || artRunning_ ? TaskState::ExecutingTools : TaskState::WaitingForModel);
    } else if (!held) {
        task.setHold(std::nullopt);
    }
}

void ToolRunner::refreshHold() {
    const std::lock_guard lock(mutex_);
    refreshHoldLocked();
}

api::CallResult ToolRunner::holdRefusal(const std::string& tool) {
    const std::lock_guard lock(mutex_);
    return holdRefusalLocked(tool);
}

api::CallResult ToolRunner::holdRefusalLocked(const std::string& tool) const {
    json details{{"field", "hold"}};
    std::string message;
    std::string recovery;
    {
        if (decision_) {
            details["reason"] = "decision";
            details["decision"] = decision_->id;
            message = fmt::format("'{}' did not run: the request is held while the person answers a question ({})", tool,
                                  decision_->prompt);
            recovery = "make no changes; wait, or end your turn and say what you were about to do";
        } else {
            std::string reasons;
            for (const std::string& r : showReasons_) {
                reasons += (reasons.empty() ? "" : ", ") + r;
            }
            details["reason"] = "show";
            details["reasons"] = showReasons_;
            details["showEnded"] = showEnded_;
            message = showEnded_ ? fmt::format("'{}' did not run: the show has ended but the person has not resumed this "
                                               "request",
                                               tool)
                                 : fmt::format("'{}' did not run: a show is running ({}), so changes are held", tool, reasons);
            recovery = "make no more changes; end your turn and say what you were about to do. The request continues "
                       "when the person resumes it";
        }
    }
    return api::CallResult::refused(ToolError{ToolErrorCode::Busy, std::move(message), std::move(recovery), std::move(details)});
}

void ToolRunner::noteShow(const api::ShowState& show) {
    const std::lock_guard lock(mutex_);
    if (task_ == nullptr || task_->finished() || closing_) {
        return;
    }
    if (show.active) {
        if (!holdable(task_->state())) {
            return; // Paused or waiting for approval: held at the first write after it resumes
        }
        std::vector<std::string> names;
        for (const api::ShowReason r : show.reasons) {
            names.emplace_back(api::showReasonName(r));
        }
        const bool began = !showHeld_;
        showHeld_ = true;
        showEnded_ = false;
        showReasons_ = names;
        refreshHoldLocked();
        if (began) {
            Activity a;
            a.kind = ActivityKind::Hold;
            a.title = "Held: a show is running";
            a.detail = show.reasonsText();
            a.success = true;
            a.data = json{{"reason", "show"}, {"show", names}};
            task_->append(std::move(a));
        }
        // ADR-2419: Blender at full CPU on the show machine is the stall the show rules exist to prevent. A run going
        // now is cut off: its process group is killed (the lane's cancel takes no lock the runner holds or waits on).
        if (const ArtToolSpec* spec = findArtTool(artTool_);
            artRunning_ && spec != nullptr && spec->launchesApp && !artCut_.load()) {
            artCut_.store(true);
            if (artLane_) {
                (void)artLane_->cancelRunning();
            }
        }
    } else if (showHeld_ && !showEnded_) {
        showEnded_ = true;
        refreshHoldLocked();
        Activity a;
        a.kind = ActivityKind::Hold;
        a.title = "The show ended";
        a.detail = "the request stays held until the person resumes it";
        a.data = json{{"reason", "show"}, {"ended", true}};
        task_->append(std::move(a));
    }
}

void ToolRunner::checkShowNow(AgentTask& task) {
    api::ShowState show;
    bool read = false;
    if (session_->onHost([&](app::Engine&) { show = session_->host().showState(); read = true; }, task.cancel(),
                         std::chrono::milliseconds{5'000}) &&
        read) {
        noteShow(show);
    }
}

bool ToolRunner::taskBound() const {
    const std::lock_guard lock(mutex_);
    return task_ != nullptr && !task_->finished() && !closing_;
}

bool ToolRunner::resumeFromShow(bool stillRunning) {
    const std::lock_guard lock(mutex_);
    if (!showHeld_ || stillRunning) {
        return false;
    }
    showHeld_ = false;
    showEnded_ = false;
    showReasons_.clear();
    refused_.clear();
    refreshHoldLocked();
    return true;
}

bool ToolRunner::showHeldWithRefusals() const {
    const std::lock_guard lock(mutex_);
    return showHeld_ && !refused_.empty();
}

bool ToolRunner::showHeld() const {
    const std::lock_guard lock(mutex_);
    return showHeld_;
}

std::vector<std::string> ToolRunner::takeRefused() {
    const std::lock_guard lock(mutex_);
    std::vector<std::string> out;
    out.swap(refused_);
    return out;
}

std::optional<Decision> ToolRunner::pendingDecision() const {
    const std::lock_guard lock(mutex_);
    return decision_;
}

void ToolRunner::setDecisionSink(std::function<void(const DecisionRecord&)> sink) {
    const std::lock_guard lock(mutex_);
    decisionSink_ = std::move(sink);
}

bool ToolRunner::answerDecision(const std::string& id, const std::string& option, std::string* why) {
    {
        const std::lock_guard lock(mutex_);
        if (!decision_ || decision_->id != id || answer_) {
            if (why != nullptr) {
                *why = "there is no open decision with that id";
            }
            return false;
        }
        if (!decision_->offers(option)) {
            if (why != nullptr) {
                *why = fmt::format("the decision does not offer '{}'", option);
            }
            return false;
        }
        answer_ = option;
        answerBy_ = "person";
    }
    changed_.notify_all();
    return true;
}

// Raises `decision` on the task and waits, with no timeout, for the person. Runs on the runner's worker.
ToolRunner::Answer ToolRunner::awaitDecision(AgentTask& task, Decision& decision) {
    Answer out;
    {
        const std::lock_guard lock(mutex_);
        decision.id = fmt::format("{}/d{}", task.id(), ++decisionCounter_);
        decision_ = decision;
        answer_.reset();
        out.raisedAt = task.elapsedSeconds();
        Activity a;
        a.kind = ActivityKind::Decision;
        a.title = "Decision needed";
        a.detail = decision.prompt;
        a.data = json{{"raised", true}, {"decision", decision.toJson()}};
        task.append(std::move(a));
        refreshHoldLocked();
    }
    {
        std::unique_lock lock(mutex_);
        while (!answer_ && !stopping_ && !closing_ && !task.cancel().cancelled()) {
            changed_.wait_for(lock, std::chrono::milliseconds{50});
        }
        if (answer_) {
            out.option = *answer_;
            out.by = answerBy_;
        } else {
            out.option = task.cancel().cancelled() ? "stopped" : "cancelled";
            out.by = "stop";
        }
        decision_.reset();
        answer_.reset();
        refreshHoldLocked();
    }
    out.answeredAt = task.elapsedSeconds();
    return out;
}

void ToolRunner::closeDecision(AgentTask& task, const Decision& decision, const Answer& answer, bool applied,
                               std::string note) {
    DecisionRecord rec;
    rec.decision = decision;
    rec.task = task.id();
    rec.answer = answer.option;
    rec.answeredBy = answer.by;
    rec.applied = applied;
    rec.note = std::move(note);
    rec.raisedAt = answer.raisedAt;
    rec.answeredAt = answer.answeredAt;
    Activity a;
    a.kind = ActivityKind::Decision;
    a.title = "Decision answered";
    a.detail = fmt::format("{}: {}", decision.prompt, answer.option);
    a.success = applied;
    a.data = json{{"raised", false}, {"record", rec.toJson()}};
    task.append(std::move(a));
    task.recordDecision(rec);
    std::function<void(const DecisionRecord&)> sink;
    {
        const std::lock_guard lock(mutex_);
        sink = decisionSink_;
    }
    if (sink) {
        sink(rec);
    }
}

namespace {

// A destructive tool the transaction cannot undo, outside the project lifecycle (whose refusals are decisions of their
// own): asked before it runs.
bool needsConfirmation(const Tool& tool) {
    const ToolAnnotations& a = tool.definition.annotations;
    return a.destructive && (!a.undoable || !a.confirmation.empty()) && !a.readOnly && tool.definition.domain() != "project";
}

Decision confirmation(const api::AttachCall& call, const Tool& tool) {
    Decision d;
    d.kind = DecisionKind::YesNo;
    d.tool = call.tool;
    d.agent = call.role;
    d.prompt = fmt::format("Allow the assistant to run '{}'? {}", tool.definition.title,
                           tool.definition.annotations.confirmation.empty()
                               ? std::string("It cannot be undone with the rest of the request.")
                               : tool.definition.annotations.confirmation);
    d.options = {{"yes", "Yes, do it", true}, {"no", "No", false}};
    d.defaultOption = "no";
    d.subject = json{{"tool", call.tool}, {"arguments", call.arguments}};
    return d;
}

// The refusal an engine tool answers with when the unsaved work, or the file that exists, is the person's to settle.
std::optional<Decision> decisionFor(const api::AttachCall& call, const json& args, const ToolError& error) {
    const json& details = error.details;
    Decision d;
    d.tool = call.tool;
    d.agent = call.role;
    if (error.code == ToolErrorCode::FailedPrecondition && details.is_object() && details.value("dirty", false) &&
        args.value("ifDirty", std::string("refuse")) != "discard") {
        d.kind = DecisionKind::SaveDiscardCancel;
        std::string file;
        if (details.contains("file") && details["file"].is_string()) {
            file = std::filesystem::path(details["file"].get<std::string>()).filename().string();
        }
        d.prompt = fmt::format("The open project{} has unsaved changes, and the assistant wants to run '{}', which would "
                               "replace it. What should happen to them?",
                               file.empty() ? std::string{} : fmt::format(" '{}'", file), call.tool);
        d.options = {{"save", "Save, then continue", false},
                     {"discard", "Discard the changes and continue", true},
                     {"cancel", "Cancel", false}};
        d.defaultOption = "cancel";
        d.subject = json{{"tool", call.tool}, {"arguments", args}, {"file", details.value("file", json(nullptr))},
                         {"revisions", details.value("revisions", json(nullptr))}};
        return d;
    }
    if (error.code == ToolErrorCode::Conflict && details.is_object() && details.value("field", std::string{}) == "ifExists" &&
        args.value("ifExists", std::string("refuse")) == "refuse") {
        d.kind = DecisionKind::YesNo;
        const bool version = call.tool == "asset.import";
        d.prompt = fmt::format("{}. {}", error.message,
                               version ? "Import it as a new version beside the old one?" : "Replace it?");
        d.options = {{"yes", version ? "Yes, import it beside the old one" : "Yes, replace it", !version}, {"no", "No", false}};
        d.defaultOption = "no";
        d.subject = json{{"tool", call.tool}, {"arguments", args}, {"path", details.value("path", json(nullptr))}};
        return d;
    }
    return std::nullopt;
}

} // namespace

// The call, with the person's say where the engine's answer is theirs to give (U-4; the Q5 refusals become decisions).
api::CallResult ToolRunner::callGated(const api::AttachCall& call, AgentTask& task, api::CallOptions& options,
                                      api::CallArtifacts* artifacts) {
    const Tool* tool = session_->tools().find(call.tool);
    json args = call.arguments;
    const auto declined = [&](const Decision& d, const Answer& a) {
        json details{{"field", "decision"}, {"decision", d.id}, {"answer", a.option}};
        return api::CallResult::refused(
            ToolError{ToolErrorCode::PermissionDenied,
                      a.by == "person" ? fmt::format("the person chose '{}': '{}' did not run", a.option, call.tool)
                                       : fmt::format("'{}' did not run: the request was stopped while it waited for the "
                                                     "person",
                                                     call.tool),
                      "do not retry it; carry on without it, or tell the person what you could not do",
                      std::move(details)});
    };
    const auto showStops = [&](const Decision& d, const Answer& a) -> std::optional<api::CallResult> {
        checkShowNow(task);
        if (!showHeld()) {
            return std::nullopt;
        }
        closeDecision(task, d, a, false, "not applied: a show is running");
        {
            const std::lock_guard lock(mutex_);
            refused_.push_back(call.tool);
            refreshHoldLocked();
        }
        return holdRefusal(call.tool);
    };

    if (tool != nullptr && needsConfirmation(*tool)) {
        Decision recorded = confirmation(call, *tool);
        // Held from here: the answer is the person's, and the call has not run.
        const Answer answer = awaitDecision(task, recorded);
        if (answer.option != "yes") {
            closeDecision(task, recorded, answer, false, "declined");
            return declined(recorded, answer);
        }
        if (auto stop = showStops(recorded, answer)) {
            return *stop;
        }
        closeDecision(task, recorded, answer, true, {});
    }

    api::CallResult called = session_->call(call.tool, args, options, artifacts);
    // A call can need two answers in a row (a project that exists, then a project with unsaved work): each is asked.
    for (int round = 0; round < 3 && !called.success && called.error; ++round) {
        const std::optional<Decision> asked = decisionFor(call, args, *called.error);
        if (!asked) {
            break;
        }
        Decision recorded = *asked;
        const Answer answer = awaitDecision(task, recorded);
        if (answer.option == "cancel" || answer.option == "no" || answer.option == "stopped" ||
            answer.option == "cancelled") {
            closeDecision(task, recorded, answer, false, "declined");
            return declined(recorded, answer);
        }
        if (auto stop = showStops(recorded, answer)) {
            return *stop;
        }
        if (answer.option == "save") {
            const api::CallResult saved = session_->call("project.save", json::object(), options);
            if (!saved.success) {
                closeDecision(task, recorded, answer, false,
                              "the save failed: " + (saved.error ? saved.error->message : saved.summary));
                return saved;
            }
            args.erase("ifDirty");
        } else if (answer.option == "discard") {
            args["ifDirty"] = "discard";
        } else if (answer.option == "yes") {
            args["ifExists"] = call.tool == "asset.import" ? "version" : "overwrite";
        }
        closeDecision(task, recorded, answer, true, {});
        called = session_->call(call.tool, args, options, artifacts);
    }
    return called;
}

void ToolRunner::close(bool commit, TaskOutcome& outcome, const std::string& why) {
    std::shared_ptr<AgentTask> task;
    {
        const std::lock_guard lock(mutex_);
        task = task_;
        closing_ = true; // a call still queued is refused, not run
    }
    changed_.notify_all();
    if (!waitIdle(std::chrono::seconds{10}) && task != nullptr) {
        // A call that will not end: cancel it, so the transaction is closed by this thread alone.
        task->requestCancel();
        (void)waitIdle(std::chrono::seconds{35});
    }
    std::string transaction;
    std::shared_ptr<DelegationLedger> ledger;
    double orchestratorSeconds = 0.0;
    {
        const std::lock_guard lock(mutex_);
        ledger = ledger_;
        orchestratorSeconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - began_).count() - heldSecondsLocked();
        transaction = transaction_;
        transaction_.clear();
        outcome.toolCalls = toolCalls_;
        outcome.snapshotId = snapshotId_;
        showHeld_ = false;
        showEnded_ = false;
        showReasons_.clear();
        refused_.clear();
        decision_.reset();
        answer_.reset();
        if (heldClock_) {
            heldTotal_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - *heldClock_).count();
            heldClock_.reset();
        }
        task_.reset();
        held_ = false;
    }
    // ADR-3122: the request is over, so no application keeps its session (Houdini's scene, its licence seat).
    if (std::shared_ptr<ArtLane> lane = [&] {
            const std::lock_guard lock(mutex_);
            return artLane_;
        }()) {
        lane->endSessions();
    }
    if (task != nullptr) {
        task->setHold(std::nullopt);
    }
    // ADR-2413: the delegations and per-role totals, whatever happens to the transaction below (a rollback has no
    // attribution of its own to read, so its roles carry calls, tokens and time only).
    const auto delegationsOut = [&] {
        if (ledger) {
            outcome.byAgent = byAgentOf(*ledger, outcome.affected, orchestratorSeconds);
            outcome.delegations = json::array();
            for (const Delegation& d : ledger->delegations()) {
                outcome.delegations.push_back(d.toJson());
            }
        }
    };
    if (transaction.empty()) {
        delegationsOut();
        return;
    }
    // On the host thread through the session, with a FRESH cancel token: a cancelled iteration is exactly the one
    // whose rollback must still run.
    const api::CallResult closed =
        session_->call(commit ? "transaction.commit" : "transaction.rollback", json{{"id", transaction}});
    if (!closed.success) {
        log::warn("ai: could not {} the iteration's transaction: {}", commit ? "commit" : "roll back", closed.summary);
        delegationsOut();
        return;
    }
    if (!commit) {
        delegationsOut();
        outcome.rolledBack = true;
        if (task != nullptr) {
            Activity a;
            a.kind = ActivityKind::TransactionRolledBack;
            a.title = "Rolled back";
            a.detail = why;
            a.success = false;
            task->append(std::move(a));
        }
        return;
    }
    const json& committed = closed.result;
    if (committed.is_object()) {
        // ADR-2174: every parameter path the iteration moved, added or removed.
        if (const auto a = committed.find("affected"); a != committed.end() && a->is_object()) {
            // U-8: the whole block (nodes, routes, files and job ids too), not only the parameter paths.
            outcome.affected = *a;
            if (a->contains("parameters")) {
                for (const char* kind : {"changed", "added", "removed"}) {
                    for (const auto& path : (*a)["parameters"].value(kind, json::array())) {
                        outcome.changedTargets.push_back(path.get<std::string>());
                    }
                }
                std::sort(outcome.changedTargets.begin(), outcome.changedTargets.end());
            }
        }
        outcome.editState = committed.value("editState", std::uint64_t{0});
    }
    delegationsOut();
    if (task != nullptr) {
        Activity a;
        a.kind = ActivityKind::TransactionCommitted;
        a.title = "Committed";
        a.detail = fmt::format("{} parameter value(s) changed across {} tool call(s)", outcome.changedTargets.size(),
                               outcome.toolCalls);
        task->append(std::move(a));
    }
}

bool ToolRunner::approve(AgentTask& task) {
    if (task.state() != TaskState::AwaitingApproval) {
        return false;
    }
    const std::optional<ToolContext::Proposal> proposal = task.proposal();
    TaskOutcome outcome = task.outcome();
    task.setState(TaskState::Committing);
    // One transaction: the history sink makes the install one undo, labelled with the request; the snapshot
    // underneath makes a failed commit leave nothing behind. The session's own, opened and closed here on the host
    // thread (the calls run inline).
    std::string transaction;
    if (const api::CallResult begun = session_->call("transaction.begin", json{{"label", task.prompt()}}); begun.success) {
        transaction = begun.result.at("id").get<std::string>();
    }
    std::optional<Result<CommitReport>> committed;
    if (!session_->onHost([&](app::Engine& engine) {
            committed = proposal ? commitProposal(engine, *proposal)
                                 : Result<CommitReport>(std::unexpected(Error{"there is no proposal to approve"}));
        })) {
        committed = Result<CommitReport>(std::unexpected(Error{"the application did not service the approval"}));
    }
    Activity a;
    a.kind = *committed ? ActivityKind::TransactionCommitted : ActivityKind::TransactionRolledBack;
    if (!*committed) {
        if (!transaction.empty()) {
            (void)session_->call("transaction.rollback", json{{"id", transaction}});
            outcome.rolledBack = true;
        }
        outcome.success = false;
        outcome.error = committed->error().message;
        a.title = "Not applied";
        a.detail = outcome.error;
        a.success = false;
        task.append(std::move(a));
        task.finish(std::move(outcome));
        return true;
    }
    if (!transaction.empty()) {
        const api::CallResult closed = session_->call("transaction.commit", json{{"id", transaction}});
        if (closed.success) {
            outcome.editState = closed.result.value("editState", std::uint64_t{0});
        }
    }
    outcome.success = true;
    outcome.error.clear();
    a.title = "Applied";
    a.detail = fmt::format("plan '{}' revision {}: {} piece(s) of content, verified", (*committed)->planId,
                           (*committed)->revision, (*committed)->produced);
    task.append(std::move(a));
    task.finish(std::move(outcome));
    return true;
}

bool ToolRunner::reject(AgentTask& task, std::string reason) {
    if (task.state() != TaskState::AwaitingApproval) {
        return false;
    }
    TaskOutcome outcome = task.outcome();
    outcome.success = false;
    outcome.rejected = true;
    outcome.error = std::move(reason);
    Activity a;
    a.kind = ActivityKind::TaskFinished;
    a.title = "Rejected";
    a.detail = "nothing was changed";
    task.append(std::move(a));
    task.finish(std::move(outcome));
    return true;
}

} // namespace avgen::ai
