#include "ui/session/session_client.hpp"

#include "ui/session/gesture_transaction.hpp"

#include <algorithm>

namespace avgen::ui::session {

struct CallState {
    ToolId tool;
    nlohmann::json args;
    CallSpec spec;
    RouteTaken route = RouteTaken::Inline;
    bool done = false;
    api::CallResult result;
    std::string shareKey; // non-empty while this read may be shared
    bool look = false;     // ADR-3356: runs on the looks runner
    std::string lookKey;
    std::uint64_t lookId = 0;
    ai::CancelToken lookCancel;
    std::vector<std::function<void(const api::CallResult&)>> onDone;
};

namespace {

// The session-class tools that cost what a parameter write costs: transactions and the time policy. Everything else
// in that class opens, saves, imports or exports files, and goes to the runner.
constexpr std::string_view kCheapSessionTools[] = {"transaction.begin",    "transaction.commit",
                                                   "transaction.rollback", "transaction.status",
                                                   "transport.get_policy", "transport.set_policy"};

const ToolId kUnknownTool{.name = "", .domain = ""};

double msBetween(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

} // namespace

bool immediateTool(const ToolId& tool) {
    if (tool.expensive) {
        return false;
    }
    if (tool.execClass == ExecClass::Read || tool.execClass == ExecClass::Instant) {
        return true;
    }
    return tool.execClass == ExecClass::Session &&
           std::find(std::begin(kCheapSessionTools), std::end(kCheapSessionTools), tool.name) !=
               std::end(kCheapSessionTools);
}

bool isLookCall(const ToolId& tool, const nlohmann::json& args) {
    if (tool.name == "render.coverage") {
        return true;
    }
    return tool.name == "render.probe" && args.is_object() && (args.contains("time") || args.contains("frame"));
}

// ---- CallHandle ----

bool CallHandle::pending() const { return state_ != nullptr && !state_->done; }
bool CallHandle::done() const { return state_ != nullptr && state_->done; }
const api::CallResult& CallHandle::result() const {
    static const api::CallResult kNone = api::CallResult::refused(
        ai::ToolError{ai::ToolErrorCode::FailedPrecondition, "no call", "make the call first", nullptr});
    return state_ != nullptr ? state_->result : kNone;
}
const ToolId& CallHandle::tool() const { return state_ != nullptr ? state_->tool : kUnknownTool; }
RouteTaken CallHandle::route() const { return state_ != nullptr ? state_->route : RouteTaken::Refused; }

// ---- SessionClient ----

SessionClient::SessionClient(api::Session& session, Options options)
    : session_(&session), options_(std::move(options)) {
    current_.frame = 1;
    runner_ = std::thread([this] { runnerLoop(false); });
    looker_ = std::thread([this] { runnerLoop(true); });
}

SessionClient::~SessionClient() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        stopToken_.cancel(); // a call still waiting in the host queue is withdrawn and never runs
        for (auto& [key, entry] : lookTokens_) {
            entry.second.cancel(); // a look stops at its next step
        }
    }
    wake_.notify_all();
    if (runner_.joinable()) {
        runner_.join();
    }
    if (looker_.joinable()) {
        looker_.join();
    }
    for (GestureTransaction* g : gestures_) {
        g->clientGone();
    }
}

bool SessionClient::heavy(const ToolId& tool) const {
    return std::find(options_.heavyReads.begin(), options_.heavyReads.end(), tool.name) != options_.heavyReads.end();
}

bool SessionClient::budgetLeft() const { return current_.inlineMs < options_.inlineBudgetMs; }

bool SessionClient::wouldRunInline(const ToolId& tool) const {
    return immediateTool(tool) && !heavy(tool) && carry_.empty() && budgetLeft();
}

std::size_t SessionClient::inFlight() const { return outstanding_; }

void SessionClient::count(const ToolId& tool) { ++current_.callsPerTool[std::string(tool.name)]; }

void SessionClient::deliver(const std::shared_ptr<CallState>& s, api::CallResult result) {
    s->result = std::move(result);
    s->done = true;
    if (!s->shareKey.empty()) {
        sharedReads_.erase(s->shareKey);
        s->shareKey.clear();
    }
    if (!s->tool.readOnly && s->result.success) {
        lastMutation_ = options_.now();
    }
    // Moved out first: a callback may make another call, which may share or erase entries.
    auto callbacks = std::move(s->onDone);
    s->onDone.clear();
    for (auto& fn : callbacks) {
        if (fn) {
            fn(s->result);
        }
    }
}

void SessionClient::runInline(const std::shared_ptr<CallState>& s) {
    api::CallOptions opts;
    opts.transaction = s->spec.transaction;
    opts.irreversible = s->spec.irreversible;
    const auto start = options_.now();
    api::CallResult r = session_->call(s->tool.name, s->args, opts);
    current_.inlineMs += msBetween(start, options_.now());
    ++current_.inlineCalls;
    deliver(s, std::move(r));
}

