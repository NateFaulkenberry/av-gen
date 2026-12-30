#include "ai/claude_session.hpp"
#include "take/take_audio.hpp"

#include "ai/file_access.hpp"
#include "ai/read_guard.hpp"
#include "ai/studio_plugin.hpp"
#include "core/log.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fstream>
#include <map>
#include <random>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr std::size_t kStderrTail = 16 * 1024;
constexpr const char* kLockName = "avgen-child.lock";

void closeFd(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

bool writeAll(int fd, std::string_view data) {
    std::size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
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

// The child's input does not block (`sendMore`); this waits for it to take everything, up to `limit`.
bool writeWhole(int fd, std::string_view data, std::chrono::milliseconds limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    std::size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n > 0) {
            done += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EAGAIN && std::chrono::steady_clock::now() < deadline) {
            pollfd p{fd, POLLOUT, 0};
            (void)::poll(&p, 1, 100);
        } else if (!(n < 0 && errno == EINTR)) {
            return false;
        }
    }
    return true;
}

// A file only this user can read, written whole.
Result<void> writePrivate(const fs::path& path, const std::string& text) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return fail("cannot write '{}': {}", path.string(), std::strerror(errno));
    }
    (void)::fchmod(fd, 0600);
    const bool ok = writeAll(fd, text);
    ::close(fd);
    if (!ok) {
        return fail("cannot write '{}'", path.string());
    }
    return {};
}

bool alive(pid_t pid, api::ProcessStartTime start) {
    if (pid <= 1) {
        return false;
    }
    const auto now = api::processStartTime(pid);
    return now && *now == start;
}

int exitCodeOf(int status) {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

} // namespace

// ---- configuration ---------------------------------------------------------------------------------------------------

Result<void> ClaudeSessionConfig::validate() const {
    if (executable.empty()) {
        return fail("Claude Code is not installed: see code.claude.com");
    }
    if (executable.is_relative()) {
        return fail("claude: the executable '{}' is not an absolute path", executable.string());
    }
    if (configDir.empty() || configDir.is_relative()) {
        return fail("no Claude account is selected");
    }
    if (projectDir.empty() || projectDir.is_relative()) {
        return fail("claude: the project folder '{}' is not an absolute path", projectDir.string());
    }
    if (projectKey.empty() || projectKey.find('/') != std::string::npos) {
        return fail("claude: '{}' is not a project key", projectKey);
    }
    if (relayExecutable.empty() || relayExecutable.is_relative()) {
        return fail("claude: the relay executable '{}' is not an absolute path", relayExecutable.string());
    }
    if (runParentDir.empty() || runParentDir.is_relative()) {
        return fail("claude: the run folder's parent '{}' is not an absolute path", runParentDir.string());
    }
    return {};
}

fs::path ClaudeSessionConfig::transcriptDir() const {
    return transcriptsDir.empty() ? configDir / "projects" / projectKey : transcriptsDir / projectKey;
}

std::string claudeProjectKey(const fs::path& projectDir) {
    std::error_code ec;
    fs::path real = fs::weakly_canonical(projectDir, ec);
    if (ec) {
        real = projectDir.lexically_normal();
    }
    std::uint64_t h = 1469598103934665603ULL; // FNV-1a 64
    for (const unsigned char c : real.generic_string()) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return fmt::format("p-{:016x}", h);
}

std::string newClaudeSessionId() {
    std::random_device rd;
    std::uint8_t b[16];
    for (std::size_t i = 0; i < sizeof b; i += 4) {
        const std::uint32_t r = rd();
        std::memcpy(b + i, &r, 4);
    }
    b[6] = static_cast<std::uint8_t>((b[6] & 0x0F) | 0x40);
    b[8] = static_cast<std::uint8_t>((b[8] & 0x3F) | 0x80);
    return fmt::format("{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
                       b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14],
                       b[15]);
}

