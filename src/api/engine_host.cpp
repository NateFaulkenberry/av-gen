#include "api/engine_host.hpp"
#include "api/light_steps.hpp"
#include "api/picture_change.hpp"
#include "api/open_for_write.hpp"
#include "api/render_verdict.hpp"

#include "app/engine.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "pathtrace/snapshot.hpp"

#include <fmt/format.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <cstdlib>
#include <future>
#include <map>
#include <string_view>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace avgen::api {

namespace fs = std::filesystem;
using nlohmann::json;
using Clock = std::chrono::steady_clock;

// The warnings a job logs on the host thread while it starts and steps (the job's `warnings` in its result). One
// sink for the host's life: spdlog's sink list is not safe to change while another thread logs.
struct JobWarningSink final : spdlog::sinks::base_sink<std::mutex> {
    // Per thread: the host thread's while a job slice runs, and a worker's while it prepares a job (guarded by the
    // sink's mutex).
    std::map<std::thread::id, std::vector<std::string>*> targets;

    void collect(std::vector<std::string>* into) {
        const std::lock_guard lock(mutex_);
        if (into != nullptr) {
            targets[std::this_thread::get_id()] = into;
        } else {
            targets.erase(std::this_thread::get_id());
        }
    }

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        if (msg.level < spdlog::level::warn) {
            return;
        }
        const auto it = targets.find(std::this_thread::get_id());
        if (it != targets.end() && it->second->size() < 64) {
            it->second->emplace_back(msg.payload.data(), msg.payload.size());
        }
    }
    void flush_() override {}
};

struct EngineHost::Pending {
    std::shared_ptr<JobTable> table;
    RenderRequest request;
    std::unique_ptr<GpuRenderJob> job;
    Clock::time_point submitted = Clock::now();
    // When the job was accepted, on the file system's clock: a frame file older than this is not this job's
    // output, even if it has this job's name (a reused output folder).
    fs::file_time_type acceptedOnDisk = fs::file_time_type::clock::now();
    Clock::time_point loadBegan{};
    Clock::time_point lockWaitBegan{};
    Clock::time_point startBegan{};
    Clock::time_point renderBegan{};
    double loadSeconds = 0.0;
    double lockWaitSeconds = 0.0;
    double startSeconds = 0.0;
    bool lockWaited = false;
    bool lockHeldByAncestor = false;
    std::string lockPath;
    std::string lockHolderSeen;
    bool deviceCreatedHere = false;
    std::vector<std::string> warnings;
    // ADR-2165: the operator's own job (Studio's Render panel and queue, headless --render/--queue): its CPU half
    // is `prepare`, it does not count against an API client's capacity, and it may wait HELD for Run queue.
    std::function<Result<std::unique_ptr<GpuRenderJob>>()> prepare;
    std::string said; // the last thing the preparing job said it was doing
    bool local = false;
    bool held = false;
    bool lockTaken = false;
    // EngineHostOptions::prepareOnWorker: the CPU half running on a worker thread, and what it logged.
    struct Prepared {
        Result<std::unique_ptr<GpuRenderJob>> job = std::unexpected(Error{"not prepared"});
        std::vector<std::string> warnings;
    };
    std::future<Prepared> preparing;
    // ADR-3354: what the job logged on the thread its start runs on; taken into `warnings` when the start is over.
    std::shared_ptr<std::vector<std::string>> startWarnings = std::make_shared<std::vector<std::string>>();
    std::string startPhase; // the last one told
    bool loadAgain = false; // the project was renamed while it loaded
    bool starting = false; // the job's start has begun (a yielding job's runs a stage per step)
    [[nodiscard]] const std::string& id() const { return request.jobId; }
};

