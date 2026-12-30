#include "ai/mcp_stdio_client.hpp"

#include "ai/run_processes.hpp"
#include "api/version.hpp"

#include <fmt/format.h>

#include <cerrno>
#include <csignal>
#include <cstring>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

namespace avgen::ai {
using nlohmann::json;

namespace {

constexpr const char* kProtocolRevision = "2025-06-18";
constexpr std::size_t kStderrCap = 8192;
constexpr std::size_t kLineCap = 64u << 20; // a response larger than this is a broken server

void closeFd(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

} // namespace

const char* mcpCallStatusName(McpCallOutcome::Status status) {
    switch (status) {
    case McpCallOutcome::Status::Ok: return "ok";
    case McpCallOutcome::Status::ToolError: return "tool-error";
    case McpCallOutcome::Status::Cancelled: return "cancelled";
    case McpCallOutcome::Status::TimedOut: return "timed-out";
    case McpCallOutcome::Status::ServerEnded: return "server-ended";
    case McpCallOutcome::Status::ProtocolError: return "protocol-error";
    }
    return "?";
}

McpStdioClient::~McpStdioClient() { stop(std::chrono::milliseconds{200}); }

Result<void> McpStdioClient::start(const McpLaunch& launch, std::chrono::milliseconds timeout) {
    if (pid_ > 0) {
        return fail("mcp client: already started");
    }
    {
        const std::lock_guard lock(mutex_);
        responses_.clear();
        stderr_.clear();
    }
    if (launch.argv.empty() || launch.argv[0].empty() || launch.argv[0][0] != '/') {
        return fail("mcp client: the server's executable must be an absolute path");
    }
    int in[2] = {-1, -1};
    int out[2] = {-1, -1};
    int err[2] = {-1, -1};
    if (::pipe(in) != 0 || ::pipe(out) != 0 || ::pipe(err) != 0) {
        for (int* p : {in, out, err}) {
            closeFd(p[0]);
            closeFd(p[1]);
        }
        return fail("mcp client: cannot make pipes: {}", std::strerror(errno));
    }
    for (const int fd : {in[0], in[1], out[0], out[1], err[0], err[1]}) {
        (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
#ifdef F_SETNOSIGPIPE
    (void)::fcntl(in[1], F_SETNOSIGPIPE, 1); // a server gone must not take Studio with it
#endif
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, err[1], STDERR_FILENO);
    if (!launch.cwd.empty()) {
#if defined(__APPLE__) && defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
        posix_spawn_file_actions_addchdir(&actions, launch.cwd.c_str());
#else
        posix_spawn_file_actions_addchdir_np(&actions, launch.cwd.c_str());
#endif
    }
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short flags = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT; // only 0, 1 and 2 reach the child
#endif
    posix_spawnattr_setflags(&attr, flags);
    posix_spawnattr_setpgroup(&attr, 0); // a group of its own: the only handle on the Blender it starts
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&attr, &none);
    sigset_t defaults;
    sigemptyset(&defaults);
    for (const int s : {SIGINT, SIGPIPE, SIGTERM, SIGHUP}) {
        sigaddset(&defaults, s);
    }
    posix_spawnattr_setsigdefault(&attr, &defaults);
    std::vector<std::string> argv = launch.argv;
    std::vector<std::string> env = launch.env;
    std::vector<char*> cargv;
    for (std::string& a : argv) {
        cargv.push_back(a.data());
    }
    cargv.push_back(nullptr);
    std::vector<char*> cenv;
    for (std::string& e : env) {
        cenv.push_back(e.data());
    }
    cenv.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, argv[0].c_str(), &actions, &attr, cargv.data(), cenv.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    closeFd(in[0]);
    closeFd(out[1]);
    closeFd(err[1]);
    if (rc != 0) {
        closeFd(in[1]);
        closeFd(out[0]);
        closeFd(err[0]);
        return fail("mcp client: cannot start '{}': {}", argv[0], std::strerror(rc));
    }
    {
        const std::lock_guard lock(procMutex_);
        mark_ = launch.runMark;
        pid_ = pid;
    }
    stdin_ = in[1];
    ended_.store(false);
    killed_.store(false);
    stdoutThread_ = std::thread([this, fd = out[0]] { readStdout(fd); });
    stderrThread_ = std::thread([this, fd = err[0]] { readStderr(fd); });

    const std::int64_t id = nextId_.fetch_add(1);
    const json init{{"jsonrpc", "2.0"},
                    {"id", id},
                    {"method", "initialize"},
                    {"params", json{{"protocolVersion", kProtocolRevision},
                                    {"capabilities", json::object()},
                                    {"clientInfo", json{{"name", "avgen-studio"}, {"version", api::version().engine}}}}}};
    McpCallOutcome::Status why = McpCallOutcome::Status::ProtocolError;
    std::optional<json> answer;
    if (send(init)) {
        answer = await(id, {}, timeout, why);
    }
    if (!answer || !answer->contains("result") || !(*answer)["result"].is_object()) {
        const std::string detail = answer && answer->contains("error") ? (*answer)["error"].dump() : mcpCallStatusName(why);
        const std::string tail = stderrTail();
        stop(std::chrono::milliseconds{200});
        return fail("mcp client: the server did not initialize ({}){}{}", detail, tail.empty() ? "" : ": ",
                    tail.size() > 600 ? tail.substr(tail.size() - 600) : tail);
    }
    serverInfo_ = (*answer)["result"].value("serverInfo", json::object());
    if (!send(json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}})) {
        stop(std::chrono::milliseconds{200});
        return fail("mcp client: the server closed its input after initialize");
    }
    return {};
}