ToolResultsAccess claudeToolResultsAccess(const ClaudeSessionConfig& config, const std::string& sessionId,
                                          const std::optional<fs::path>& resume) {
    std::vector<fs::path> candidates;
    const bool oneComponent = !sessionId.empty() && sessionId != "." && sessionId != ".." &&
                              sessionId.find('/') == std::string::npos;
    if (oneComponent && config.configDir.is_absolute() && !config.projectKey.empty() &&
        config.projectKey.find('/') == std::string::npos) {
        candidates.push_back(config.configDir / "projects" / config.projectKey / sessionId / "tool-results");
    }
    if (oneComponent && resume && resume->is_absolute()) {
        const fs::path beside = resume->parent_path() / sessionId / "tool-results";
        if (std::find(candidates.begin(), candidates.end(), beside) == candidates.end()) {
            candidates.push_back(beside);
        }
    }
    if (candidates.empty()) {
        ToolResultsAccess none;
        none.denied = config.deniedReads;
        none.withheld = "no session";
        return none;
    }
    return sessionToolResultsAccess(candidates, config.projectDir, config.readableFolders, config.deniedReads, config.studioData);
}

std::vector<std::string> claudeArguments(const ClaudeSessionConfig& config, const fs::path& mcpConfig,
                                         const std::string& sessionId, const std::optional<fs::path>& resume,
                                         const std::optional<fs::path>& agentsFile, const fs::path& settingsFile) {
    std::vector<std::string> a{"-p", "--input-format", "stream-json", "--output-format", "stream-json", "--verbose",
                               "--replay-user-messages"}; // ADR-3272: the only sure sign that a message was read
    if (!settingsFile.empty()) {
        a.insert(a.end(), {"--settings", settingsFile.string()});
    }
    if (!config.model.empty()) {
        a.insert(a.end(), {"--model", config.model});
    }
    if (!config.effort.empty()) {
        a.insert(a.end(), {"--effort", config.effort});
    }
    a.insert(a.end(), {"--mcp-config", mcpConfig.string(), "--strict-mcp-config", "--setting-sources", "user"});
    // No Bash, Edit or Write (OQ4): the agent changes the project only through AV Gen's tools, and reads the
    // project folder. `Task` is the subagent tool's name in 2.1.330's init list (requests call it Agent).
    // `ToolSearch`: with as many MCP tools as AV Gen has, Claude Code defers them behind its tool search, and without
    // it they cannot be loaded at all (found by the [.claude-cli] contract test on 2.1.330).
    // `WebSearch`, `WebFetch` (ADR-2880): research on the web. Under dontAsk an unlisted tool is denied, so both are
    // in --allowedTools too. WebFetch reads a page into the conversation only: with no Write nothing is saved.
    // `Glob`, `Grep` (ADR-3086): listing and searching. No bare `Glob` or `Grep` rule: that would let them look anywhere.
    // They reach where Read reaches -- the --add-dir folders and the Read(//...) rules -- and the deny rules close them too.
    // `TaskStop` (ADR-3272): the orchestrator stops one agent of its own; offered only when it has agents. `SendMessage` is
    // not offered: it can reach the person's other Claude Code sessions, and no rule or hook closes that reliably.
    a.insert(a.end(), {"--tools", std::string("Read,Glob,Grep,Task,ToolSearch,WebSearch,WebFetch") +
                                      (config.agents.empty() ? "" : ",TaskStop")});
    // ADR-3085: `//` starts an absolute path in a rule (a single `/` is relative to the settings source, and matched
    // nothing: the project's rule before ADR-3085 was a no-op, the --add-dir did the work). A project path the rule
    // language cannot carry gets no rule (its --add-dir still lets Read, Glob and Grep in): a comma or a bracket in a
    // folder's name must never turn into a rule of its own.
    std::string allowed = fmt::format("mcp__{}__*", kClaudeMcpServer);
    if (rulePathSafe(config.projectDir.string())) {
        allowed += "," + readRule(config.projectDir.string());
    }
    for (const fs::path& folder : config.readableFolders) {
        allowed += "," + readRule(folder.string());
    }
    // The session's own tool-results folder: Claude Code tells the model to Read an answer it saved there.
    const ToolResultsAccess toolResults = claudeToolResultsAccess(config, sessionId, resume);
    for (const fs::path& folder : toolResults.folders) {
        allowed += "," + readRule(folder.string());
    }
    // The skills the orchestrator loads when a request depends on the music; only when the plugin itself is passed.
    if (agentsFile && !config.agents.empty()) {
        for (const fs::path& skill : orchestratorSkillFolders(config.pluginDir)) {
            allowed += "," + readRule(skill.string());
        }
    }
    allowed += ",WebSearch,WebFetch";
    if (!config.agents.empty()) {
        allowed += ",TaskStop";
    }
    for (const AgentRole& role : config.agents) {
        allowed += fmt::format(",mcp__{}__*", role.server()); // the agents' own servers; the main thread cannot see them
    }
    a.insert(a.end(), {"--allowedTools", allowed});
    std::string denied = take::kTakeAudioReadRule; // ADR-3336: whatever else is closed
    for (const std::string& d : toolResults.denied) {
        denied += "," + readRule(d);
    }
    a.insert(a.end(), {"--disallowedTools", denied});
    a.insert(a.end(), {"--permission-mode", "dontAsk", "--permission-prompts", "none"});
    a.insert(a.end(), {"--append-system-prompt", config.roleText});
    a.insert(a.end(), {"--add-dir", config.projectDir.string()});
    for (const fs::path& folder : config.readableFolders) {
        a.insert(a.end(), {"--add-dir", folder.string()});
    }
    if (agentsFile && !config.agents.empty()) {
        a.insert(a.end(), {"--agents", agentsFile->string()});
        if (!config.pluginDir.empty()) {
            a.insert(a.end(), {"--plugin-dir", config.pluginDir.string()});
        }
    }
    if (resume) {
        a.insert(a.end(), {"--resume", resume->string()});
    } else {
        a.insert(a.end(), {"--session-id", sessionId});
    }
    return a;
}