CallHandle SessionClient::call(const ToolId& tool, nlohmann::json args, CallSpec spec) {
    count(tool);
    auto s = std::make_shared<CallState>();
    s->tool = tool;
    s->args = std::move(args);
    if (spec.onDone) {
        s->onDone.push_back(spec.onDone);
    }
    s->spec = std::move(spec);

    // The UI never waits on a job: progress comes from the job table, and a wait would stall the frame.
    if (tool.name == "job.wait") {
        s->route = RouteTaken::Refused;
        deliver(s, api::CallResult::refused(ai::ToolError{
                       ai::ToolErrorCode::FailedPrecondition, "Studio's panels never wait on a job",
                       "follow the job in the jobs list (JobFeed); it reports every state change", nullptr}));
        return CallHandle(s);
    }

    // The one-writer guard: a call that would change the project while an agent task holds the writer never leaves.
    if (tool.mutatesProject && writeGate_) {
        if (std::string why = writeGate_(); !why.empty()) {
            ++refusedWrites_;
            s->route = RouteTaken::Refused;
            ai::ToolError error{ai::ToolErrorCode::Busy, why, "stop the task, or wait for it to finish",
                                nlohmann::json{{"field", "writer"}}};
            deliver(s, api::CallResult::refused(std::move(error)));
            return CallHandle(s);
        }
    }

    // Identical in-flight reads share one call.
    if (tool.readOnly && s->spec.route != Route::Inline) {
        std::string key = std::string(tool.name) + "\n" + s->args.dump();
        if (const auto it = sharedReads_.find(key); it != sharedReads_.end()) {
            if (auto live = it->second.lock(); live && !live->done) {
                if (s->spec.onDone) {
                    live->onDone.push_back(s->spec.onDone);
                }
                return CallHandle(live);
            }
        }
        s->shareKey = std::move(key);
    }

    Route route = s->spec.route;
    if (isLookCall(tool, s->args)) {
        s->look = true;
        route = Route::Deferred; // never inline: it builds a copy of the project
    }
    if (route == Route::Auto) {
        route = immediateTool(tool) && !heavy(tool) ? Route::Inline : Route::Deferred;
        if (route == Route::Inline && (!carry_.empty() || !budgetLeft())) {
            s->route = RouteTaken::Carried;
            if (!s->shareKey.empty()) {
                sharedReads_[s->shareKey] = s;
            }
            carry_.push_back(s);
            ++outstanding_;
            ++current_.carried;
            return CallHandle(s);
        }
    }
    if (route == Route::Inline) {
        s->route = RouteTaken::Inline;
        s->shareKey.clear();
        runInline(s);
        return CallHandle(s);
    }
    s->route = RouteTaken::Deferred;
    if (!s->shareKey.empty()) {
        sharedReads_[s->shareKey] = s;
    }
    ++outstanding_;
    ++current_.deferred;
    {
        const std::lock_guard lock(mutex_);
        if (s->look) {
            // A newer look for the same key replaces the older one, queued or running.
            s->lookKey = s->spec.supersedeKey.empty() ? fmt::format("#{}", ++lookSerial_) : s->spec.supersedeKey;
            if (const auto old = lookTokens_.find(s->lookKey); old != lookTokens_.end()) {
                old->second.second.cancel();
            }
            s->lookCancel = ai::CancelToken();
            s->lookId = ++lookSerial_;
            lookTokens_[s->lookKey] = {s->lookId, s->lookCancel};
            toLook_.push_back(s);
        } else {
            toRun_.push_back(s);
        }
    }
    wake_.notify_all();
    return CallHandle(s);
}

void SessionClient::beginFrame() {
    last_ = std::move(current_);
    current_ = FrameStats{};
    current_.frame = last_.frame + 1;

    std::deque<std::pair<std::shared_ptr<CallState>, api::CallResult>> arrived;
    {
        const std::lock_guard lock(mutex_);
        arrived.swap(completed_);
    }
    for (auto& [s, r] : arrived) {
        --outstanding_;
        ++current_.completed;
        deliver(s, std::move(r));
    }
    while (!carry_.empty() && budgetLeft()) {
        std::shared_ptr<CallState> s = std::move(carry_.front());
        carry_.pop_front();
        --outstanding_;
        ++current_.completed;
        runInline(s);
    }
    // A copy: a flush may end a gesture, which detaches it.
    const std::vector<GestureTransaction*> open = gestures_;
    for (GestureTransaction* g : open) {
        g->flushPending();
    }
}

void SessionClient::attach(GestureTransaction* g) {
    if (std::find(gestures_.begin(), gestures_.end(), g) == gestures_.end()) {
        gestures_.push_back(g);
    }
}

void SessionClient::detach(GestureTransaction* g) { std::erase(gestures_, g); }

void SessionClient::runnerLoop(bool looks) {
    while (true) {
        std::shared_ptr<CallState> s;
        {
            std::unique_lock lock(mutex_);
            auto& queue = looks ? toLook_ : toRun_;
            wake_.wait(lock, [&] { return stopping_ || !queue.empty(); });
            if (stopping_) {
                return;
            }
            s = std::move(queue.front());
            queue.pop_front();
        }
        api::CallOptions opts;
        opts.transaction = s->spec.transaction;
        opts.irreversible = s->spec.irreversible;
        opts.cancel = s->look ? s->lookCancel : stopToken_;
        opts.supersedeKey = s->spec.supersedeKey;
        api::CallResult r = session_->call(s->tool.name, s->args, opts);
        const std::lock_guard lock(mutex_);
        if (s->look) {
            if (const auto it = lookTokens_.find(s->lookKey); it != lookTokens_.end() && it->second.first == s->lookId) {
                lookTokens_.erase(it);
            }
        }
        completed_.emplace_back(std::move(s), std::move(r));
    }
}

} // namespace avgen::ui::session
