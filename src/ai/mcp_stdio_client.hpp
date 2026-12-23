#pragma once

// A small MCP client over a child's stdio (ADR-2419): what the art lane speaks to `blender-mcp`.
//
// Newline-delimited JSON-RPC 2.0, as MCP's stdio transport defines it: `initialize` (then `notifications/initialized`),
// `tools/list`, `tools/call`, and `notifications/cancelled` for a call the caller gives up on. Server notifications and
// requests are read and dropped (the lane needs none; a server request is answered "method not found").
//
// The child runs in a process group of its own. Cancelling a call sends `notifications/cancelled` and then kills the
// whole group: `blender-mcp` runs Blender with `subprocess.run`, which a cancel notification does not stop, so the group
// is the handle on the Blender it started, and the run's mark on anything that left the group. A killed server is not reused: the next `start` makes a new one.
//
// Nothing here reads a credential. The child's environment is exactly `McpLaunch::env` (no inheritance).

#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace avgen::ai {

struct McpLaunch {
    std::vector<std::string> argv; // argv[0] is an absolute path
    std::vector<std::string> env;  // "NAME=value", complete: nothing is inherited
    std::filesystem::path cwd;     // empty: the caller's
    std::string runMark;           // the mark in the server's sandbox profile (ai/run_processes): empty, the group only
};

struct McpCallOutcome {
    enum class Status : std::uint8_t { Ok, ToolError, Cancelled, TimedOut, ServerEnded, ProtocolError };
    Status status = Status::ProtocolError;
    nlohmann::json result; // the `tools/call` result (content, structuredContent, isError), when one came
    std::string message;   // why not, for anything but Ok and ToolError
};
[[nodiscard]] const char* mcpCallStatusName(McpCallOutcome::Status status);

class McpStdioClient {
public:
    McpStdioClient() = default;
    ~McpStdioClient(); // stop()
    McpStdioClient(const McpStdioClient&) = delete;
    McpStdioClient& operator=(const McpStdioClient&) = delete;

    // Spawns the child and initializes it within `timeout`. Fails when it cannot be spawned, does not answer, or answers
    // with an error; the child is then gone.
    [[nodiscard]] Result<void> start(const McpLaunch& launch, std::chrono::milliseconds timeout);
    [[nodiscard]] const nlohmann::json& serverInfo() const { return serverInfo_; }
    // `tools/list`'s `tools` array.
    [[nodiscard]] Result<nlohmann::json> listTools(std::chrono::milliseconds timeout);
    // One `tools/call`. `cancelled` is polled every 25 ms: when it turns true, the call is cancelled (a notification,
    // then the process group is killed). One call at a time per client.
    [[nodiscard]] McpCallOutcome call(const std::string& name, const nlohmann::json& arguments,
                                      const std::function<bool()>& cancelled, std::chrono::milliseconds timeout);
    // Any thread: kills the process group now (a running call ends as ServerEnded, or Cancelled when the caller's
    // `cancelled` is also true). Idempotent.
    void kill();
    // Closes the child's input, waits up to `grace` for it to end, then kills its group; reaps it. Idempotent.
    void stop(std::chrono::milliseconds grace = std::chrono::milliseconds{1500});
    [[nodiscard]] bool running() const;
    [[nodiscard]] pid_t pid() const { return pid_; }
    // The last few kilobytes of the child's stderr.
    [[nodiscard]] std::string stderrTail() const;

private:
    [[nodiscard]] bool send(const nlohmann::json& message);
    [[nodiscard]] std::optional<nlohmann::json> await(std::int64_t id, const std::function<bool()>& cancelled,
                                                      std::chrono::milliseconds timeout, McpCallOutcome::Status& why);
    void readStdout(int fd);
    void readStderr(int fd);

    mutable std::mutex procMutex_; // pid_ against a kill from another thread while stop() reaps
    pid_t pid_ = -1;
    std::string mark_; // as the launch's; set before pid_
    int stdin_ = -1;
    std::atomic<bool> ended_{false}; // stdout reached its end
    std::atomic<bool> killed_{false};
    std::atomic<std::int64_t> nextId_{1};
    nlohmann::json serverInfo_;
    std::mutex writeMutex_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::map<std::int64_t, nlohmann::json> responses_;
    std::string stderr_;
    std::thread stdoutThread_;
    std::thread stderrThread_;
};

} // namespace avgen::ai