std::string claudeSettings(const std::string& takeGuard) {
    json out{{"crossSessionInbound", "refuse"}};
    if (!takeGuard.empty()) {
        // ADR-3336: the settings' hooks run for the orchestrator and for every agent it starts. `disableAllHooks` is
        // said here too, so that the account's own settings cannot switch the guard off.
        out["disableAllHooks"] = false;
        out["hooks"] = json{{"PreToolUse",
                             json::array({json{{"matcher", "Read|Glob|Grep"},
                                               {"hooks", json::array({json{{"type", "command"}, {"command", takeGuard}}})}}})}};
    }
    return out.dump(2) + "\n";
}

std::string claudeMcpConfig(const ClaudeSessionConfig& config, const fs::path& socket, const std::string& ticket) {
    json args = json::array();
    for (const std::string& a : config.relayArguments) {
        args.push_back(a);
    }
    args.push_back(socket.string());
    const json server{{"type", "stdio"},
                      {"command", config.relayExecutable.string()},
                      {"args", std::move(args)},
                      {"env", json{{api::kAttachTicketEnv, ticket}}}};
    return json{{"mcpServers", json{{kClaudeMcpServer, server}}}}.dump(2) + "\n";
}

// ---- the session -----------------------------------------------------------------------------------------------------

ClaudeSession::ClaudeSession(api::Session& session, api::AttachCallHook hook, ClaudeSessionConfig config)
    : session_(&session), hook_(std::move(hook)), config_(std::move(config)), sessionId_(newClaudeSessionId()) {}

ClaudeSession::~ClaudeSession() { stop(); }

void ClaudeSession::setConversation(std::string sessionId, bool existing) {
    if (running()) {
        log::warn("claude: the conversation cannot change while the child runs");
        return;
    }
    established_ = existing && !sessionId.empty();
    sessionId_ = sessionId.empty() ? newClaudeSessionId() : std::move(sessionId);
    if (knownTranscript_ && knownTranscript_->stem() != sessionId_) {
        knownTranscript_.reset();
    }
}

std::optional<fs::path> ClaudeSession::transcriptFor(const std::string& sessionId) const {
    std::error_code ec;
    if (knownTranscript_ && knownTranscript_->stem() == sessionId && fs::is_regular_file(*knownTranscript_, ec)) {
        return knownTranscript_;
    }
    const std::string file = sessionId + ".jsonl";
    for (const fs::path& dir : {config_.transcriptDir(), config_.configDir / "projects" / config_.projectKey}) {
        if (const fs::path p = dir / file; fs::is_regular_file(p, ec)) {
            return p;
        }
    }
    return std::nullopt;
}

