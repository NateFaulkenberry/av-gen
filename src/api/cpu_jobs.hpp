#pragma once

// ADR-2440: the CPU job kind. A render job is GPU work the host steps between pumps; an inspection, a validation or a
// thumbnail is CPU work that has no reason to hold the host thread (which is also the frame loop's) for the seconds it
// takes. A CPU job is a worker thread owned by the session that reports into the SAME `JobTable` a render job does,
// so every existing tool reads it unchanged: job.status, job.wait, job.cancel, job.list, and the progress events the
// transports already send.
//
//   tool body (host thread): resolve paths and read whatever needs the Engine, create the record, submit, return {job}
//   worker thread:           running -> succeeded | failed | cancelled, `progress` and `phase` as it goes
//
// Rules a job body keeps (they are why this is safe without a lock):
//   - it never touches the session's Engine, registry, path policy or tool context: its inputs were copied in;
//   - it polls `cancelled()` between stages (job.cancel only sets the table's flag);
//   - it returns, never throws (a throw is caught and fails the job INTERNAL).
//
// At most `kMaxUnfinished` CPU jobs run per session; a further submission is BUSY. The runner cancels and joins every
// worker when the session closes or is destroyed.

#include "ai/tool_api.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace avgen::api {

class JobTable;
class Session;

struct CpuJobContext {
    JobTable& table;
    std::string id;
    [[nodiscard]] bool cancelled() const;
    // 0..1 over the whole job, and what it is doing in words.
    void progress(double fraction, const std::string& phase) const;
};

struct CpuJobOutcome {
    nlohmann::json result = nullptr;
    nlohmann::json outputs = nlohmann::json::array(); // [{path, bytes, sha256}], files the job wrote
    std::vector<std::string> warnings;
    std::optional<ai::ToolError> error; // set: the job failed (code Cancelled: it ended cancelled)
};

using CpuJobFn = std::function<CpuJobOutcome(CpuJobContext&)>;

class CpuJobRunner {
public:
    static constexpr std::size_t kMaxUnfinished = 4;

    CpuJobRunner() = default;
    ~CpuJobRunner();
    CpuJobRunner(const CpuJobRunner&) = delete;
    CpuJobRunner& operator=(const CpuJobRunner&) = delete;

    // Starts `fn` for the record `id` already in `table`. Busy (the record is left for the caller to discard) when
    // kMaxUnfinished are running.
    [[nodiscard]] std::optional<ai::ToolError> submit(std::shared_ptr<JobTable> table, const std::string& id, CpuJobFn fn);
    // Asks every running job to stop (job.cancel's flag) without waiting.
    void cancelAll();
    // Joins every worker that has finished.
    void reap();

private:
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
        std::shared_ptr<JobTable> table;
        std::string id;
    };
    std::mutex mutex_;
    std::vector<Worker> workers_;
};

// The tool-body half: records the job in the session's table and starts it. Returns {job, state, kind, tool} (the
// envelope's `job` is read from it, as for a render), or the BUSY refusal with the record discarded. Host thread.
[[nodiscard]] ai::ToolResult startCpuJob(Session& session, const std::string& tool, const std::string& kind,
                                         nlohmann::json request, CpuJobFn fn);

} // namespace avgen::api
