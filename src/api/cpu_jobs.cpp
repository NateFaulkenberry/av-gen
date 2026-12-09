#include "api/cpu_jobs.hpp"

#include "api/jobs.hpp"
#include "api/session.hpp"
#include "api/version.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <exception>

namespace avgen::api {

using nlohmann::json;

bool CpuJobContext::cancelled() const { return table.cancelRequested(id); }

void CpuJobContext::progress(double fraction, const std::string& phase) const {
    table.update(id, [&](JobRecord& r) {
        r.progress = std::clamp(fraction, 0.0, 1.0);
        r.phase = phase;
    });
}

namespace {

void run(const std::shared_ptr<JobTable>& table, const std::string& id, const CpuJobFn& fn) {
    // A job cancelled while it waited for its thread never runs.
    if (table->cancelRequested(id)) {
        table->update(id, [](JobRecord& r) {
            r.state = JobState::Cancelled;
            r.phase = "cancelled";
        });
        return;
    }
    table->update(id, [](JobRecord& r) {
        r.state = JobState::Running;
        r.phase = "running";
    });
    CpuJobContext ctx{*table, id};
    CpuJobOutcome outcome;
    try {
        outcome = fn(ctx);
    } catch (const std::exception& e) {
        outcome.error = ai::ToolError{ai::ToolErrorCode::Internal, fmt::format("the job threw: {}", e.what()),
                                      "this is a defect; report it with the job's request", nullptr};
    } catch (...) {
        outcome.error = ai::ToolError{ai::ToolErrorCode::Internal, "the job threw", "this is a defect; report it", nullptr};
    }
    table->update(id, [&](JobRecord& r) {
        r.outputs = std::move(outcome.outputs);
        if (outcome.error && outcome.error->code == ai::ToolErrorCode::Cancelled) {
            r.state = JobState::Cancelled;
            r.phase = "cancelled";
            r.error = std::nullopt;
            r.result = std::move(outcome.result);
        } else if (outcome.error) {
            r.state = JobState::Failed;
            r.phase = "failed";
            r.error = std::move(outcome.error);
            r.result = json{{"warnings", outcome.warnings}};
        } else {
            r.state = JobState::Succeeded;
            r.phase = "succeeded";
            r.progress = 1.0;
            r.result = std::move(outcome.result);
            if (r.result.is_object() && !outcome.warnings.empty() && !r.result.contains("warnings")) {
                r.result["warnings"] = outcome.warnings;
            }
        }
    });
}

} // namespace

CpuJobRunner::~CpuJobRunner() {
    cancelAll();
    std::vector<Worker> workers;
    {
        const std::lock_guard lock(mutex_);
        workers = std::move(workers_);
    }
    for (Worker& w : workers) {
        if (w.thread.joinable()) w.thread.join();
    }
}

void CpuJobRunner::reap() {
    std::vector<std::thread> finished;
    {
        const std::lock_guard lock(mutex_);
        for (auto it = workers_.begin(); it != workers_.end();) {
            if (it->done->load()) {
                finished.push_back(std::move(it->thread));
                it = workers_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (std::thread& t : finished) {
        if (t.joinable()) t.join();
    }
}

void CpuJobRunner::cancelAll() {
    std::vector<std::pair<std::shared_ptr<JobTable>, std::string>> live;
    {
        const std::lock_guard lock(mutex_);
        for (const Worker& w : workers_) {
            if (!w.done->load()) live.emplace_back(w.table, w.id);
        }
    }
    for (const auto& [table, id] : live) {
        (void)table->requestCancel(id);
    }
}

std::optional<ai::ToolError> CpuJobRunner::submit(std::shared_ptr<JobTable> table, const std::string& id, CpuJobFn fn) {
    reap();
    const std::lock_guard lock(mutex_);
    const auto running = static_cast<std::size_t>(
        std::count_if(workers_.begin(), workers_.end(), [](const Worker& w) { return !w.done->load(); }));
    if (running >= kMaxUnfinished) {
        return ai::ToolError{ai::ToolErrorCode::Busy,
                             fmt::format("{} CPU jobs are already running in this session", running),
                             "job.wait for one of them, or job.cancel one, then submit again", nullptr};
    }
    Worker w;
    w.done = std::make_shared<std::atomic<bool>>(false);
    w.table = table;
    w.id = id;
    w.thread = std::thread([table, id, fn = std::move(fn), done = w.done] {
        run(table, id, fn);
        done->store(true);
    });
    workers_.push_back(std::move(w));
    return std::nullopt;
}

ai::ToolResult startCpuJob(Session& session, const std::string& tool, const std::string& kind, json request, CpuJobFn fn) {
    JobTable& table = session.jobs();
    const std::string id = table.create(tool, kind, request, {});
    // Who and what started it, as a render's provenance says the same two things (ADR-2163); a CPU job has no snapshot.
    table.update(id, [&](JobRecord& r) {
        r.provenance = json{{"engine", version().toJson()},
                            {"session", json{{"uid", session.uid()}, {"client", session.client().toJson()}}}};
    });
    if (auto refused = session.cpuJobs().submit(session.jobTable(), id, std::move(fn))) {
        table.discard(id); // the call failed: no job exists
        return ai::ToolResult::failure(std::move(*refused));
    }
    return ai::ToolResult::ok(json{{"job", id}, {"state", "queued"}, {"kind", kind}, {"tool", tool}},
                              fmt::format("{} started: {} (job.wait for the result, job.cancel to stop)", id, tool));
}

} // namespace avgen::api