bool ClaudeSession::running() const { return pid_.load(std::memory_order_acquire) > 0 && !exited_.load(std::memory_order_acquire); }

pid_t ClaudeSession::pid() const { return pid_.load(std::memory_order_acquire); }

std::chrono::steady_clock::time_point ClaudeSession::lastActivity() const {
    const std::lock_guard lock(mutex_);
    return activity_;
}

std::vector<api::AttachEvent> ClaudeSession::attachEvents() const {
    return endpoint_ ? endpoint_->events() : std::vector<api::AttachEvent>{};
}

std::string ClaudeSession::stderrTail() const {
    const std::lock_guard lock(mutex_);
    return stderr_;
}

std::vector<std::string> ClaudeSession::lastArgv() const { return argv_; }

void ClaudeSession::push(ClaudeSessionEvent event) {
    {
        const std::lock_guard lock(mutex_);
        events_.push_back(std::move(event));
        activity_ = std::chrono::steady_clock::now();
    }
    changed_.notify_all();
}

std::optional<ClaudeSessionEvent> ClaudeSession::nextEvent(std::chrono::milliseconds wait) {
    std::unique_lock lock(mutex_);
    if (!changed_.wait_for(lock, wait, [&] { return !events_.empty(); })) {
        return std::nullopt;
    }
    ClaudeSessionEvent e = std::move(events_.front());
    events_.pop_front();
    return e;
}

void ClaudeSession::discardEvents() {
    const std::lock_guard lock(mutex_);
    events_.clear();
}

Result<void> ClaudeSession::send(const std::string& text, const std::string& uuid) {
    if (running() && stdin_ < 0) {
        reap(true); // its input was closed (idle, a limit): let it finish, then resume
    }
    if (!running()) {
        reap(false); // the last launch's threads, if it ended on its own
        if (auto launched = launch(); !launched) {
            return launched;
        }
    }
    const std::string line = std::exchange(unwritten_, {}) + userMessageLine(text, uuid);
    if (!writeWhole(stdin_, line, std::chrono::seconds{30})) {
        return fail("claude: the child's input is closed");
    }
    const std::lock_guard lock(mutex_);
    activity_ = std::chrono::steady_clock::now();
    return {};
}

bool ClaudeSession::sendMore(const std::string& text, const std::string& uuid) {
    if (!running() || stdin_ < 0) {
        return false;
    }
    unwritten_ += userMessageLine(text, uuid);
    flushInput();
    const std::lock_guard lock(mutex_);
    activity_ = std::chrono::steady_clock::now();
    return true;
}

void ClaudeSession::flushInput() {
    while (!unwritten_.empty() && stdin_ >= 0) {
        const ssize_t n = ::write(stdin_, unwritten_.data(), unwritten_.size());
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return; // full (the next call goes on), or the child is gone (its exit says so)
        }
        unwritten_.erase(0, static_cast<std::size_t>(n));
    }
}