bool McpStdioClient::send(const json& message) {
    const std::lock_guard lock(writeMutex_);
    if (stdin_ < 0) {
        return false;
    }
    const std::string line = message.dump() + "\n";
    std::size_t done = 0;
    while (done < line.size()) {
        const ssize_t n = ::write(stdin_, line.data() + done, line.size() - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

std::optional<json> McpStdioClient::await(std::int64_t id, const std::function<bool()>& cancelled,
                                          std::chrono::milliseconds timeout, McpCallOutcome::Status& why) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock lock(mutex_);
    for (;;) {
        if (const auto it = responses_.find(id); it != responses_.end()) {
            json out = std::move(it->second);
            responses_.erase(it);
            return out;
        }
        if (cancelled && cancelled()) {
            why = McpCallOutcome::Status::Cancelled;
            return std::nullopt;
        }
        if (ended_.load()) {
            why = McpCallOutcome::Status::ServerEnded;
            return std::nullopt;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            why = McpCallOutcome::Status::TimedOut;
            return std::nullopt;
        }
        changed_.wait_for(lock, std::chrono::milliseconds{25});
    }
}

Result<json> McpStdioClient::listTools(std::chrono::milliseconds timeout) {
    const std::int64_t id = nextId_.fetch_add(1);
    if (!send(json{{"jsonrpc", "2.0"}, {"id", id}, {"method", "tools/list"}, {"params", json::object()}})) {
        return fail("mcp client: the server is not running");
    }
    McpCallOutcome::Status why = McpCallOutcome::Status::ProtocolError;
    const std::optional<json> answer = await(id, {}, timeout, why);
    if (!answer) {
        return fail("mcp client: tools/list: {}", mcpCallStatusName(why));
    }
    if (!answer->contains("result") || !(*answer)["result"].contains("tools") || !(*answer)["result"]["tools"].is_array()) {
        return fail("mcp client: tools/list answered {}", answer->dump().substr(0, 300));
    }
    return (*answer)["result"]["tools"];
}

McpCallOutcome McpStdioClient::call(const std::string& name, const json& arguments, const std::function<bool()>& cancelled,
                                    std::chrono::milliseconds timeout) {
    McpCallOutcome out;
    const std::int64_t id = nextId_.fetch_add(1);
    if (!send(json{{"jsonrpc", "2.0"},
                   {"id", id},
                   {"method", "tools/call"},
                   {"params", json{{"name", name}, {"arguments", arguments}}}})) {
        out.status = McpCallOutcome::Status::ServerEnded;
        out.message = "the server is not running";
        return out;
    }
    McpCallOutcome::Status why = McpCallOutcome::Status::ProtocolError;
    const auto stillWanted = [&] { return cancelled && cancelled(); };
    std::optional<json> answer = await(id, stillWanted, timeout, why);
    if (!answer) {
        if (why == McpCallOutcome::Status::Cancelled || why == McpCallOutcome::Status::TimedOut) {
            // MCP's cancel, for the record; then the group, because the server cannot stop the Blender it is waiting on.
            (void)send(json{{"jsonrpc", "2.0"},
                            {"method", "notifications/cancelled"},
                            {"params", json{{"requestId", id},
                                            {"reason", why == McpCallOutcome::Status::Cancelled ? "cancelled by AV Gen Studio"
                                                                                                : "timed out"}}}});
            kill();
        } else if (why == McpCallOutcome::Status::ServerEnded && stillWanted()) {
            why = McpCallOutcome::Status::Cancelled; // killed from another thread on the caller's behalf
        }
        out.status = why;
        out.message = why == McpCallOutcome::Status::ServerEnded
                          ? fmt::format("the server ended{}", killed_.load() ? " (killed)" : "")
                          : std::string(mcpCallStatusName(why));
        return out;
    }
    if (answer->contains("error")) {
        out.status = McpCallOutcome::Status::ProtocolError;
        out.message = (*answer)["error"].value("message", (*answer)["error"].dump());
        return out;
    }
    if (!answer->contains("result") || !(*answer)["result"].is_object()) {
        out.status = McpCallOutcome::Status::ProtocolError;
        out.message = "the answer has no result";
        return out;
    }
    out.result = std::move((*answer)["result"]);
    out.status = out.result.value("isError", false) ? McpCallOutcome::Status::ToolError : McpCallOutcome::Status::Ok;
    return out;
}

void McpStdioClient::kill() {
    std::string mark;
    {
        const std::lock_guard lock(procMutex_);
        if (pid_ <= 0) {
            return;
        }
        killed_.store(true);
        (void)::killpg(pid_, SIGKILL); // the server and every Blender it started
        (void)::kill(pid_, SIGKILL);   // in case it left its group
        mark = mark_;
    }
    // What left the group. A short look, as this may be the main thread: stop() takes the time it needs.
    (void)stopRunProcesses(RunProcesses{.mark = mark}, std::chrono::milliseconds{100});
}

void McpStdioClient::stop(std::chrono::milliseconds grace) {
    {
        const std::lock_guard lock(writeMutex_);
        closeFd(stdin_);
    }
    pid_t pid = -1;
    {
        const std::lock_guard lock(procMutex_);
        pid = pid_;
    }
    if (pid > 0) {
        const auto deadline = std::chrono::steady_clock::now() + grace;
        int status = 0;
        bool reaped = false;
        while (std::chrono::steady_clock::now() < deadline) {
            const pid_t r = ::waitpid(pid, &status, WNOHANG);
            if (r == pid || (r < 0 && errno == ECHILD)) {
                reaped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        {
            const std::lock_guard lock(procMutex_);
            // The leader may be gone while a Blender it started is not: the group outlives it.
            (void)::killpg(pid, SIGKILL);
            if (!reaped) {
                (void)::kill(pid, SIGKILL);
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                }
            }
            pid_ = -1;
        }
        // Before the readers are joined: a process that left the group holds the server's output open.
        (void)stopRunProcesses(RunProcesses{.mark = mark_});
    }
    if (stdoutThread_.joinable()) {
        stdoutThread_.join();
    }
    if (stderrThread_.joinable()) {
        stderrThread_.join();
    }
    changed_.notify_all();
}

bool McpStdioClient::running() const {
    const std::lock_guard lock(procMutex_);
    return pid_ > 0 && !ended_.load();
}

std::string McpStdioClient::stderrTail() const {
    const std::lock_guard lock(mutex_);
    return stderr_;
}

void McpStdioClient::readStdout(int fd) {
    std::string buffer;
    char chunk[16384];
    for (;;) {
        const ssize_t n = ::read(fd, chunk, sizeof chunk);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        buffer.append(chunk, static_cast<std::size_t>(n));
        std::size_t nl;
        while ((nl = buffer.find('\n')) != std::string::npos) {
            const std::string line = buffer.substr(0, nl);
            buffer.erase(0, nl + 1);
            json message = json::parse(line, nullptr, false);
            if (!message.is_object()) {
                continue; // not ours to understand (a stray print)
            }
            const bool hasId = message.contains("id") && message["id"].is_number_integer();
            if (message.contains("method")) {
                if (hasId) { // a request from the server: the lane offers no client features
                    (void)send(json{{"jsonrpc", "2.0"},
                                    {"id", message["id"]},
                                    {"error", json{{"code", -32601}, {"message", "not supported by AV Gen Studio"}}}});
                }
                continue; // notifications (log, progress) are dropped
            }
            if (hasId) {
                // Read the id first: in `a[k(m)] = std::move(m)` the right side is evaluated first (C++17).
                const std::int64_t id = message["id"].get<std::int64_t>();
                {
                    const std::lock_guard lock(mutex_);
                    responses_[id] = std::move(message);
                }
                changed_.notify_all();
            }
        }
        if (buffer.size() > kLineCap) {
            break;
        }
    }
    ::close(fd);
    ended_.store(true);
    changed_.notify_all();
}

void McpStdioClient::readStderr(int fd) {
    char chunk[4096];
    for (;;) {
        const ssize_t n = ::read(fd, chunk, sizeof chunk);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        const std::lock_guard lock(mutex_);
        stderr_.append(chunk, static_cast<std::size_t>(n));
        if (stderr_.size() > kStderrCap) {
            stderr_.erase(0, stderr_.size() - kStderrCap);
        }
    }
    ::close(fd);
}

} // namespace avgen::ai