namespace {

ai::ToolError jobError(ai::ToolErrorCode code, std::string message, std::string recovery = {}, json details = nullptr) {
    return ai::ToolError{code, std::move(message), std::move(recovery), std::move(details)};
}

double secondsSince(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

double lockTimeout(double configured) {
    if (configured >= 0.0) {
        return configured;
    }
    if (const char* env = std::getenv("AVGEN_GPU_LOCK_TIMEOUT"); env != nullptr && env[0] != '\0') {
        char* end = nullptr;
        const double v = std::strtod(env, &end);
        if (end != env && v >= 0.0) {
            return v;
        }
    }
    return 3600.0;
}

// ADR-2163: the `avgen-render` v1 manifest. A sequence's is `<folder>/avgen-render.json`; a capture's or a video's is
// `<file>.avgen-render.json`. Output paths are relative to the manifest. Written to a dot-name and renamed, and it
// replaces an earlier manifest at the same place (the outputs it described were just overwritten).
void writeRenderManifest(const JobRecord& record, const RenderRequest& q) {
    const fs::path manifest = renderManifestPath(q.capture || q.format == RenderFormat::Video, q.file, q.outputDir);
    const fs::path dir = manifest.parent_path();
    json full = record.toJson();
    json outputs = json::array();
    for (json o : record.outputs) {
        if (o.contains("path") && o["path"].is_string()) {
            o["path"] = fs::path(o["path"].get<std::string>()).lexically_relative(dir).generic_string();
        }
        outputs.push_back(std::move(o));
    }
    json result = record.result.is_object() ? record.result : json::object();
    json doc{{"format", kRenderManifestFormat},
             {"version", kRenderManifestVersion},
             {"id", record.id},
             {"tool", record.tool},
             {"kind", record.kind},
             {"state", jobStateName(record.state)},
             {"request", record.request},
             {"provenance", record.provenance},
             {"outputs", std::move(outputs)},
             {"frameHashes", result.value("frameHashes", json::array())},
             {"sequenceHash", result.value("sequenceHash", json(nullptr))},
             {"lightSteps", result.value("lightSteps", json(nullptr))},
             {"lightRepeats", result.value("lightRepeats", json(nullptr))},
             {"pictureChange", result.value("pictureChange", json(nullptr))},
             {"supersample", result.value("supersample", json(nullptr))},
             {"drawnSize", result.value("drawnSize", json(nullptr))},
             {"timing", result.value("timing", json(nullptr))},
             {"warnings", result.value("warnings", json::array())},
             {"preRoll", result.value("preRoll", json(nullptr))}, // ADR-3448: the facts `renderVerdict` decides from
             {"missing", result.value("missing", json::array())},
             {"error", full["error"]},
             {"created", full["created"]},
             {"finished", full["finished"]}};
    std::error_code ec;
    // 113's final read: an exclusive temp and a rename (a fixed ".<name>.writing" a link could stand at was the
    // import staging hole's twin)
    if (auto w = writeFileAtomic(manifest, doc.dump(2) + "\n"); !w) {
        log::warn("api: {}: cannot write the render manifest '{}': {}", record.id, manifest.string(),
                  w.error().message);
    }
}

json fileEntry(const fs::path& path, std::optional<std::uint64_t> frame) {
    json e{{"path", path.string()}};
    if (frame) {
        e["frame"] = *frame;
    }
    std::error_code ec;
    e["bytes"] = fs::file_size(path, ec);
    if (auto sha = sha256File(path)) {
        e["sha256"] = *sha;
    } else {
        e["sha256"] = nullptr;
    }
    return e;
}

std::string heldForShowPhase(const std::string& reasons) { return "held: show active (" + reasons + ")"; }

std::string framePath(std::uint64_t index, RenderFormat format) {
    return fmt::format("frame_{:06d}.{}", index, format == RenderFormat::Exr ? "exr" : "png");
}

} // namespace

EngineHost::EngineHost(EngineHostOptions options)
    : options_(std::move(options)), engine_(std::make_unique<app::Engine>(app::EngineMode::Offline)), local_(*engine_) {
    // ADR-2133/2155: an API host opens no OSC port and no MIDI input, whatever a project it opens says. Nothing
    // here or in the clients calls setLiveOsc.
    engine_->setLiveControl(false);
    engine_->setSongProviders(options_.songProviders);
    // ADR-2154: Stepped by default; nothing advances until a client asks (transport.step).
    const app::TimePolicy policy = options_.timePolicy.value_or(app::TimePolicy::Stepped);
    if (auto r = engine_->setTimePolicy(policy); !r) {
        log::warn("engine host: time policy refused ({}); keeping '{}'", r.error().message,
                  app::timePolicyName(engine_->timePolicy()));
    }
    local_.setOfferedTimePolicies({app::TimePolicy::Stepped, app::TimePolicy::Offline});
    if (options_.renderBackend) {
        warnings_ = std::make_shared<JobWarningSink>();
        spdlog::default_logger()->sinks().push_back(warnings_);
    }
}

EngineHost::EngineHost(app::Engine& borrowed, EngineHostOptions options)
    : options_(std::move(options)), local_(borrowed) {
    // ADR-2165: the engine is the owner's -- its live control, its time policy and the policies its loop honours
    // (LocalHost's default: the engine's own setting, until the owner offers more).
    if (options_.renderBackend) {
        warnings_ = std::make_shared<JobWarningSink>();
        spdlog::default_logger()->sinks().push_back(warnings_);
    }
}

EngineHost::~EngineHost() {
    stop();
    if (showLock_.showActive) {
        // ADR-2167: a process that quits mid-show (a live profile, a closed editor) says what its show's lock did.
        log::info("show: ended with the host; the machine GPU lock {} ({} attempt(s), the dearest {:.2f} ms{})",
                  showLock_.held ? "released" : "was never ours", showLock_.attempts, showLock_.maxAttemptMs,
                  showLock_.contended
                      ? fmt::format(", shared with '{}' (pid {})", showLock_.holder, showLock_.holderPid)
                      : std::string());
    }
    // Every waiter is released before the engine goes: a client thread blocked in Session::call must not wait
    // on a pump that is never coming.
    local_.queue().shutdown();
    // The jobs go before the backend that owns their device, and the lock goes with them.
    active_.reset();
    pending_.clear();   // a job still loading on a worker is waited for here (its future's destructor)
    retiring_.clear();  // and so is a cancelled one's: the worker uses the backend
    backend_.reset();
    lock_.reset();
    if (warnings_) {
        auto& sinks = spdlog::default_logger()->sinks();
        sinks.erase(std::remove(sinks.begin(), sinks.end(), std::static_pointer_cast<spdlog::sinks::sink>(warnings_)),
                    sinks.end());
    }
}

void EngineHost::bindHostThread() { local_.queue().bindToCurrentThread(); }

void EngineHost::run(Session& session) {
    ai::MainThreadQueue& q = local_.queue();
    q.bindToCurrentThread();
    while (!stopping()) {
        session.pump();
        // ADR-2159: one job slice between pumps. A job waiting for the machine's GPU lock is polled every quarter
        // second; an idle host sleeps until a call arrives.
        const bool jobsLeft = stepJobs();
        if (stopping()) {
            break;
        }
        if (q.pending() == 0) {
            if (!jobsLeft) {
                q.waitForWork(); // a call queued, stop() or the queue shut down; never a timer
            } else if (waitingForLock_ || tracing_) { // ADR-2341: a frame tracing on the CPU is polled too
                q.waitForWork(std::chrono::milliseconds{250});
            }
        }
    }
}

// ---- the GPU half (ADR-2159) ------------------------------------------------------------------------

bool EngineHost::canRender() { return static_cast<bool>(options_.renderBackend) && !deviceFailed_; }

EngineHostJobStats EngineHost::jobStats() const {
    EngineHostJobStats s;
    s.queued = pending_.size();
    for (const auto& p : pending_) {
        s.held += p->held ? 1 : 0;
    }
    s.running = active_ != nullptr;
    s.deviceCreated = backend_ && backend_->deviceCreated();
    s.lockHeld = lock_ && lock_->held();
    s.pausedForShow = heldForShow_ && active_ != nullptr;
    // ADR-2341: the running job's frame traces now (asked of the job, not of the last step).
    s.tracing = active_ != nullptr && active_->job->progress().tracing;
    return s;
}

std::optional<ShowLockState> EngineHost::showLock() { return showLock_; }

EngineHost::UnfinishedJobs EngineHost::unfinishedAtQuit(const JobTable* operators) const {
    UnfinishedJobs out;
    const auto counts = [&](const Pending& p) {
        if (p.table->cancelRequested(p.id())) {
            return false;
        }
        // Someone else's single capture is a second's work, and a rehearsal is thrown away anyway.
        return p.local || p.table.get() == operators || (!p.request.capture && !p.request.stop);
    };
    if (active_ && counts(*active_)) {
        ++out.running;
    }
    for (const auto& p : pending_) {
        if (p && counts(*p)) {
            ++out.waiting;
        }
    }
    return out;
}

bool EngineHost::jobInLoop() {
    if (!backend_ || (active_ == nullptr && pending_.empty())) {
        return false;
    }
    if (local_.showState().active) {
        return false;
    }
    if (active_) {
        return true;
    }
    return std::any_of(pending_.begin(), pending_.end(), [](const std::unique_ptr<Pending>& p) { return !p->held; });
}

bool EngineHost::operatorJobInLoop() {
    if (!jobInLoop()) {
        return false;
    }
    if (active_) {
        return active_->local;
    }
    return std::any_of(pending_.begin(), pending_.end(), [](const std::unique_ptr<Pending>& p) { return p->local && !p->held; });
}

Result<void> EngineHost::ensureBackend() {
    if (backend_) {
        return {};
    }
    if (!options_.renderBackend) {
        return fail("this host has no GPU half");
    }
    backend_ = options_.renderBackend();
    if (!backend_) {
        deviceFailed_ = true;
        return fail("this host's GPU half could not be made");
    }
    return {};
}

Result<RenderBackend*> EngineHost::ensureDevice() {
    if (auto r = ensureBackend(); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = backend_->ensureDevice(); !r) {
        deviceFailed_ = true;
        return std::unexpected(r.error());
    }
    return backend_.get();
}

void EngineHost::ensureLock() {
    if (!lock_) {
        lock_ = std::make_unique<GpuLock>(options_.gpuLockPath);
    }
}

void EngineHost::cancelJobTicket() {
    // A job's ticket only: an interactive one is the show's.
    if (lock_ && lock_->priority() == GpuLock::Priority::Normal) {
        lock_->cancel();
    }
}

void EngineHost::releaseJobLock() {
    jobHoldsLock_ = false;
    if (!lock_) {
        return;
    }
    if (showLock_.showActive && showLock_.held) {
        // ADR-2167: the show still holds it. Say so in the lock's own `holder`, for whoever waits.
        lock_->setHolderName(options_.showLockHolder);
        return;
    }
    lock_->release();
}

std::optional<ai::ToolError> EngineHost::submitJob(JobSubmission submission) {
    if (!canRender()) {
        return jobError(ai::ToolErrorCode::Unavailable,
                        deviceFailed_ ? "this host could not create a GPU device" : "this host has no GPU half",
                        "run it in avgen serve or avgen call on a machine with a GPU", json{{"field", "gpu"}});
    }
    // ADR-2167: no GPU job starts while a show runs -- whoever asks, the Studio assistant included.
    if (const ShowState show = showState(); show.active) {
        json details{{"field", "show"}, {"reasons", show.reasonsJson()}};
        if (show.remainingSeconds && *show.remainingSeconds > 0.0) {
            details["retryAfterMs"] = static_cast<std::int64_t>(std::ceil(*show.remainingSeconds * 1000.0));
        }
        return jobError(ai::ToolErrorCode::Busy,
                        fmt::format("a show is running ({}): no GPU job starts until it stops", show.reasonsText()),
                        "retry when the show stops", std::move(details));
    }
    // The operator's own jobs (a render queue in Studio) do not count against an API client's capacity.
    const auto apiInFlight = static_cast<std::size_t>(
        std::count_if(pending_.begin(), pending_.end(), [](const std::unique_ptr<Pending>& p) { return !p->local; }) +
        (active_ && !active_->local ? 1 : 0));
    if (apiInFlight >= options_.queueCapacity) {
        // What is in the queue, the running one first, and which to wait for.
        json jobs = json::array();
        std::string first, tool, wait;
        double progress = 0.0;
        const auto add = [&](const Pending& p) {
            const auto record = p.table->get(p.id());
            if (p.local || !record) {
                return;
            }
            jobs.push_back(json{{"id", record->id}, {"tool", record->tool}, {"state", jobStateName(record->state)},
                                {"phase", record->phase}, {"progress", record->progress}});
            if (first.empty()) {
                first = record->id;
                tool = record->tool;
                progress = record->progress;
                wait = p.table == submission.table ? "" : " (another client's)";
            }
        };
        if (active_) {
            add(*active_);
        }
        for (const auto& p : pending_) {
            add(*p);
        }
        return jobError(ai::ToolErrorCode::Busy,
                        fmt::format("the render queue is full: {} job(s) queued or running (capacity {}); first is {} "
                                    "({}{}, {}% done)",
                                    apiInFlight, options_.queueCapacity, first, tool, wait,
                                    static_cast<int>(progress * 100.0)),
                        wait.empty() ? fmt::format("do not send it again yet: job.wait {{\"id\": \"{}\"}}, and submit "
                                                   "when it answers (job.cancel one you no longer need)",
                                                   first)
                                     : std::string("do not send it again at once: the jobs are not yours to wait on; try "
                                                   "again in a minute"),
                        json{{"field", "queue"}, {"capacity", options_.queueCapacity}, {"jobs", std::move(jobs)}});
    }
    if (auto r = ensureBackend(); !r) {
        return jobError(ai::ToolErrorCode::Unavailable, r.error().message);
    }
    const std::size_t inFlight = pending_.size() + (active_ ? 1 : 0);
    auto p = std::make_unique<Pending>();
    p->table = std::move(submission.table);
    p->request = std::move(submission.request);
    log::info("api: {} queued ({} ahead of it)", p->id(), inFlight);
    pending_.push_back(std::move(p));
    local_.queue().wake();
    return std::nullopt;
}

std::optional<ai::ToolError> EngineHost::submitLocal(LocalJobSubmission submission) {
    if (!canRender()) {
        return jobError(ai::ToolErrorCode::Unavailable,
                        deviceFailed_ ? "this host could not create a GPU device" : "this host has no GPU half");
    }
    if (!submission.table || !submission.prepare) {
        return jobError(ai::ToolErrorCode::Internal, "a local job needs a record and a prepare step");
    }
    if (auto r = ensureBackend(); !r) {
        return jobError(ai::ToolErrorCode::Unavailable, r.error().message);
    }
    auto p = std::make_unique<Pending>();
    p->table = std::move(submission.table);
    p->request.jobId = submission.jobId;
    p->prepare = std::move(submission.prepare);
    p->local = true;
    p->held = submission.held;
    if (p->held) {
        const std::string phase = submission.heldPhase.empty() ? std::string("held") : submission.heldPhase;
        p->table->update(p->id(), [&](JobRecord& r) { r.phase = phase; });
    }
    pending_.push_back(std::move(p));
    local_.queue().wake();
    return std::nullopt;
}

bool EngineHost::releaseJob(const JobTable& table, const std::string& id) {
    for (const auto& p : pending_) {
        if (p->table.get() == &table && p->id() == id && p->held) {
            p->held = false;
            p->table->update(p->id(), [&](JobRecord& r) { r.phase = heldForShow_ ? heldForShowPhase(heldForShowReasons_)
                                                                                    : std::string("queued"); });
            local_.queue().wake();
            return true;
        }
    }
    return false;
}

bool EngineHost::cancelJob(const JobTable& table, const std::string& id) {
    if (active_ && active_->table.get() == &table && active_->id() == id) {
        active_->table->requestCancel(id);
        active_->job->cancel();
        return true;
    }
    for (const auto& p : pending_) {
        if (p->table.get() == &table && p->id() == id) {
            return p->table->requestCancel(id);
        }
    }
    return false;
}

void EngineHost::cancelJobs(const JobTable& table) {
    const auto mine = [&](const std::unique_ptr<Pending>& p) { return p && p->table.get() == &table; };
    for (const auto& p : pending_) {
        if (mine(p)) {
            p->table->requestCancel(p->id());
        }
    }
    if (mine(active_)) {
        active_->table->requestCancel(active_->id());
        active_->job->cancel();
    }
}

void EngineHost::failJob(Pending& job, ai::ToolError error) {
    log::warn("{}: {} failed: {}", job.local ? "render" : "api", job.id(), error.message);
    releaseJobLock();
    job.table->update(job.id(), [&](JobRecord& r) {
        r.state = JobState::Failed;
        r.phase = "failed";
        r.waitingForLock = false;
        r.lockHolder.clear();
        r.error = std::move(error);
        r.result = json{{"warnings", job.warnings}};
    });
}

void EngineHost::holdForShow(const ShowState& show) {
    const std::string reasons = show.reasonsText();
    if (heldForShow_ && reasons == heldForShowReasons_) {
        return;
    }
    if (!heldForShow_ && (active_ || !pending_.empty())) {
        log::info("jobs: held while the show runs ({}): {} waiting, {} paused", reasons, pending_.size(),
                  active_ ? 1 : 0);
    }
    heldForShow_ = true;
    heldForShowReasons_ = reasons;
    const std::string held = heldForShowPhase(reasons);
    for (const auto& p : pending_) {
        if (!p->held) {
            p->table->update(p->id(), [&](JobRecord& r) { r.phase = held; });
        }
    }
    if (active_) {
        active_->table->update(active_->id(), [&](JobRecord& r) { r.phase = "paused: show active (" + reasons + ")"; });
    }
}

void EngineHost::resumeAfterShow() {
    if (!heldForShow_) {
        return;
    }
    heldForShow_ = false;
    heldForShowReasons_.clear();
    if (active_ || !pending_.empty()) {
        log::info("jobs: the show stopped; {} waiting, {} resuming", pending_.size(), active_ ? 1 : 0);
    }
    for (const auto& p : pending_) {
        if (!p->held) {
            p->startPhase.clear(); // told again
            p->table->update(p->id(), [](JobRecord& r) { r.phase = "queued"; });
        }
    }
    if (active_) {
        active_->table->update(active_->id(), [](JobRecord& r) { r.phase = "rendering"; });
    }
}

void EngineHost::followProject() {
    lookedForProject_ = Clock::now();
    std::vector<FolderMove> moves;
    const auto& followed = engine().followedRenames();
    for (; movesSeen_ < followed.size(); ++movesSeen_) {
        moves.push_back(followed[movesSeen_]);
    }
    if (auto pending = engine().renamePending()) {
        moves.push_back(std::move(*pending));
    }
    const auto relocate = [this](const FolderMove& move) {
        if (move.from == move.to) {
            return;
        }
        const auto one = [&](Pending& p) {
            if (p.local) {
                return; // it reads and writes what its own settings say
            }
            (void)move.apply(p.request.file);
            (void)move.apply(p.request.outputDir);
            (void)move.apply(p.request.takeDir);
            if (p.job) {
                return; // it has loaded what it draws
            }
            // The copy of the project it will load names files in the folder.
            std::ifstream in(p.request.project);
            json copy = json::parse(in, nullptr, false);
            if (copy.is_discarded()) {
                return;
            }
            json moved = copy;
            const fs::path folder = p.request.project.parent_path();
            const std::function<void(json&)> walk = [&](json& v) {
                if (v.is_structured()) {
                    for (json& child : v) {
                        walk(child);
                    }
                } else if (v.is_string() && v.get_ref<const std::string&>().find('/') != std::string::npos) {
                    const fs::path named(v.get_ref<const std::string&>());
                    if (fs::path whole = named.is_absolute() ? named : folder / named; move.apply(whole)) {
                        v = whole.string();
                    }
                }
            };
            walk(moved);
            if (moved != copy) {
                if (auto w = writeFileAtomic(p.request.project, moved.dump(2) + "\n"); !w) {
                    log::warn("jobs: {}: {}", p.id(), w.error().message);
                }
                p.loadAgain = p.preparing.valid();
            }
        };
        if (active_) {
            one(*active_);
        }
        for (const auto& p : pending_) {
            one(*p);
        }
    };
    std::error_code ec;
    for (const FolderMove& m : moves) {
        if (m.from == projectWas_) { // renamed more than once before the project was followed
            relocate({projectNow_, m.to});
        }
        relocate(m);
        relocate({fs::weakly_canonical(m.from.parent_path(), ec) / m.from.filename(), m.to});
        projectWas_ = m.from;
        projectNow_ = m.to;
    }
}

bool EngineHost::stepJobs() {
    if (inStep_ || !backend_) {
        return active_ != nullptr || !pending_.empty();
    }
    inStep_ = true;
    struct Reset {
        bool& flag;
        ~Reset() { flag = false; }
    } reset{inStep_};
    waitingForLock_ = false;
    tracing_ = false;
    std::erase_if(retiring_, [](const std::unique_ptr<Pending>& p) {
        return (!p->preparing.valid() || p->preparing.wait_for(std::chrono::seconds(0)) == std::future_status::ready) &&
               !(p->job && p->job->replaying());
    });

    // ADR-3360: a rehearsal does not wait for a show to end as a render does: it is stopped, and its copy is freed.
    {
        const bool show = showState().active;
        const auto end = [&](Pending& p) {
            if (!p.request.stop) {
                return;
            }
            if (show && !p.table->cancelRequested(p.id())) {
                p.table->requestCancel(p.id());
                p.warnings.emplace_back("stopped because a show started");
            }
            if (p.table->cancelRequested(p.id())) {
                p.request.stop->store(true);
            }
        };
        for (const auto& p : pending_) {
            end(*p);
        }
        if (active_) {
            end(*active_);
        }
    }

    if ((active_ || !pending_.empty()) && Clock::now() - lookedForProject_ >= std::chrono::seconds(1)) {
        followProject();
    }

    // Jobs cancelled while queued (or held) never start.
    for (auto it = pending_.begin(); it != pending_.end();) {
        Pending& p = **it;
        if (!p.table->cancelRequested(p.id())) {
            ++it;
            continue;
        }
        if (p.lockTaken) {
            releaseJobLock();
        } else if (p.lockWaited) {
            cancelJobTicket(); // ADR-2300: it stops waiting, so it leaves the queue
        }
        p.table->update(p.id(), [](JobRecord& r) {
            r.state = JobState::Cancelled;
            r.phase = "canceled before it started";
        });
        if (p.job) {
            p.job->cancel();
        }
        if (p.preparing.valid() || (p.job && p.job->replaying())) {
            retiring_.push_back(std::move(*it)); // dropped on this thread when the worker is done, not waited for
        }
        it = pending_.erase(it);
    }

    // ADR-2167: nothing starts and nothing renders while a show runs. A running job keeps its place and resumes
    // after the frame it had rendered; a cancel still reaches it (it stops at once: it is between frames).
    if (const ShowState show = showState(); show.active) {
        holdForShow(show);
        for (const auto& p : pending_) {
            if (p->job && p->starting) {
                p->job->interrupt(); // ADR-3354: a replay waits for the show to end
            }
        }
        if (active_) {
            // ADR-2341: a hybrid frame's trace stops at its next sample batch (job.cancel's check); the frame is traced
            // again from its start when the show stops. A show never runs beside a CPU trace.
            active_->job->interrupt();
            if (active_->request.renderer == Renderer::Hybrid) {
                const GpuJobProgress g = active_->job->progress();
                active_->table->update(active_->id(), [&](JobRecord& r) {
                    if (r.trace.is_object()) {
                        r.trace["active"] = g.tracing; // false once the trace has stopped at its batch
                        r.trace["stage"] = g.tracing ? json(g.traceStage) : json(nullptr);
                        r.trace["samplesDone"] = g.tracing ? g.samplesDone : 0u;
                    }
                });
            }
        }
        if (active_ && active_->table->cancelRequested(active_->id())) {
            active_->job->cancel();
            (void)active_->job->step(0.0);
            finishActive();
        }
        return active_ != nullptr || !pending_.empty();
    }
    resumeAfterShow();

    if (!active_) {
        // The first job that may start: FIFO order, skipping the operator's held queue entries.
        const auto next = std::find_if(pending_.begin(), pending_.end(),
                                       [](const std::unique_ptr<Pending>& p) { return !p->held; });
        if (next == pending_.end()) {
            return !pending_.empty();
        }
        Pending& p = **next;
        // ADR-3354: one worker at a time. A job cancelled while its worker ran is let go of first, so a client that cancels
        // and asks again does not gather threads.
        if (!p.job && !p.preparing.valid() && !retiring_.empty()) {
            if (p.startPhase.empty()) {
                p.startPhase = "waiting for a canceled render to stop";
                p.table->update(p.id(), [&](JobRecord& r) { r.phase = p.startPhase; });
            }
            return true;
        }
        const auto drop = [&] {
            pending_.erase(std::find_if(pending_.begin(), pending_.end(),
                                        [&](const std::unique_ptr<Pending>& q) { return q.get() == &p; }));
        };
        if (warnings_) {
            warnings_->collect(&p.warnings);
        }
        struct StopCollecting {
            JobWarningSink* sink;
            ~StopCollecting() {
                if (sink != nullptr) {
                    sink->collect(nullptr);
                }
            }
        } stopCollecting{warnings_.get()};

        // PREPARING, CPU half: a fresh Offline engine from the snapshot. Before the lock: the GPU is not involved.
        if (!p.job) {
            if (!p.preparing.valid()) {
                p.loadBegan = Clock::now();
                p.table->update(p.id(), [](JobRecord& r) {
                    r.state = JobState::Preparing;
                    r.phase = "loading the project snapshot";
                });
                if (options_.prepareOnWorker && !p.local) {
                    // The capture-freeze fix: the snapshot's load (a fresh Offline engine: the scene, its assets, the
                    // audio analysis) is CPU work on an engine nobody else touches, as project.validate's private engine
                    // is (ADR-2440). Off the frame loop's thread; polled here.
                    p.preparing = std::async(std::launch::async,
                                             [backend = backend_.get(), request = p.request, sink = warnings_] {
                                                 Pending::Prepared out;
                                                 if (sink) {
                                                     sink->collect(&out.warnings);
                                                 }
                                                 out.job = backend->create(request);
                                                 if (sink) {
                                                     sink->collect(nullptr);
                                                 }
                                                 return out;
                                             });
                }
            }
            if (p.preparing.valid() &&
                p.preparing.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                if (p.request.note != nullptr) {
                    std::string text;
                    double progress = 0.0;
                    {
                        const std::lock_guard lock(p.request.note->mutex);
                        text = p.request.note->text;
                        progress = p.request.note->progress;
                    }
                    if (!text.empty() && text != p.said) {
                        p.said = text;
                        p.table->update(p.id(), [&](JobRecord& r) {
                            r.phase = text;
                            r.progress = progress;
                        });
                    }
                }
                return true;
            }
            if (std::exchange(p.loadAgain, false)) {
                (void)p.preparing.get(); // it may have looked for files where they no longer were
                return true;
            }
            Result<std::unique_ptr<GpuRenderJob>> made = std::unexpected(Error{"not prepared"});
            if (p.preparing.valid()) {
                Pending::Prepared prepared = p.preparing.get();
                p.warnings.insert(p.warnings.end(), prepared.warnings.begin(), prepared.warnings.end());
                made = std::move(prepared.job);
            } else {
                made = p.prepare ? p.prepare() : backend_->create(p.request);
            }
            p.loadSeconds = secondsSince(p.loadBegan);
            if (!made) {
                // The operator's job reports the loader's own words, as the Render panel and --render always did.
                failJob(p, p.local ? jobError(ai::ToolErrorCode::FailedPrecondition, made.error().message)
                                   : jobError(ai::ToolErrorCode::FailedPrecondition,
                                              fmt::format("the render could not load its snapshot: {}",
                                                          made.error().message),
                                              "project.validate reports what the project needs"));
                drop();
                return !pending_.empty();
            }
            p.job = std::move(*made);
            p.lockWaitBegan = Clock::now();
        }

        // The machine's GPU lock, before the device is touched.
        if (!p.lockTaken) {
            const auto now = Clock::now();
            if (p.lockWaited && now < nextLockPoll_) {
                waitingForLock_ = true;
                return true;
            }
            ensureLock();
            if (!lock_->ownsDirectory()) {
                lock_->setHolderName(GpuLock::defaultHolder()); // a job's own name, not a past show's
            }
            lock_->setPriority(GpuLock::Priority::Normal); // ADR-2300: a job is never interactive
            const GpuLockAttempt attempt = lock_->tryAcquire();
            p.lockPath = lock_->path().string();
            if (attempt == GpuLockAttempt::Busy) {
                p.lockWaited = true;
                nextLockPoll_ = now + std::chrono::duration_cast<Clock::duration>(
                                          std::chrono::duration<double>(options_.gpuLockPollSeconds));
                const double waited = secondsSince(p.lockWaitBegan);
                const auto& holder = lock_->lastHolder();
                p.lockHolderSeen = holder ? fmt::format("'{}' (pid {})", holder->holder, holder->pid) : "unknown";
                const double limit = lockTimeout(options_.gpuLockTimeoutSeconds);
                if (waited > limit) {
                    failJob(p, jobError(ai::ToolErrorCode::Busy,
                                        fmt::format("timed out after {:.0f} s waiting for the machine's GPU lock '{}', "
                                                    "held by {}",
                                                    waited, p.lockPath, p.lockHolderSeen),
                                        "retry when the GPU is free (tools/gpu-lock.sh serializes GPU work)",
                                        json{{"field", "gpuLock"}, {"path", p.lockPath}}));
                    cancelJobTicket();
                    drop();
                    return !pending_.empty();
                }
                p.table->update(p.id(), [&](JobRecord& r) {
                    r.state = JobState::Preparing;
                    r.phase = "waiting for the GPU lock"; // ADR-2180: a phase of its own; the holder beside it
                    r.waitingForLock = true;
                    r.lockHolder = p.lockHolderSeen;
                });
                waitingForLock_ = true;
                return true;
            }
            p.lockTaken = true;
            jobHoldsLock_ = true;
            if (p.lockWaited) {
                p.table->update(p.id(), [](JobRecord& r) {
                    r.waitingForLock = false;
                    r.lockHolder.clear();
                });
            }
            p.lockWaitSeconds = secondsSince(p.lockWaitBegan);
            p.lockHeldByAncestor = attempt == GpuLockAttempt::HeldByAncestor;
            if (p.lockHeldByAncestor && lock_->lastHolder()) {
                p.lockHolderSeen = fmt::format("'{}' (pid {})", lock_->lastHolder()->holder, lock_->lastHolder()->pid);
            }
        }

        // The device, lazily, under the lock.
        if (!p.starting) {
            p.startBegan = Clock::now();
            const bool hadDevice = backend_->deviceCreated();
            if (!hadDevice) {
                p.table->update(p.id(), [](JobRecord& r) { r.phase = "creating the GPU device"; });
            }
            if (auto r = backend_->ensureDevice(); !r) {
                deviceFailed_ = true;
                failJob(p, jobError(ai::ToolErrorCode::Unavailable,
                                    fmt::format("no GPU device could be created: {}", r.error().message),
                                    "this machine or session has no usable GPU"));
                drop();
                return !pending_.empty();
            }
            p.deviceCreatedHere = !hadDevice;
            p.table->update(p.id(), [](JobRecord& r) { r.phase = "loading"; });
            if (warnings_) {
                p.job->setReplayScope([sink = warnings_, into = p.startWarnings](const std::function<void()>& work) {
                    sink->collect(into.get());
                    work();
                    sink->collect(nullptr);
                });
            }
            p.starting = true;
        }
        // While the start waits for a compile: say how far it has got, and (unless the host's own hook keeps it
        // alive) keep answering calls. A yielding job starts a stage per step (the capture-freeze fix).
        Pending* raw = &p;
        const bool pump = options_.pumpWhileCompiling;
        auto started = p.job->startSlice(
            [this, raw, pump](const CompileProgress& c) {
                const std::string phase = "loading";
                const std::string message = fmt::format("{} of {}", c.landed, c.started);
                raw->table->update(raw->id(), [&](JobRecord& r) { r.phase = phase + ": " + message; });
                if (pump) {
                    local_.queue().pump(ai::MainThreadQueue::kDefaultBudgetMs);
                }
            },
            options_.sliceMs / 1000.0);
        if (started && !*started) {
            if (std::string phase = p.job->startPhase(); !phase.empty() && phase != p.startPhase) {
                p.startPhase = std::move(phase);
                p.table->update(p.id(), [&](JobRecord& r) { r.phase = "preparing: " + p.startPhase; });
            }
            return true; // the next stage on the next step
        }
        p.warnings.insert(p.warnings.end(), p.startWarnings->begin(), p.startWarnings->end());
        p.startSeconds = secondsSince(p.startBegan);
        if (const auto why = !started ? p.job->refusal() : std::nullopt) {
            failJob(p, jobError(why->code, why->message, why->recovery, why->details)); // ADR-3274
            drop();
            return !pending_.empty();
        }
        if (!started) {
            failJob(p, p.local ? jobError(ai::ToolErrorCode::Internal, started.error().message)
                               : jobError(ai::ToolErrorCode::Internal,
                                          fmt::format("the render did not start: {}", started.error().message),
                                          "the host log has the renderer's error"));
            drop();
            return !pending_.empty();
        }
        for (auto it = pending_.begin(); it != pending_.end(); ++it) {
            if (it->get() == &p) {
                active_ = std::move(*it);
                pending_.erase(it);
                break;
            }
        }
        active_->renderBegan = Clock::now();
        // ADR-3455: an earlier render's manifest at this place no longer describes what is here once this one writes.
        // If the app goes now, nothing says the half-written output is finished.
        if (const RenderRequest& q = active_->request; !active_->local && !q.capture) {
            std::error_code ignored;
            fs::remove(renderManifestPath(q.format == RenderFormat::Video, q.file, q.outputDir), ignored);
        }
        active_->table->update(active_->id(), [](JobRecord& r) {
            r.state = JobState::Running;
            r.phase = "rendering";
        });
        return true;
    }

    // RUNNING: one slice.
    Pending& a = *active_;
    const bool cancelling = a.table->cancelRequested(a.id());
    if (cancelling) {
        a.job->cancel();
    }
    // ADR-2341: a hybrid frame traces on the CPU, on the tracer's thread. The job keeps the machine's GPU lock for the
    // whole job, trace included (a heavy CPU trace is lock-worthy work, and a lock let go per frame would requeue the
    // job behind the whole FIFO once a frame); it is not stepped until the trace ends, and this thread keeps answering
    // calls.
    if (const GpuJobProgress t = a.job->progress(); t.tracing) {
        reportRunning(a, t);
        tracing_ = true;
        return true;
    }
    if (warnings_) {
        warnings_->collect(&a.warnings);
    }
    const bool done = a.job->step(options_.sliceMs / 1000.0);
    if (warnings_) {
        warnings_->collect(nullptr);
    }
    reportRunning(a, a.job->progress());
    if (done) {
        finishActive();
    }
    return active_ != nullptr || !pending_.empty();
}

void EngineHost::reportRunning(Pending& a, const GpuJobProgress& g) {
    const std::uint64_t work = g.historyTotal + g.framesTotal;
    // ADR-2341: a traced frame counts by its samples, a real fraction (nothing while the scene and the BVH build).
    const double tracedPart = g.tracing && g.samplesTotal > 0
                                  ? static_cast<double>(g.samplesDone) / static_cast<double>(g.samplesTotal)
                                  : 0.0;
    const bool hybrid = a.request.renderer == Renderer::Hybrid;
    a.table->update(a.id(), [&](JobRecord& r) {
        r.framesDone = g.framesDone;
        r.framesTotal = g.framesTotal;
        if (!g.note.empty()) {
            r.phase = g.note;
            r.progress = g.overall;
            return;
        }
        r.progress = work == 0 ? 0.0
                               : std::min(1.0, (static_cast<double>(g.historyDone + g.framesDone) + tracedPart) /
                                                   static_cast<double>(work));
        if (g.historyDone < g.historyTotal) {
            r.phase = fmt::format("playing history: {} of {} frame(s) before the range", g.historyDone, g.historyTotal);
        } else if (g.tracing) {
            r.phase = fmt::format("tracing frame {} of {}: {}", g.framesDone + 1, g.framesTotal, g.traceStage);
            if (g.traceStage == "rendering") {
                r.phase += fmt::format(", {} of {} samples", g.samplesDone, g.samplesTotal);
            }
        } else {
            r.phase = "rendering";
        }
        if (hybrid) {
            r.trace = json{{"active", g.tracing},
                           {"stage", g.tracing ? json(g.traceStage) : json(nullptr)},
                           {"frame", g.framesDone},
                           {"samplesDone", g.tracing ? g.samplesDone : 0u},
                           {"samplesTotal", g.samplesTotal},
                           {"framesTraced", g.framesTraced}};
        }
    });
}

void EngineHost::finishActive() {
    followProject();
    std::unique_ptr<Pending> owned = std::move(active_);
    Pending& a = *owned;
    const GpuJobOutcome out = a.job->outcome();
    const GpuJobProgress g = a.job->progress();
    const double renderSeconds = secondsSince(a.renderBegan);
    // The job's GPU work is over (finish() drained the ring): the next job, or another process, may have the GPU.
    releaseJobLock();

    const RenderRequest& q = a.request;
    json outputs = json::array();
    std::error_code ec;
    if (a.local) {
        // The operator's job writes where its render settings say; its RenderJob lists that, not this record.
    } else if (q.format == RenderFormat::Video) {
        if (fs::exists(q.file, ec)) {
            outputs.push_back(fileEntry(q.file, std::nullopt));
        }
    } else if (q.capture) {
        const fs::path staged = q.outputDir / framePath(0, q.format);
        const auto may = engine().mayWriteInProject(q.file); // ADR-3414
        if (!may) {
            a.warnings.push_back(may.error().message);
        }
        if (may && out.error.empty() && !out.cancelled && fs::exists(staged, ec)) {
            fs::create_directories(q.file.parent_path(), ec);
            fs::rename(staged, q.file, ec);
            if (ec) { // across volumes: copy (an exclusive temp and a rename, 113's final read), then drop the staged one
                ec.clear();
                if (!copyFileAtomic(staged, q.file)) {
                    ec = std::make_error_code(std::errc::io_error);
                }
                std::error_code ignored;
                fs::remove(staged, ignored);
            }
            if (!ec) {
                outputs.push_back(fileEntry(q.file, std::uint64_t{0}));
            }
        }
        std::error_code ignored;
        fs::remove_all(q.outputDir, ignored);
    } else {
        // Only the frames THIS job rendered (hashed) and wrote (on disk since it was accepted). A cancelled or
        // failed sequence in a reused folder must not list, with their sha256s, frames an earlier render left there.
        const std::uint64_t rendered = std::min<std::uint64_t>(g.framesTotal, out.frameHashes.size());
        for (std::uint64_t i = 0; i < rendered; ++i) {
            const fs::path f = q.outputDir / framePath(i, q.format);
            if (fs::exists(f, ec) && fs::last_write_time(f, ec) >= a.acceptedOnDisk && !ec) {
                outputs.push_back(fileEntry(f, i));
            }
        }
    }
    json hashes = json::array();
    for (const std::uint64_t h : out.frameHashes) {
        hashes.push_back(hashHex(h));
    }
    const double total = secondsSince(a.submitted);
    // ADR-3345: among the warnings too, where a render's reader looks, and which the file beside the output keeps.
    if (out.trace.is_object() && out.trace.contains("drawnPlain") && !out.trace["drawnPlain"].empty()) {
        a.warnings.push_back("drawn with the model's own material, because a surface shader does not run in a traced render: " +
                             pathtrace::namesText(out.trace["drawnPlain"].get<std::vector<std::string>>()));
    }
    // How often the light repeats: among the warnings too when it reads as flashing, so that nobody has to look for it.
    json repeats = lightRepeatsJson(out.pictureChange.grid, q.startSeconds, q.fps);
    if (lightFlashes(repeats)) {
        a.warnings.push_back("the light flashes: " + lightRepeatsLine(repeats).substr(std::string_view("FLASHING: ").size()) +
                             ". Look at it before you show it: a light that answers every hit, or a wave whose places all light "
                             "together, does this; so does a camera that flies fast past bright things, or a storm that is meant");
    }
    json result{
        {"kind", q.capture ? "capture" : "sequence"},
        {"format", renderFormatName(q.format)},
        {"history", renderHistoryName(q.history)},
        {"range", json{{"start", q.startSeconds}, {"end", q.endSeconds}, {"fps", q.fps}, {"frames", out.rehearsal.is_null() ? g.framesTotal : out.frameHashes.size()}}},
        {"size", json{{"width", q.width}, {"height", q.height}}},
        // ADR-3274: what it was drawn at inside, and why: the project's render supersample multiplies both sides
        {"drawnSize", out.drawnWidth == 0 ? json(nullptr) : json{{"width", out.drawnWidth}, {"height", out.drawnHeight}}},
        {"supersample", out.supersample > 0.0f ? json(out.supersample) : json(nullptr)},
        {"frames", out.frameHashes.size()},
        {"framesWritten", out.framesWritten},
        {"historyFrames", g.historyTotal},
        // ADR-2235: the seek path's pre-roll, or that it was skipped on request -- never silently absent
        {"preRoll", out.preRollSkipped ? json("skipped")
                                       : json{{"frames", out.preRollFrames}, {"seconds", out.preRollSeconds}}},
        {"missing", out.missing}, // ADR-3448
        // ADR-3352: a preview drawn from this many seconds before its frame, not from 0; null when it is exact
        {"replayedSeconds", out.replayedSeconds > 0.0 ? json(out.replayedSeconds) : json(nullptr)},
        {"frameHashes", std::move(hashes)},
        {"sequenceHash", hashHex(out.sequenceHash)},
        {"lightSteps", lightStepsJson(out.frameBrightness, q.startSeconds, q.fps)}, // ADR-3206
        {"lightRepeats", std::move(repeats)},
        {"pictureChange", pictureChangeJson(out.pictureChange, q.startSeconds, q.fps)}, // ADR-3209
        {"frameHash", out.frameHashes.empty() ? json(nullptr) : json(hashHex(out.frameHashes.back()))},
        {"outputs", outputs},
        {"timing",
         json{{"queuedSeconds", std::chrono::duration<double>(a.loadBegan - a.submitted).count()},
              {"loadSeconds", a.loadSeconds},
              {"lockWaitSeconds", a.lockWaitSeconds},
              {"startSeconds", a.startSeconds},
              {"renderSeconds", renderSeconds},
              {"totalSeconds", total},
              {"deviceCreated", a.deviceCreatedHere},
              {"pipelinesCreated", out.pipelinesCreated}}},
        {"lock",
         json{{"path", a.lockPath},
              {"waited", a.lockWaited},
              {"waitedSeconds", a.lockWaitSeconds},
              {"heldByAncestor", a.lockHeldByAncestor},
              {"holderSeen", a.lockHolderSeen.empty() ? json(nullptr) : json(a.lockHolderSeen)}}},
        {"gpuErrors", out.gpuErrors},
        {"warnings", a.warnings},
        {"renderer", rendererName(q.renderer)},
        {"trace", out.trace}};
    if (!out.shaderCheck.is_null()) {
        result["shaderCheck"] = out.shaderCheck; // ADR-3187: a shader.check job's probe, passed or not
    }
    if (!out.rehearsal.is_null()) {
        result["rehearsal"] = out.rehearsal;
        for (const fs::path& f : out.extraOutputs) {
            if (fs::exists(f, ec)) {
                result["outputs"].push_back(fileEntry(f, std::nullopt));
            }
        }
    }
    const JobState state = !out.error.empty() ? JobState::Failed
                           : out.cancelled    ? JobState::Cancelled
                                              : JobState::Succeeded;
    if (!a.local) { // ADR-2206: what it drew and through what
        json rows = json::array();
        for (const auto& f : out.draftFeatures) {
            rows.push_back(json{{"feature", f.feature},
                                {"label", f.label},
                                {"treatment", rendering::draftTreatmentName(f.treatment)},
                                {"standIn", f.standIn},
                                {"detail", f.detail}});
        }
        result["view"] = json{{"mode", rendering::viewModeName(q.view)}, {"features", std::move(rows)}};
        result["camera"] = renderCameraJson(q);
        if (const auto job = a.table->get(a.id())) { // ADR-3448: Final, or a Preview, why, and how to render it in full
            const json facts{{"tool", job->tool}, {"state", jobStateName(state)}, {"request", job->request},
                             {"provenance", job->provenance}, {"preRoll", result["preRoll"]}, {"missing", result["missing"]}};
            putVerdict(result, renderVerdict(facts));
            result["fullRender"] = outputs.empty() ? json(nullptr)
                                                   : fullRenderCall(facts, q.capture || q.format == RenderFormat::Video ? q.file : q.outputDir);
        }
    }
    log::info("{}: {} {} in {:.2f} s ({} frame(s), sequence hash {})", a.local ? "render" : "api", a.id(),
              jobStateName(state), total, out.frameHashes.size(), hashHex(out.sequenceHash));
    a.table->update(a.id(), [&](JobRecord& r) {
        r.state = state;
        r.phase = jobStateName(state);
        r.outputs = outputs;
        r.framesDone = g.framesDone;
        if (!out.rehearsal.is_null()) {
            r.framesTotal = g.framesTotal; // a picture there was no time for is not one it still owes
        }
        r.result = result;
        if (state == JobState::Succeeded) {
            r.progress = 1.0;
        }
        if (state == JobState::Failed && out.shaderCheck.is_object() && !out.shaderCheck.value("passed", false)) {
            // ADR-3187: the layer's own fault, not the renderer's: what to fix is in result.shaderCheck.diagnostics.
            r.error = jobError(ai::ToolErrorCode::InvalidArguments, out.error,
                               "fix the lines result.shaderCheck.diagnostics names, then check the layer again",
                               json{{"diagnostics", out.shaderCheck.value("diagnostics", json::array())}});
        } else if (const auto why = state == JobState::Failed ? a.job->refusal() : std::nullopt) {
            r.error = jobError(why->code, why->message, why->recovery, why->details); // ADR-3274
        } else if (state == JobState::Failed) {
            r.error = a.local ? jobError(ai::ToolErrorCode::Internal, out.error)
                              : jobError(ai::ToolErrorCode::Internal, out.error, "the host log has the renderer's error");
        }
        if (r.trace.is_object()) {
            r.trace["active"] = false;
            r.trace["stage"] = nullptr;
            r.trace["samplesDone"] = 0;
        }
    });
    // ADR-2163: what the output is, on disk beside it, so it can be found and checked after the session ends.
    if (!a.local && !outputs.empty()) {
        if (const auto record = a.table->get(a.id())) {
            writeRenderManifest(*record, q);
        }
    }
    if (owned->job && owned->job->replaying()) {
        retiring_.push_back(std::move(owned)); // ADR-3360: dropped when its worker is done, not waited for
    }
}

// ---- the show (ADR-2167) ----------------------------------------------------------------------------

const ShowLockState& EngineHost::updateShow() {
    const ShowState show = showState();
    const auto now = Clock::now();
    if (show.active && !showLock_.showActive) {
        showLock_ = ShowLockState{};
        showLock_.showActive = true;
        showRetryAt_ = now;
        log::info("show: started ({})", show.reasonsText());
    } else if (!show.active && showLock_.showActive) {
        const bool held = showLock_.held;
        const ShowLockState ended = showLock_;
        showLock_ = ShowLockState{};
        if (held && lock_) {
            if (jobHoldsLock_) {
                lock_->setHolderName(GpuLock::defaultHolder()); // the paused job keeps it, under its own name
            } else {
                lock_->release();
            }
        } else if (lock_ && lock_->priority() == GpuLock::Priority::Interactive) {
            lock_->cancel(); // ADR-2300: a show that never got the lock leaves the interactive lane
        }
        log::info("show: ended; the machine GPU lock {} ({} attempt(s), the dearest {:.2f} ms{})",
                  held ? "released" : "was never ours", ended.attempts, ended.maxAttemptMs,
                  ended.contended ? fmt::format(", shared with '{}' (pid {})", ended.holder, ended.holderPid) : "");
        return showLock_;
    }
    if (!show.active || showLock_.held || now < showRetryAt_) {
        return showLock_;
    }
    // One round of the lock's protocol, never a wait: a show cannot wait for an agent's test suite.
    ensureLock();
    const auto t0 = Clock::now();
    lock_->setHolderName(options_.showLockHolder); // written by the acquire, or in place over a paused job's
    // ADR-2300: the one interactive lane. Next after the holder, ahead of queued jobs; never pre-empting the holder.
    lock_->setPriority(GpuLock::Priority::Interactive);
    const GpuLockAttempt attempt = lock_->tryAcquire();
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    ++showLock_.attempts;
    showLock_.lastAttemptMs = ms;
    showLock_.maxAttemptMs = std::max(showLock_.maxAttemptMs, ms);
    showLock_.path = lock_->path().string();
    if (attempt != GpuLockAttempt::Busy) {
        const bool wasContended = showLock_.contended;
        showLock_.held = true;
        showLock_.contended = false;
        if (const auto& h = lock_->lastHolder(); attempt == GpuLockAttempt::HeldByAncestor && h) {
            showLock_.holderPid = h->pid;
            showLock_.holder = h->holder;
        } else {
            showLock_.holderPid = 0;
            showLock_.holder.clear();
        }
        log::info("show: holding the machine GPU lock {} ({}{}; {:.2f} ms)", showLock_.path,
                  attempt == GpuLockAttempt::Acquired ? "acquired" : "held by the process that started this one",
                  wasContended ? ", after sharing the GPU" : "", ms);
        return showLock_;
    }
    const auto& h = lock_->lastHolder();
    const long pid = h ? h->pid : 0;
    const std::string name = h ? h->holder : std::string("unknown");
    if (!showLock_.contended || pid != showLock_.holderPid) {
        log::warn("show: the machine GPU lock {} is held by '{}' (pid {}); the show runs anyway, sharing the GPU, "
                  "and takes the lock when it is free ({:.2f} ms)",
                  showLock_.path, name, pid, ms);
    }
    showLock_.contended = true;
    showLock_.holderPid = pid;
    showLock_.holder = name;
    showRetryAt_ = now + std::chrono::duration_cast<Clock::duration>(
                             std::chrono::duration<double>(options_.showLockRetrySeconds));
    return showLock_;
}

void EngineHost::stop() {
    stop_.store(true, std::memory_order_release);
    local_.queue().wake();
}

// ---- flags -------------------------------------------------------------------------------------------

Result<bool> parseHostFlag(int argc, char** argv, int& i, HostFlags& flags) {
    const std::string_view a = argv[i];
    if (a == "--allow-subprocess") {
        flags.permissions.subprocess = true;
        return true;
    }
    if (a == "--allow-network") {
        flags.permissions.network = true;
        return true;
    }
    const bool read = a == "--read-root";
    const bool write = a == "--write-root";
    const bool both = a == "--root";
    if (!read && !write && !both) {
        return false;
    }
    if (i + 1 >= argc) {
        return fail("{} needs a directory", a);
    }
    std::error_code ec;
    const fs::path given = argv[++i];
    const fs::path root = fs::weakly_canonical(fs::absolute(given, ec), ec);
    if (ec || !fs::is_directory(root, ec)) {
        return fail("{} '{}' is not a directory", a, given.string());
    }
    // --root is both: a read root, so the listings (`asset.list_importable`, `world.list_recipes`) walk it, and a
    // write root, so a bare project name lands in it.
    if (read || both) {
        flags.permissions.readRoots.push_back(root);
    }
    if (write || both) {
        flags.permissions.writeRoots.push_back(root);
    }
    return true;
}

Result<int> protectStdout() {
    std::fflush(stdout);
    const int protocol = ::dup(STDOUT_FILENO);
    if (protocol < 0) {
        return fail("cannot duplicate stdout for the protocol: {}", std::error_code(errno, std::generic_category()).message());
    }
    if (::dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
        ::close(protocol);
        return fail("cannot point stdout at stderr: {}", std::error_code(errno, std::generic_category()).message());
    }
    return protocol;
}

void restoreStdout(int protocolFd) {
    std::fflush(stdout);
    (void)::dup2(protocolFd, STDOUT_FILENO);
    ::close(protocolFd);
}

} // namespace avgen::api