Result<void> ClaudeSession::launch() {
    if (auto valid = config_.validate(); !valid) {
        return valid;
    }
    std::error_code ec;
    const fs::path dir = config_.transcriptDir();
    fs::create_directories(dir, ec);
    if (ec) {
        return fail("claude: cannot make the transcript folder '{}': {}", dir.string(), ec.message());
    }
    // One child per project. A lock left by a Studio that is gone names a child that may still run: end it, so two
    // processes never write one transcript (R6, R8). A lock whose Studio is alive and is not this one refuses.
    lockFile_ = dir / kLockName;
    if (std::ifstream in(lockFile_); in) {
        const json lock = json::parse(in, nullptr, false);
        if (lock.is_object()) {
            const auto owner = static_cast<pid_t>(lock.value("owner", 0));
            const auto ownerStart = lock.value("ownerStart", api::ProcessStartTime{0});
            const auto child = static_cast<pid_t>(lock.value("pid", 0));
            const auto childStart = lock.value("start", api::ProcessStartTime{0});
            if (owner != ::getpid() && alive(owner, ownerStart)) {
                return fail("another AV Gen is already working on this project with Claude Code (process {})", owner);
            }
            if (alive(child, childStart)) {
                log::warn("claude: ending the child {} a previous Studio left running on this project", child);
                (void)::killpg(child, SIGTERM);
                for (int i = 0; i < 20 && alive(child, childStart); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{50});
                }
                if (alive(child, childStart)) {
                    (void)::killpg(child, SIGKILL);
                }
            }
        }
    }

    api::AttachOptions ao;
    ao.parentDir = config_.runParentDir;
    ao.session = session_;
    ao.hook = hook_;
    ao.offerProjectLifecycle = config_.offerProjectLifecycle;
    ao.offered = config_.offered;
    auto endpoint = api::AttachEndpoint::start(std::move(ao));
    if (!endpoint) {
        return std::unexpected(endpoint.error());
    }
    endpoint_ = std::move(*endpoint);
    auto ticket = endpoint_->issueTicket(kClaudeMcpServer);
    if (!ticket) {
        endpoint_.reset();
        return std::unexpected(ticket.error());
    }
    mcpConfig_ = endpoint_->runDir() / "mcp.json";
    if (auto w = writePrivate(mcpConfig_, claudeMcpConfig(config_, endpoint_->socketPath(), *ticket)); !w) {
        endpoint_.reset();
        return w;
    }
    const fs::path settingsFile = endpoint_->runDir() / "settings.json";
    if (auto w = writePrivate(settingsFile, claudeSettings(takeGuardShellCommand(config_.relayExecutable))); !w) {
        endpoint_.reset();
        return w;
    }
    // ADR-2413: one ticket per delegated role, in the agents file beside mcp.json (0600, in the 0700 run folder, which
    // goes with the endpoint). The file stays until then: Claude Code may read an agent's definition when it starts the
    // agent. A ticket alone opens nothing: the peer must still descend from this child.
    agentsFile_.clear();
    if (!config_.agents.empty()) {
        std::map<std::string, std::string> tickets;
        for (const AgentRole& role : config_.agents) {
            auto t = endpoint_->issueTicket(role.name);
            if (!t) {
                endpoint_.reset();
                return std::unexpected(t.error());
            }
            tickets[role.name] = std::move(*t);
        }
        agentsFile_ = endpoint_->runDir() / "agents.json";
        // ADR-3087: the art agent's read guard runs this executable (Studio's own, the relay's) on the project folder.
        if (auto w = writePrivate(agentsFile_, agentsFileText(config_.agents, config_.relayExecutable, config_.relayArguments,
                                                              endpoint_->socketPath(), tickets,
                                                              readGuardShellCommand(config_.relayExecutable, config_.projectDir,
                                                                                    claudeToolResultsAccess(config_, sessionId_,
                                                                                                            transcriptFor(sessionId_))
                                                                                        .folders)));
            !w) {
            endpoint_.reset();
            return w;
        }
    }

    claude_env::SessionVariables vars;
    vars.projectDirName = config_.projectKey;
    vars.extra = config_.extraEnvironment;
    if (!config_.agents.empty()) {
        vars.subagents = claude_env::SubagentVariables{config_.maxConcurrentAgents};
    }
    auto env = claude_env::accountEnvironment(config_.configDir, claude_env::processEnvironment(), vars);
    if (!env) {
        endpoint_.reset();
        return std::unexpected(env.error());
    }
    const std::optional<fs::path> resume = transcriptFor(sessionId_);
    if (const ToolResultsAccess tr = claudeToolResultsAccess(config_, sessionId_, resume); !tr.withheld.empty()) {
        log::info("claude: an answer saved to the session's tool-results folder stays unreadable: {}", tr.withheld);
    }
    argv_ = {config_.executable.string()};
    for (std::string& a : claudeArguments(config_, mcpConfig_, sessionId_, resume,
                                         config_.agents.empty() ? std::nullopt : std::optional<fs::path>(agentsFile_),
                                         settingsFile)) {
        argv_.push_back(std::move(a));
    }

    int in[2] = {-1, -1};
    int out[2] = {-1, -1};
    int err[2] = {-1, -1};
    if (::pipe(in) != 0 || ::pipe(out) != 0 || ::pipe(err) != 0) {
        for (int* p : {in, out, err}) {
            closeFd(p[0]);
            closeFd(p[1]);
        }
        endpoint_.reset();
        return fail("claude: cannot make pipes: {}", std::strerror(errno));
    }
    for (const int fd : {in[0], in[1], out[0], out[1], err[0], err[1]}) {
        (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
#ifdef F_SETNOSIGPIPE
    (void)::fcntl(in[1], F_SETNOSIGPIPE, 1); // a child gone must not take Studio with it
#endif

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, err[1], STDERR_FILENO);
#if defined(__APPLE__) && defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
    posix_spawn_file_actions_addchdir(&actions, config_.projectDir.c_str());
#else
    posix_spawn_file_actions_addchdir_np(&actions, config_.projectDir.c_str());
#endif
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short flags = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT; // only 0, 1 and 2 reach the child
#endif
    posix_spawnattr_setflags(&attr, flags);
    posix_spawnattr_setpgroup(&attr, 0);
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&attr, &none);
    sigset_t defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGINT);
    sigaddset(&defaults, SIGPIPE);
    sigaddset(&defaults, SIGTERM);
    posix_spawnattr_setsigdefault(&attr, &defaults);

    std::vector<char*> cargv;
    for (std::string& a : argv_) {
        cargv.push_back(a.data());
    }
    cargv.push_back(nullptr);
    std::vector<char*> cenv;
    for (std::string& e : *env) {
        cenv.push_back(e.data());
    }
    cenv.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, argv_[0].c_str(), &actions, &attr, cargv.data(), cenv.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    closeFd(in[0]);
    closeFd(out[1]);
    closeFd(err[1]);
    if (rc != 0) {
        closeFd(in[1]);
        closeFd(out[0]);
        closeFd(err[0]);
        endpoint_.reset();
        return fail("cannot start Claude Code '{}': {}", config_.executable.string(), std::strerror(rc));
    }
    pid_.store(pid, std::memory_order_release);
    start_ = api::processStartTime(pid).value_or(0);
    stdin_ = in[1];
    (void)::fcntl(stdin_, F_SETFL, ::fcntl(stdin_, F_GETFL) | O_NONBLOCK); // Studio's end only
    unwritten_.clear();
    exited_.store(false, std::memory_order_release);
    ++launches_;
    const std::uint64_t launch = launches_;
    if (auto r = endpoint_->registerChild(pid, start_); !r) {
        log::warn("claude: {}", r.error().message);
    }
    (void)writePrivate(lockFile_, json{{"pid", pid},
                                       {"start", start_},
                                       {"owner", ::getpid()},
                                       {"ownerStart", api::processStartTime(::getpid()).value_or(0)}}
                                      .dump() +
                                      "\n");
    log::info("claude: started {} (pid {}) for {} {} {}", config_.executable.filename().string(), pid,
              config_.projectKey, resume ? "resuming" : "session", resume ? resume->string() : sessionId_);

    const int outFd = out[0];
    stdoutThread_ = std::thread([this, outFd, pid, launch] {
        std::string buffer;
        char chunk[16384];
        for (;;) {
            const ssize_t n = ::read(outFd, chunk, sizeof chunk);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;
            }
            buffer.append(chunk, static_cast<std::size_t>(n));
            std::size_t nl = 0;
            while ((nl = buffer.find('\n')) != std::string::npos) {
                std::string line = buffer.substr(0, nl);
                buffer.erase(0, nl + 1);
                if (line.find_first_not_of(" \t\r") == std::string::npos) {
                    continue;
                }
                ClaudeSessionEvent e;
                e.stream = parseStreamLine(line);
                e.child = launch;
                if (e.stream.kind == StreamKind::Invalid) {
                    log::debug("claude: not a stream line: {}", line.substr(0, 200));
                    continue;
                }
                if (config_.ledger) {
                    config_.ledger->observe(e.stream); // before the line is queued: a call that follows it can find it
                }
                push(std::move(e));
            }
        }
        ::close(outFd);
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        exited_.store(true, std::memory_order_release);
        ClaudeSessionEvent e;
        e.kind = ClaudeSessionEvent::Kind::Exited;
        e.exitStatus = exitCodeOf(status);
        e.child = launch;
        push(std::move(e));
    });
    const int errFd = err[0];
    stderrThread_ = std::thread([this, errFd] {
        char chunk[4096];
        for (;;) {
            const ssize_t n = ::read(errFd, chunk, sizeof chunk);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;
            }
            const std::lock_guard lock(mutex_);
            stderr_.append(chunk, static_cast<std::size_t>(n));
            if (stderr_.size() > kStderrTail) {
                stderr_.erase(0, stderr_.size() - kStderrTail);
            }
        }
        ::close(errFd);
    });
    // The ticket file goes as soon as the relay has attached (or the launch is over).
    stopTicketWatch_.store(false);
    ticketThread_ = std::thread([this, path = mcpConfig_, ep = endpoint_.get()] {
        for (;;) {
            const auto events = ep->events();
            const bool attached = std::any_of(events.begin(), events.end(), [](const api::AttachEvent& e) {
                return e.kind == api::AttachEvent::Kind::Attached;
            });
            if (attached || stopTicketWatch_.load() || !ep->running()) {
                break;
            }
            (void)ep->waitForEvents(events.size() + 1, std::chrono::milliseconds{100});
        }
        std::error_code ec;
        fs::remove(path, ec);
    });
    return {};
}

