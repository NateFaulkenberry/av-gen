#pragma once

// `SessionClient`: the ONE way Studio's panels call the engine (ADR-2261; plan section 8, A4 section 5.1).
//
//   panel --call(ToolId, args)--> SessionClient --inline--------------------------> api::Session::call (host thread)
//                                      |        --carry to the next frame---------> (inline, next frame, in order)
//                                      |        --deferred: call-runner thread----> api::Session::call --> host queue
//                                      v
//                                completion queue, drained by beginFrame() --> CallHandle done, onDone runs (UI thread)
//
// Threading. Studio's UI thread is the host thread, so `api::Session::call` from it runs the tool inline. Every
// method here is for the UI thread, except the runner thread's own work, which is private.
//
// Routing (`routeFor`), from the catalogue's annotations:
//   - Immediate: a `read` or `instant` tool that is not `expensive` and not a known heavy read, and the few cheap
//     `session` tools (transaction.*, transport.get_policy/set_policy). These run INLINE while the frame's inline
//     budget (2 ms, measured) lasts; once it is spent, they are CARRIED to the next frame and run there first, in
//     the order they were made. A carry keeps order: while anything is carried, new immediate calls join the carry.
//   - Deferred: everything else (structural, rebind, job, the heavy reads, project.open and the other session-class
//     tools that load or write files). One call-runner thread calls `api::Session::call`, which queues onto the
//     host's queue; Studio's frame pumps it. The result lands on the completion queue.
//   A panel may force `Route::Inline` (a gesture's begin, set and commit: they must run in order, now) or
//   `Route::Deferred`. Inline calls count against the budget whichever way they were asked for.
//
// Panels never block and the UI never calls `job.wait` (it is refused here). Identical in-flight reads share one call.
// Each frame's calls are counted per tool (`lastFrame()`), which the steady-state tests read.

#include "api/session.hpp"
#include "ui/session/tool_id.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace avgen::ui::session {

class GestureTransaction;

enum class Route : std::uint8_t { Auto, Inline, Deferred };
enum class RouteTaken : std::uint8_t { Inline, Carried, Deferred, Shared, Refused };

// Where a tool goes when a panel asks for `Route::Auto`.
[[nodiscard]] bool immediateTool(const ToolId& tool);
// ADR-3356: a call that builds a private copy of the project and replays it (seconds on a large project): a read, but
// never inline, and never behind the other deferred calls. It goes to its own runner.
[[nodiscard]] bool isLookCall(const ToolId& tool, const nlohmann::json& args);

struct CallSpec {
    Route route = Route::Auto;
    std::optional<std::string> transaction; // join this explicit transaction (a gesture's)
    api::Irreversible irreversible = api::Irreversible::Refuse;
    // A look at a private copy of the project at a time (render.probe, render.coverage) made again for the same key
    // replaces the one still queued or running for it: the same note field asking again.
    std::string supersedeKey;
    // Runs on the UI thread when the call completes (inline: before `call` returns; otherwise in beginFrame).
    std::function<void(const api::CallResult&)> onDone;
};

struct CallState; // shared between a handle and the client

// What a panel holds while a call is in flight. Cheap to copy. UI thread only.
class CallHandle {
public:
    CallHandle() = default;
    [[nodiscard]] bool valid() const { return state_ != nullptr; }
    [[nodiscard]] bool pending() const;
    [[nodiscard]] bool done() const;
    // The envelope. Only meaningful when `done()`.
    [[nodiscard]] const api::CallResult& result() const;
    [[nodiscard]] const ToolId& tool() const;
    [[nodiscard]] RouteTaken route() const;

private:
    friend class SessionClient;
    explicit CallHandle(std::shared_ptr<CallState> s) : state_(std::move(s)) {}
    std::shared_ptr<CallState> state_;
};

// One frame's accounting.
struct FrameStats {
    std::uint64_t frame = 0;
    double inlineMs = 0.0;        // time spent in inline calls this frame
    std::size_t inlineCalls = 0;
    std::size_t carried = 0;      // immediate calls pushed to the next frame by the budget
    std::size_t deferred = 0;     // calls handed to the runner this frame
    std::size_t completed = 0;    // deferred or carried calls whose results arrived this frame
    std::map<std::string, std::size_t, std::less<>> callsPerTool; // every call made this frame, by tool
};

class SessionClient {
public:
    struct Options {
        double inlineBudgetMs = 2.0;
        // The tools that are cheap by annotation and are not: whole-document and whole-catalogue reads (37-68 ms on a
        // 2.2 MB scene). Always deferred; never per frame.
        std::vector<std::string> heavyReads = {"document.get",   "document.validate", "project.diff_saved",
                                               "project.validate", "asset.list",      "scene.get_summary",
                                               "asset.list_importable", "capability.list"};
        // For tests: the clock the budget is measured with.
        std::function<std::chrono::steady_clock::time_point()> now = [] { return std::chrono::steady_clock::now(); };
    };

    SessionClient(api::Session& session, Options options);
    explicit SessionClient(api::Session& session) : SessionClient(session, Options{}) {}
    ~SessionClient(); // stops the runner: pending deferred calls are cancelled while still queued
    SessionClient(const SessionClient&) = delete;
    SessionClient& operator=(const SessionClient&) = delete;

    // ---- per frame (UI thread) ----
    // Starts a frame: closes the last frame's stats, delivers completed results (handles go done, `onDone` runs),
    // runs carried calls under the fresh budget, then sends each open gesture's latest value.
    void beginFrame();
    [[nodiscard]] const FrameStats& lastFrame() const { return last_; }
    [[nodiscard]] const FrameStats& thisFrame() const { return current_; }
    [[nodiscard]] std::uint64_t frame() const { return current_.frame; }

    // ---- calls (UI thread) ----
    CallHandle call(const ToolId& tool, nlohmann::json args = nlohmann::json::object(), CallSpec spec = {});
    // What `Route::Auto` would do with this tool now.
    [[nodiscard]] bool wouldRunInline(const ToolId& tool) const;
    // Calls not yet delivered (carried, with the runner, or completed and waiting for the next beginFrame).
    [[nodiscard]] std::size_t inFlight() const;

    // When this client last completed a call that changed the project (the poller's fast window).
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> lastMutation() const { return lastMutation_; }

    // C1, the one-writer guard (ui/studio/write_guard.hpp). While the gate returns a reason, a tool that changes the
    // project (`ToolId::mutatesProject`) is refused here with BUSY {field: "writer"} and never reaches the engine: the
    // call completes at once, its handle is done and `onDone` runs. Reads, jobs and the session tools (save, open,
    // close) are not the gate's: the project flows have their own guards (A1). Asked on every call.
    void setWriteGate(std::function<std::string()> gate) { writeGate_ = std::move(gate); }
    // Calls the gate has refused since this client was made.
    [[nodiscard]] std::uint64_t refusedWrites() const { return refusedWrites_; }

    [[nodiscard]] api::Session& session() { return *session_; }
    [[nodiscard]] const Options& options() const { return options_; }

private:
    std::function<std::string()> writeGate_;
    std::uint64_t refusedWrites_ = 0;
    friend class GestureTransaction;
    void attach(GestureTransaction* g);
    void detach(GestureTransaction* g);

    [[nodiscard]] bool heavy(const ToolId& tool) const;
    [[nodiscard]] bool budgetLeft() const;
    void runInline(const std::shared_ptr<CallState>& s);
    void deliver(const std::shared_ptr<CallState>& s, api::CallResult result);
    void runnerLoop(bool looks);
    void count(const ToolId& tool);

    api::Session* session_;
    Options options_;
    FrameStats current_;
    FrameStats last_;
    std::deque<std::shared_ptr<CallState>> carry_;
    // In-flight reads by key (tool + arguments), for sharing.
    std::map<std::string, std::weak_ptr<CallState>, std::less<>> sharedReads_;
    std::vector<GestureTransaction*> gestures_;
    std::optional<std::chrono::steady_clock::time_point> lastMutation_;
    std::size_t outstanding_ = 0; // carried + with the runner + awaiting delivery

    // ---- the runner (guarded by mutex_) ----
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::shared_ptr<CallState>> toRun_;
    std::deque<std::pair<std::shared_ptr<CallState>, api::CallResult>> completed_;
    ai::CancelToken stopToken_;
    bool stopping_ = false;
    std::thread runner_;
    // ADR-3356: the second runner, for looks at a private copy of the project, so one does not hold the calls behind it.
    std::deque<std::shared_ptr<CallState>> toLook_;
    std::map<std::string, std::pair<std::uint64_t, ai::CancelToken>, std::less<>> lookTokens_; // by supersede key, or a number for one without
    std::uint64_t lookSerial_ = 0;
    std::thread looker_;
};

} // namespace avgen::ui::session