void ClaudeSession::interrupt() {
    if (running()) {
        (void)::kill(pid_.load(), SIGINT);
    }
}

void ClaudeSession::closeInput() { closeFd(stdin_); }

void ClaudeSession::closeInputThenEnd(std::chrono::milliseconds grace) {
    closeInput();
    if (pid_.load() <= 0 || exited_.load(std::memory_order_acquire) || endThread_.joinable()) {
        return;
    }
    const pid_t pid = pid_.load();
    stopEnding_.store(false);
    endThread_ = std::thread([this, pid, grace] {
        const auto waitFor = [&](std::chrono::milliseconds span) {
            const auto until = std::chrono::steady_clock::now() + span;
            while (!exited_.load(std::memory_order_acquire) && !stopEnding_.load() &&
                   std::chrono::steady_clock::now() < until) {
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            }
            return exited_.load(std::memory_order_acquire) || stopEnding_.load();
        };
        if (waitFor(grace)) {
            return;
        }
        // Not reaped yet (the reader thread reaps it), so the pid is still this child's and its group is its own.
        log::warn("claude: the child {} did not end within {} ms of its input closing after a limit; terminating its "
                  "process group",
                  pid, grace.count());
        (void)::killpg(pid, SIGTERM);
        if (waitFor(std::chrono::seconds{2})) {
            return;
        }
        log::warn("claude: the child {} ignored SIGTERM; killing its process group", pid);
        (void)::killpg(pid, SIGKILL);
    });
}

void ClaudeSession::reap(bool force) {
    const pid_t childPid = pid_.load();
    if (childPid <= 0) {
        return;
    }
    if (force && !exited_.load(std::memory_order_acquire)) {
        const auto deadline = std::chrono::steady_clock::now() + config_.stopGrace;
        while (!exited_.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        if (!exited_.load(std::memory_order_acquire)) {
            (void)::killpg(childPid, SIGTERM);
            const auto hard = std::chrono::steady_clock::now() + std::chrono::seconds{2};
            while (!exited_.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < hard) {
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            }
            if (!exited_.load(std::memory_order_acquire)) {
                (void)::killpg(childPid, SIGKILL);
            }
        }
    }
    if (!exited_.load(std::memory_order_acquire)) {
        return; // still running and not forced
    }
    // The relay ends by itself when claude's end of its pipes closes; the endpoint drops its connection at stop.
    if (stdoutThread_.joinable()) {
        stdoutThread_.join();
    }
    if (stderrThread_.joinable()) {
        stderrThread_.join();
    }
    stopTicketWatch_.store(true);
    if (ticketThread_.joinable()) {
        ticketThread_.join();
    }
    stopEnding_.store(true);
    if (endThread_.joinable()) {
        endThread_.join();
    }
    if (endpoint_) {
        endpoint_->stop();
    }
    std::error_code ec;
    if (!lockFile_.empty()) {
        fs::remove(lockFile_, ec);
    }
    pid_.store(-1, std::memory_order_release);
}

void ClaudeSession::stop() {
    closeInput();
    reap(true);
    endpoint_.reset();
}

} // namespace avgen::ai
