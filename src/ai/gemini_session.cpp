#include "ai/gemini_session.hpp"

#include "ai/agent_tools.hpp"
#include "ai/claude_session.hpp"
#include "ai/file_tools.hpp"
#include "ai/gemini_stream.hpp"
#include "ai/run_processes.hpp"
#include "api/attach_endpoint.hpp"
#include "api/session.hpp"
#include "core/log.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <ctime>
#include <fstream>
#include <limits>

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

namespace {

constexpr std::size_t kStderrTail = 16 * 1024;
constexpr auto kUsageEvery = std::chrono::minutes{1};
constexpr const char* kLimitWords = "your Google account reached its Gemini usage limit";
constexpr const char* kSignInWords = "Antigravity CLI is not signed in";
constexpr const char* kDeniedWords = "Gemini tried something AV Gen does not allow, and that ended its turn";

long long msNow() { return std::chrono::duration_cast<milliseconds>(Clock::now().time_since_epoch()).count(); }

// A folder of this user's own that nobody else can enter, never a link.
Result<void> privateFolder(const fs::path& dir) {
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
        return fail("Gemini: cannot make a folder for the run");
    }
    struct stat st {};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid() || ::chmod(dir.c_str(), 0700) != 0) {
        return fail("Gemini: the folder for the run is not AV Gen's own");
    }
    return {};
}

bool alive(pid_t pid, api::ProcessStartTime start) {
    const auto now = pid > 1 ? api::processStartTime(pid) : std::nullopt;
    return now && *now == start;
}

bool isMark(const std::string& s) {
    return s.size() >= 16 && s.size() <= 128 &&
           std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isalnum(c) != 0 || c == '-' || c == '.'; });
}

json refusal(std::string message, std::string recovery) {
    return api::CallResult::refused(ToolError{ToolErrorCode::FailedPrecondition, std::move(message), std::move(recovery), nullptr}).toWire();
}

json answer(json value, std::string summary) {
    api::CallResult r;
    r.result = std::move(value);
    r.summary = std::move(summary);
    return r.toWire();
}

std::string argument(const json& arguments, const char* key) {
    const auto it = arguments.is_object() ? arguments.find(key) : arguments.end();
    return arguments.is_object() && it != arguments.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

} // namespace

bool GeminiSessionConfig::same(const GeminiSessionConfig& o) const {
    return executable == o.executable && signer == o.signer && home == o.home && projectDir == o.projectDir && readableFolders == o.readableFolders &&
           closed == o.closed && skillsDir == o.skillsDir && model == o.model && roleText == o.roleText && agents == o.agents &&
           maxConcurrentAgents == o.maxConcurrentAgents && relayExecutable == o.relayExecutable && relayArguments == o.relayArguments &&
           offerProjectLifecycle == o.offerProjectLifecycle && extraEnvironment == o.extraEnvironment;
}

std::optional<RateLimitInfo> geminiUsage(const json& answer) {
    std::optional<RateLimitInfo> out;
    try {
        for (const json& group : answer.at("command").at("data").at("groups")) {
            for (const json& b : group.at("buckets")) {
                const std::string id = b.at("id").get<std::string>();
                const double left = std::clamp(b.at("remaining_fraction").get<double>(), 0.0, 1.0);
                if (!id.starts_with("gemini") || (out && *out->utilization >= 1.0 - left)) {
                    continue;
                }
                RateLimitInfo info;
                info.utilization = 1.0 - left;
                info.status = left <= 0.0 ? "rejected" : left < 0.1 ? "allowed_warning" : "allowed";
                info.rateLimitType = b.value("window", std::string{}) == "weekly" ? "seven_day" : id.ends_with("5h") ? "five_hour" : "";
                std::tm tm{};
                if (::strptime(b.value("reset_time", std::string{}).c_str(), "%Y-%m-%dT%H:%M:%S", &tm) != nullptr) {
                    info.resetsAt = static_cast<double>(::timegm(&tm));
                }
                info.raw = json{{"status", info.status}, {"rateLimitType", info.rateLimitType}, {"utilization", *info.utilization}};
                if (info.resetsAt) {
                    info.raw["resetsAt"] = *info.resetsAt;
                }
                out = std::move(info);
            }
        }
    } catch (const json::exception&) {
        return std::nullopt;
    }
    return out;
}

Interruption geminiFailure(std::string_view text) {
    constexpr std::string_view kTag = "AGY_ERROR:";
    const std::size_t at = text.rfind(kTag);
    if (at == std::string_view::npos) {
        return Interruption::None;
    }
    std::string_view line = text.substr(at + kTag.size());
    line = line.substr(0, line.find('\n'));
    const json e = json::parse(line, nullptr, false);
    if (!e.is_object()) {
        return Interruption::None;
    }
    const json code = e.value("error_code", json());
    const bool http = e.value("code_kind", json()) == "http";
    if (code == (http ? 429 : 8)) { // RESOURCE_EXHAUSTED
        return Interruption::UsageLimit;
    }
    return code == (http ? 401 : 16) ? Interruption::SignIn : Interruption::None; // UNAUTHENTICATED
}

// One `agy`.
struct GeminiSession::Process {
    std::string role = kOrchestratorRole;
    std::string id; // the agent's; empty for the orchestrator
    std::string description;
    std::string brief;
    std::string wanted; // the conversation it was asked to continue
    std::string mark;
    fs::path run;
    std::unique_ptr<api::AttachEndpoint> endpoint;
    std::optional<GeminiLaunch> launch;
    GeminiStreamReader reader;

    std::atomic<pid_t> pid{-1};
    std::atomic<bool> over{false};      // it has ended and nothing of it is left
    std::atomic<bool> admitted{false};  // its first line was the checked launch's
    bool refused = false;               // it was not; the thread that reads it only
    std::atomic<bool> stopped{false};   // ended by the person, the orchestrator or Studio
    std::atomic<long long> endAt{std::numeric_limits<long long>::max()};
    int exitStatus = 0;
    int out = -1;
    int err = -1;

    std::mutex input; // in, unwritten, reaped
    int in = -1;
    std::string unwritten;
    bool reaped = false;

    std::mutex tail;
    std::string stderrText;

    // Its own thread's.
    int turnsOpen = 0;
    int calls = 0;
    std::string report;
    std::string failure;
    bool answered = false;
    bool limited = false;
    StreamUsage spent;
    bool weighed = false;

    // A new conversation's first step, once: agy that could not write its notes on the tools loads all of them every time.
    void weigh(const StreamEvent& e) {
        if (weighed || e.kind != StreamKind::Assistant || e.messageUsage.inputTokens == 0) {
            return;
        }
        weighed = true;
        if (wanted.empty() && e.messageUsage.inputTokens > kGeminiHeavyFirstStep) {
            log::warn("gemini: the first step of '{}' took {} new tokens, more than {}: agy may be loading every tool in full", role,
                      e.messageUsage.inputTokens, kGeminiHeavyFirstStep);
        }
    }

    std::thread thread;
    std::thread errors;

    void end(milliseconds grace) {
        const long long at = msNow() + grace.count();
        long long now = endAt.load();
        while (at < now && !endAt.compare_exchange_weak(now, at)) {
        }
    }
    void signal(int s, bool group) {
        const std::lock_guard lock(input);
        if (pid.load() > 0 && !reaped) {
            (void)(group ? ::killpg(pid.load(), s) : ::kill(pid.load(), s));
        }
    }
    void shutInput() {
        const std::lock_guard lock(input);
        if (in >= 0) {
            ::close(in);
            in = -1;
        }
    }
    void flushLocked() {
        while (!unwritten.empty() && in >= 0) {
            const ssize_t n = ::write(in, unwritten.data(), unwritten.size());
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                return;
            }
            unwritten.erase(0, static_cast<std::size_t>(n));
        }
    }
    [[nodiscard]] std::string errorText() {
        const std::lock_guard lock(tail);
        return stderrText;
    }
    [[nodiscard]] const char* state() const {
        return !over.load() ? "running" : stopped.load() ? "stopped" : answered ? "completed" : "failed";
    }
    [[nodiscard]] json toJson() const {
        return json{{"agent", id}, {"role", role}, {"description", description}, {"state", state()}};
    }
};

GeminiSession::GeminiSession(api::Session& session, api::AttachCallHook hook, GeminiSessionConfig config)
    : session_(&session), hook_(std::move(hook)), config_(std::move(config)) {}

GeminiSession::~GeminiSession() { stop(); }

void GeminiSession::setConversation(std::string id, bool existing) {
    if (running()) {
        log::warn("gemini: the conversation cannot change while agy runs");
        return;
    }
    conversation_ = std::move(id);
    established_ = existing && !conversation_.empty();
}

void GeminiSession::markEstablished() {
    const std::lock_guard lock(mutex_);
    if (!said_.empty()) {
        conversation_ = said_;
    }
    established_ = !conversation_.empty();
}

bool GeminiSession::running() const {
    const std::lock_guard lock(mainMutex_);
    return main_ != nullptr && !main_->over.load();
}

Clock::time_point GeminiSession::lastActivity() const {
    const std::lock_guard lock(mutex_);
    return activity_;
}

std::string GeminiSession::stderrTail() const {
    const std::lock_guard lock(mutex_);
    return lastError_;
}

std::vector<std::pair<std::string, int>> GeminiSession::processes() const {
    std::vector<std::pair<std::string, int>> out;
    const auto add = [&](const std::shared_ptr<Process>& p) {
        if (p && !p->over.load() && p->pid.load() > 0) {
            out.emplace_back(p->role, p->pid.load());
        }
    };
    {
        const std::lock_guard lock(mainMutex_);
        add(main_);
    }
    const std::lock_guard lock(agentsMutex_);
    for (const auto& a : agents_) {
        add(a);
    }
    return out;
}

// ---- events -----------------------------------------------------------------------------------------------------------

void GeminiSession::push(AssistantEvent event) {
    {
        const std::lock_guard lock(mutex_);
        events_.push_back(std::move(event));
        activity_ = Clock::now();
    }
    changed_.notify_all();
}

void GeminiSession::tell(StreamEvent event) {
    if (config_.ledger) {
        config_.ledger->observe(event);
    }
    AssistantEvent e;
    e.stream = std::move(event);
    e.child = launches_.load();
    push(std::move(e));
}

void GeminiSession::tellRunning() {
    StreamEvent e;
    e.kind = StreamKind::BackgroundTasks;
    {
        const std::lock_guard lock(agentsMutex_);
        for (const auto& a : agents_) {
            if (!a->over.load() && a->pid.load() > 0) {
                e.runningTasks.push_back(a->id);
            }
        }
    }
    tell(std::move(e));
}

std::optional<AssistantEvent> GeminiSession::nextEvent(milliseconds wait) {
    std::unique_lock lock(mutex_);
    if (!changed_.wait_for(lock, wait, [&] { return !events_.empty(); })) {
        return std::nullopt;
    }
    AssistantEvent e = std::move(events_.front());
    events_.pop_front();
    return e;
}

void GeminiSession::discardEvents() {
    const std::lock_guard lock(mutex_);
    events_.clear();
}

// ---- messages ----------------------------------------------------------------------------------------------------------

bool GeminiSession::write(Process& p, const std::string& text, const std::string& uuid) {
    const std::lock_guard lock(p.input);
    if (p.in < 0 || p.reaped) {
        return false;
    }
    p.reader.wrote(uuid); // agy names no message: they are told apart by their order, so both happen under one lock
    p.unwritten += geminiUserLine(text);
    p.flushLocked();
    return true;
}

Result<void> GeminiSession::send(const std::string& text, const std::string& uuid) {
    std::shared_ptr<Process> p;
    {
        const std::lock_guard lock(mainMutex_);
        p = main_;
    }
    if (p && !p->over.load()) {
        bool closed = false;
        {
            const std::lock_guard lock(p->input);
            closed = p->in < 0;
        }
        if (closed) {
            p->end(config_.stopGrace); // idle, a limit: it finishes, and the conversation goes on in a new one
            reapMain();
        }
    }
    if (!running()) {
        reapMain();
        endAgents();
        joinAgents(true);
        if (auto ok = claim(); !ok) {
            return ok;
        }
        auto fresh = std::make_shared<Process>();
        fresh->run = folder_ / "main";
        fresh->wanted = conversation_;
        resumed_ = !conversation_.empty();
        ++launches_;
        std::vector<fs::path> folders = config_.readableFolders;
        if (!config_.skillsDir.empty()) {
            folders.push_back(config_.skillsDir);
        }
        if (auto ok = begin(*fresh, config_.model, config_.roleText, conversation_, std::move(folders)); !ok) {
            clean(*fresh);
            return ok;
        }
        {
            const std::lock_guard lock(agentsMutex_);
            accepting_ = true;
            agents_.clear();
            reports_.clear();
        }
        {
            const std::lock_guard lock(mainMutex_);
            main_ = fresh;
        }
        const std::uint64_t launch = launches_.load();
        fresh->thread = std::thread([this, fresh, launch] {
            Process& m = *fresh;
            serve(m, [&](std::string_view line) { readMain(m, line); });
            if (m.refused && !m.stopped.load()) {
                m.failure = m.launch->refusal(); // it is gone: now its version can be asked
            }
            {
                const std::lock_guard lock(agentsMutex_);
                accepting_ = false;
            }
            endAgents();
            if (!m.stopped.load() && (m.admitted.load() ? m.turnsOpen > 0 : m.failure.empty())) {
                // It went without a word. When it was a limit or a sign-in, that is what the person is told.
                const Interruption why = whyFailed(m);
                if (why != Interruption::None) {
                    StreamEvent e;
                    e.kind = StreamKind::Result;
                    e.isError = true;
                    e.apiErrorStatus = why == Interruption::UsageLimit ? 429 : 401;
                    e.resultText = why == Interruption::UsageLimit ? kLimitWords : kSignInWords;
                    tell(std::move(e));
                }
            }
            {
                std::string text = m.failure.empty() ? m.errorText() : m.failure;
                const std::lock_guard lock(mutex_);
                lastError_ = std::move(text);
            }
            clean(m);
            m.over.store(true);
            AssistantEvent e;
            e.kind = AssistantEvent::Kind::Exited;
            e.exitStatus = m.exitStatus;
            e.child = launch;
            push(std::move(e));
        });
        p = std::move(fresh);
    }
    if (!write(*p, text, uuid)) {
        return fail("Gemini: its input is closed");
    }
    const std::lock_guard lock(mutex_);
    activity_ = Clock::now();
    return {};
}

bool GeminiSession::sendMore(const std::string& text, const std::string& uuid) {
    std::shared_ptr<Process> p;
    {
        const std::lock_guard lock(mainMutex_);
        p = main_;
    }
    return p && !p->over.load() && write(*p, text, uuid);
}

bool GeminiSession::hasUnwritten() const {
    std::shared_ptr<Process> p;
    {
        const std::lock_guard lock(mainMutex_);
        p = main_;
    }
    if (!p) {
        return false;
    }
    const std::lock_guard lock(p->input);
    return !p->unwritten.empty();
}

// ---- one process -------------------------------------------------------------------------------------------------------

// The project's folder is this Studio's: one that crashed leaves its marks here, and what still carries one is ended.
Result<void> GeminiSession::claim() {
    if (!config_.runRoot.is_absolute() || config_.projectKey.empty() || config_.projectKey.find('/') != std::string::npos) {
        return fail("Gemini: there is no folder for the run");
    }
    folder_ = config_.runRoot / config_.projectKey;
    lockFile_ = config_.runRoot / (config_.projectKey + ".lock");
    if (auto ok = privateFolder(config_.runRoot); !ok) {
        return ok;
    }
    if (std::ifstream in(lockFile_); in) {
        const json lock = json::parse(in, nullptr, false);
        if (lock.is_object()) {
            const pid_t owner = lock.value("owner", 0);
            if (owner != ::getpid() && alive(owner, lock.value("ownerStart", api::ProcessStartTime{0}))) {
                return fail("another AV Gen is already working on this project with Gemini (process {})", owner);
            }
            for (const json& m : lock.value("marks", json::array())) {
                if (m.is_string() && isMark(m.get<std::string>())) {
                    (void)stopRunProcesses({m.get<std::string>(), false, {}, -1});
                }
            }
        }
    }
    std::error_code ec;
    fs::remove_all(folder_, ec);
    return privateFolder(folder_);
}

void GeminiSession::saveMarks() {
    if (lockFile_.empty()) {
        return;
    }
    const std::lock_guard lock(agentsMutex_);
    std::error_code ec;
    if (marks_.empty()) {
        fs::remove(lockFile_, ec);
        return;
    }
    const std::string text =
        json{{"owner", ::getpid()}, {"ownerStart", api::processStartTime(::getpid()).value_or(0)}, {"marks", marks_}}.dump() + "\n";
    const fs::path part = lockFile_.string() + ".part";
    fs::remove(part, ec);
    const int fd = ::open(part.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        const bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
        ::close(fd);
        if (ok) {
            fs::rename(part, lockFile_, ec);
        }
    }
}

Result<void> GeminiSession::begin(Process& p, const std::string& model, const std::string& roleText, const std::string& conversation,
                                  std::vector<fs::path> folders) {
    if (config_.runParentDir.empty() || config_.runParentDir.is_relative()) {
        return fail("Gemini: there is no folder for the run");
    }
    std::error_code ec;
    fs::remove_all(p.run, ec);
    if (auto ok = privateFolder(p.run); !ok) {
        return ok;
    }
    p.mark = newRunMark();
    {
        const std::lock_guard lock(agentsMutex_);
        marks_.push_back(p.mark);
    }
    saveMarks();
    if (!watch_.add(config_.relayExecutable, p.mark)) {
        return fail("Gemini was not started: AV Gen could not make sure that it ends when AV Gen does");
    }
    api::AttachOptions ao;
    ao.parentDir = config_.runParentDir;
    ao.session = session_;
    ao.hook = [this, &p](const api::AttachCall& call, api::AttachReply reply) { onCall(p, call, std::move(reply)); };
    ao.offerProjectLifecycle = config_.offerProjectLifecycle && p.id.empty();
    ao.offered = config_.offered;
    auto endpoint = api::AttachEndpoint::start(std::move(ao));
    if (!endpoint) {
        return std::unexpected(endpoint.error());
    }
    p.endpoint = std::move(*endpoint);
    auto ticket = p.endpoint->issueTicket(p.role);
    if (!ticket) {
        return std::unexpected(ticket.error());
    }
    GeminiLaunchConfig c;
    c.executable = config_.executable;
    c.signer = config_.signer;
    c.claudeToo = config_.claudeToo;
    c.home = config_.home;
    c.runDir = p.run;
    c.projectDir = config_.projectDir;
    c.readableFolders = std::move(folders);
    c.closed = config_.closed;
    c.model = model;
    c.roleText = roleText;
    c.helper = config_.relayExecutable;
    c.relayArguments = config_.relayArguments;
    c.socket = p.endpoint->socketPath();
    c.server = p.role == kOrchestratorRole ? std::string(kGeminiMcpServer) : fmt::format("{}-{}", kGeminiMcpServer, p.role);
    c.ticket = std::move(*ticket);
    c.conversation = conversation;
    c.extraEnvironment = config_.extraEnvironment;
    c.mark = p.mark;
    c.checkTimeout = config_.checkTimeout;
    auto launch = GeminiLaunch::prepare(std::move(c));
    if (!launch) {
        return std::unexpected(launch.error());
    }
    p.launch = std::move(*launch);
    if (p.stopped.load()) {
        return fail("it was stopped");
    }
    auto child = p.launch->start();
    if (!child) {
        return std::unexpected(child.error());
    }
    {
        const std::lock_guard lock(p.input);
        p.in = child->in;
        (void)::fcntl(p.in, F_SETFL, ::fcntl(p.in, F_GETFL) | O_NONBLOCK);
        p.out = child->out;
        p.err = child->err;
        p.pid.store(child->pid);
    }
    if (auto r = p.endpoint->registerChild(child->pid, api::processStartTime(child->pid).value_or(0)); !r) {
        log::warn("gemini: {}", r.error().message);
    }
    log::info("gemini: started the {} on {} (pid {}){}", p.id.empty() ? "orchestrator" : p.role, model, child->pid,
              conversation.empty() ? "" : ", continuing its conversation");
    return {};
}

void GeminiSession::serve(Process& p, const std::function<void(std::string_view)>& line) {
    p.errors = std::thread([&p] {
        char chunk[4096];
        for (;;) {
            const ssize_t n = ::read(p.err, chunk, sizeof chunk);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;
            }
            const std::lock_guard lock(p.tail);
            p.stderrText.append(chunk, static_cast<std::size_t>(n));
            if (p.stderrText.size() > kStderrTail) {
                p.stderrText.erase(0, p.stderrText.size() - kStderrTail);
            }
        }
    });
    std::string buffer;
    const auto take = [&](int wait) { // false: nothing came
        pollfd fd{p.out, POLLIN, 0};
        if (::poll(&fd, 1, wait) <= 0) {
            return false;
        }
        char chunk[16384];
        const ssize_t n = ::read(p.out, chunk, sizeof chunk);
        if (n <= 0) {
            return n < 0 && errno == EINTR;
        }
        buffer.append(chunk, static_cast<std::size_t>(n));
        for (std::size_t nl = 0; (nl = buffer.find('\n')) != std::string::npos;) {
            const std::string one = buffer.substr(0, nl);
            buffer.erase(0, nl + 1);
            if (one.find_first_not_of(" \t\r") != std::string::npos) {
                line(one);
            }
        }
        return true;
    };
    int asked = 0; // to end: 1 politely, 2 not
    int status = 0;
    for (bool gone = false; !gone;) {
        const bool any = take(50);
        {
            const std::lock_guard lock(p.input);
            p.flushLocked();
            // Reaped here and nowhere else, so nothing is ever sent to a number that is somebody else's by now.
            const pid_t r = ::waitpid(p.pid.load(), &status, WNOHANG);
            gone = p.reaped = r == p.pid.load() || (r < 0 && errno == ECHILD);
        }
        if (!any && !gone) {
            // stdout at its end with the process still there: poll says so at once.
            std::this_thread::sleep_for(milliseconds{5});
        }
        const long long late = msNow() - p.endAt.load();
        if (!gone && late >= 0 && asked == 0) {
            p.signal(SIGTERM, true);
            asked = 1;
        } else if (!gone && late >= 1500 && asked == 1) {
            p.signal(SIGKILL, true);
            asked = 2;
        }
    }
    while (take(0)) {
    }
    p.exitStatus = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
    // What it started and left, wherever that went. Then the pipes are nobody's.
    if (!stopRunProcesses({p.mark, false, {}, -1})) {
        log::error("gemini: something the {} started could not be ended", p.role);
    }
    p.shutInput();
    p.errors.join();
    ::close(p.out);
    ::close(p.err);
}

void GeminiSession::clean(Process& p) {
    if (!p.mark.empty()) {
        (void)stopRunProcesses({p.mark, false, {}, -1});
        watch_.remove(p.mark);
        {
            const std::lock_guard lock(agentsMutex_);
            std::erase(marks_, p.mark);
        }
        saveMarks();
    }
    if (p.endpoint) {
        p.endpoint->stop();
    }
    std::error_code ec;
    if (!p.run.empty()) {
        fs::remove_all(p.run, ec);
    }
}

// ---- what a process says ----------------------------------------------------------------------------------------------

namespace {
// The first line. "" when it is the launch that was checked and the conversation that was asked for.
std::string firstLine(const GeminiLaunch& launch, const std::string& wanted, std::string_view line) {
    const json j = json::parse(line, nullptr, false);
    if (std::string why = launch.checkInit(j); !why.empty()) {
        return why;
    }
    return wanted.empty() || j.value("conversation_id", std::string{}) == wanted ? std::string{} : "it is another conversation";
}
} // namespace

Interruption GeminiSession::whyFailed(Process& p) {
    Interruption why = Interruption::None;
    for (int i = 0; i < 30 && (why = geminiFailure(p.errorText())) == Interruption::None; ++i) {
        std::this_thread::sleep_for(milliseconds{10}); // stderr comes on its own
    }
    if (why == Interruption::SignIn || p.stopped.load()) {
        return why;
    }
    if (const auto said = p.launch->usage(); said) {
        if (auto info = geminiUsage(*said)) {
            if (why == Interruption::UsageLimit) {
                info->status = "rejected";
                info->raw["status"] = "rejected";
            }
            why = info->rejected() ? Interruption::UsageLimit : why;
            if (config_.onUsage) {
                config_.onUsage(*info);
            }
        }
    }
    // agy's words for a sign-in that ran out have not been seen, so it is asked.
    return why == Interruption::None && p.launch->signedOut() ? Interruption::SignIn : why;
}

void GeminiSession::askUsage(const Process& p, bool failed) {
    if (!config_.onUsage || failed || Clock::now() - usageAsked_ < kUsageEvery) {
        return;
    }
    usageAsked_ = Clock::now();
    if (usageThread_.joinable()) {
        usageThread_.join();
    }
    usageThread_ = std::thread([launch = *p.launch, told = config_.onUsage] {
        if (const auto said = launch.usage(); said) {
            if (const auto info = geminiUsage(*said)) {
                told(*info);
            }
        }
    });
}

void GeminiSession::readMain(Process& p, std::string_view line) {
    if (!p.failure.empty()) {
        return;
    }
    if (!p.admitted.load()) {
        if (const std::string why = firstLine(*p.launch, p.wanted, line); !why.empty()) {
            log::warn("gemini: stopped at its first line; {}", why);
            // This thread also ends it, so nothing that takes time is done here.
            p.failure = geminiSaid(kGeminiRefused, config_.claudeToo);
            p.refused = true;
            p.shutInput();
            p.end(milliseconds{0});
            return;
        }
        p.admitted.store(true);
    }
    for (StreamEvent& e : p.reader.read(line)) {
        p.weigh(e);
        if (e.kind == StreamKind::Invalid) {
            log::debug("gemini: a line that could not be read");
            continue;
        }
        if (e.kind == StreamKind::Init) {
            const std::lock_guard lock(mutex_);
            said_ = e.sessionId;
        }
        if (e.kind == StreamKind::UserMessage || e.kind == StreamKind::Result) {
            const std::string& message = e.kind == StreamKind::UserMessage     ? e.uuid
                                         : e.userMessageUuids.empty() ? e.uuid : e.userMessageUuids.front();
            // agy answers one message at a time: a turn has read its own message and no report that waits behind it.
            e.originKind = "human";
            const std::lock_guard lock(agentsMutex_);
            if (const auto r = reports_.find(message); r != reports_.end()) {
                e.originKind = "task-notification";
                e.originRunId = r->second;
            }
        }
        if (e.kind == StreamKind::UserMessage) {
            p.turnsOpen = 1;
        }
        if (e.kind == StreamKind::Result) {
            p.turnsOpen = 0;
            const bool interrupted = e.subtype == "interrupted" || p.stopped.load();
            if (!interrupted && !e.isError && e.resultText.empty() && !e.permissionDenials.empty()) {
                e.isError = true;
                e.resultText = kDeniedWords;
            } else if (e.isError && !interrupted) {
                const Interruption why = whyFailed(p);
                if (why != Interruption::None) {
                    e.apiErrorStatus = why == Interruption::UsageLimit ? 429 : 401;
                    e.resultText = why == Interruption::UsageLimit ? kLimitWords : kSignInWords;
                } else if (e.resultText.empty()) {
                    e.resultText = "Antigravity CLI reported an error";
                }
            }
            askUsage(p, e.isError);
        }
        tell(std::move(e));
    }
}

// ---- agents -----------------------------------------------------------------------------------------------------------

void GeminiSession::onCall(Process& p, const api::AttachCall& call, api::AttachReply reply) {
    if (!p.admitted.load()) {
        reply(refusal("this session has not been checked yet", "stop"));
        return;
    }
    if (isAgentTool(call.tool)) {
        if (!p.id.empty() || config_.agents.empty()) {
            reply(refusal("agents cannot be started here", "do the work yourself"));
            return;
        }
        agentCall(call, reply);
        return;
    }
    if (p.id.empty()) {
        hook_(call, std::move(reply));
        return;
    }
    // Whose call it is comes from the connection it came on. The ledger is told as Claude Code's stream would tell it.
    api::AttachCall own = call;
    static std::atomic<std::uint64_t> counter{0};
    own.toolUseId = fmt::format("{}:{}", p.id, ++counter);
    if (config_.ledger) {
        StreamEvent e;
        e.kind = StreamKind::Assistant;
        e.parentToolUseId = p.id;
        e.toolUses.push_back(StreamToolUse{own.toolUseId, call.tool, json::object()});
        config_.ledger->observe(e);
    }
    hook_(own, std::move(reply));
}

void GeminiSession::agentCall(const api::AttachCall& call, const api::AttachReply& reply) {
    if (call.tool == kAgentListTool) {
        json list = json::array();
        const std::lock_guard lock(agentsMutex_);
        for (const auto& a : agents_) {
            list.push_back(a->toJson());
        }
        reply(answer(json{{"agents", std::move(list)}}, fmt::format("{} agents", agents_.size())));
        return;
    }
    if (call.tool == kAgentStopTool) {
        const std::string id = argument(call.arguments, "agent");
        std::shared_ptr<Process> found;
        {
            const std::lock_guard lock(agentsMutex_);
            for (const auto& a : agents_) {
                if (a->id == id) {
                    found = a;
                }
            }
        }
        if (!found) {
            reply(refusal("there is no agent with that id", "agent.list has their ids"));
            return;
        }
        if (!found->over.load()) {
            found->stopped.store(true);
            found->shutInput();
            found->end(milliseconds{0});
        }
        json said = found->toJson();
        said["state"] = found->stopped.load() ? "stopped" : found->state();
        reply(answer(std::move(said), "stopped"));
        return;
    }
    const std::string name = argument(call.arguments, "role");
    const auto role = std::find_if(config_.agents.begin(), config_.agents.end(), [&](const AgentRole& r) { return r.name == name; });
    const std::string brief = argument(call.arguments, "prompt");
    if (role == config_.agents.end() || brief.empty()) {
        reply(refusal(role == config_.agents.end() ? "there is no such agent in this session" : "an agent needs a brief",
                      "use one of the roles you were told about, with a prompt"));
        return;
    }
    auto p = std::make_shared<Process>();
    joinAgents(false);
    {
        const std::lock_guard lock(agentsMutex_);
        const auto working = std::count_if(agents_.begin(), agents_.end(), [](const auto& a) { return !a->over.load(); });
        const int most = std::clamp(config_.maxConcurrentAgents, 1, kGeminiAgentsAtOnceMax);
        if (!accepting_) {
            reply(refusal("the request is ending", "stop"));
            return;
        }
        if (working >= most) {
            reply(refusal(fmt::format("{} agents work already, which is the most at once", working), "wait until one has ended; do not try again before"));
            return;
        }
        p->id = fmt::format("agent-{}-{}", ++nextAgent_, newClaudeSessionId().substr(0, 8));
        p->role = role->name;
        p->description = argument(call.arguments, "description");
        p->brief = brief;
        p->run = folder_ / p->id;
        agents_.push_back(p); // its place is taken from here on
        p->thread = std::thread([this, p, role = *role, reply] { runAgent(p, role, reply); });
    }
}

void GeminiSession::readAgent(Process& p, std::string_view line) {
    if (!p.failure.empty()) {
        return;
    }
    if (!p.admitted.load()) {
        if (const std::string why = firstLine(*p.launch, {}, line); !why.empty()) {
            p.failure = "it did not start as it was checked: " + why;
            p.shutInput();
            p.end(milliseconds{0});
            return;
        }
        p.admitted.store(true);
    }
    for (StreamEvent& e : p.reader.read(line)) {
        p.weigh(e);
        if (e.kind == StreamKind::Assistant) {
            e.parentToolUseId = p.id;
            e.messageId = p.id + "/" + e.messageId;
            e.userMessageUuids.clear();
            e.sessionId.clear();
            p.calls += static_cast<int>(e.toolUses.size());
            tell(std::move(e));
        } else if (e.kind == StreamKind::Result) {
            p.spent = e.usage;
            if (!e.isError && !e.resultText.empty()) {
                p.answered = true;
                p.report = e.resultText;
            } else if (!p.stopped.load()) {
                p.failure = !e.isError                    ? (e.permissionDenials.empty() ? "it ended without a report" : kDeniedWords)
                            : e.resultText.empty() ? "Antigravity CLI reported an error"
                                                   : e.resultText;
                if (e.isError) {
                    const Interruption why = whyFailed(p);
                    p.limited = why == Interruption::UsageLimit;
                    p.failure = p.limited ? kLimitWords : why == Interruption::SignIn ? kSignInWords : p.failure;
                }
            }
            p.shutInput(); // one brief, one report
            p.end(milliseconds{2000});
        }
    }
}

void GeminiSession::runAgent(const std::shared_ptr<Process>& shared, const AgentRole& role, const api::AttachReply& reply) {
    Process& p = *shared;
    // Art and the reviewer read the project and nothing the person listed besides it.
    std::vector<fs::path> folders;
    if (role.name == "engine") {
        folders = config_.readableFolders;
    }
    if (role.name != kReviewerRole && !config_.skillsDir.empty()) {
        folders.push_back(config_.skillsDir);
    }
    auto started = begin(p, role.model, role.prompt, {}, std::move(folders));
    if (!started) {
        clean(p);
        p.failure = started.error().message;
        p.over.store(true);
        reply(refusal(fmt::format("the agent did not start: {}", p.failure), "do the work yourself, or tell the person"));
        return;
    }
    StreamEvent begins;
    begins.kind = StreamKind::Task;
    begins.subtype = "task_started";
    begins.taskType = "local_agent";
    begins.taskToolUseId = begins.taskId = begins.taskRunId = p.id;
    begins.taskAgent = p.role;
    begins.taskDescription = p.description;
    begins.taskBackground = true;
    tell(std::move(begins));
    tellRunning();
    if (!write(p, p.brief, newClaudeSessionId())) {
        p.end(milliseconds{0});
    }
    reply(answer(p.toJson(), "started"));
    serve(p, [&](std::string_view line) { readAgent(p, line); });
    if (!p.answered && p.failure.empty() && !p.stopped.load()) {
        const Interruption why = whyFailed(p);
        p.limited = why == Interruption::UsageLimit;
        p.failure = p.limited ? kLimitWords : why == Interruption::SignIn ? kSignInWords : "it stopped before it had finished";
    }
    clean(p);
    p.over.store(true);
    if (p.stopped.load()) {
        tellRunning(); // the list without it: it ended, and no report is to come
        return;
    }
    if (p.limited) {
        StreamEvent e;
        e.kind = StreamKind::Assistant;
        e.parentToolUseId = p.id;
        e.error = "rate_limit";
        tell(std::move(e));
    }
    StreamEvent ends;
    ends.kind = StreamKind::Task;
    ends.subtype = "task_notification";
    ends.taskToolUseId = ends.taskId = ends.taskRunId = p.id;
    ends.taskStatus = p.answered ? "completed" : "failed";
    ends.taskSummary = p.answered ? p.report : p.failure;
    ends.taskTotalTokens = p.spent.context() + p.spent.outputTokens;
    ends.taskToolUses = static_cast<std::uint64_t>(p.calls);
    tell(std::move(ends));
    tellRunning();
    std::shared_ptr<Process> orchestrator;
    {
        const std::lock_guard lock(mainMutex_);
        orchestrator = main_;
    }
    const std::string message = newClaudeSessionId();
    {
        const std::lock_guard lock(agentsMutex_);
        reports_[message] = p.id;
    }
    if (orchestrator) {
        (void)write(*orchestrator,
                    fmt::format("Report from the {} agent \"{}\" ({}), which {}. AV Gen passes it on; the person did not write it.\n\n{}",
                                p.role, p.description, p.id, p.answered ? "has finished" : "failed", p.answered ? p.report : p.failure),
                    message);
    }
}

void GeminiSession::endAgents() {
    const std::lock_guard lock(agentsMutex_);
    for (const auto& a : agents_) {
        if (!a->over.load()) {
            a->stopped.store(true);
            a->shutInput();
            a->end(milliseconds{0});
        }
    }
}

void GeminiSession::joinAgents(bool all) {
    std::vector<std::shared_ptr<Process>> list;
    {
        const std::lock_guard lock(agentsMutex_);
        list = agents_;
    }
    for (const auto& a : list) {
        // The thread's last steps after `over` are short, but a report goes to the engine's queue only: never waits for this one.
        if ((all || a->over.load()) && a->thread.joinable()) {
            a->thread.join();
        }
    }
}

// ---- ending -----------------------------------------------------------------------------------------------------------

void GeminiSession::interrupt() {
    {
        const std::lock_guard lock(agentsMutex_);
        accepting_ = false;
    }
    endAgents();
    const std::lock_guard lock(mainMutex_);
    if (main_ && !main_->over.load()) {
        main_->stopped.store(true);
        main_->signal(SIGINT, false);
        main_->end(milliseconds{5000}); // agy leaves by itself after an interrupt; this is for one that does not
    }
}

void GeminiSession::closeInput() {
    const std::lock_guard lock(mainMutex_);
    if (main_) {
        main_->shutInput();
    }
}

void GeminiSession::closeInputThenEnd(milliseconds grace) {
    {
        const std::lock_guard lock(agentsMutex_);
        accepting_ = false;
    }
    endAgents();
    const std::lock_guard lock(mainMutex_);
    if (main_ && !main_->over.load()) {
        main_->shutInput();
        main_->end(grace);
    }
}

void GeminiSession::reapMain() {
    std::shared_ptr<Process> p;
    {
        const std::lock_guard lock(mainMutex_);
        p = std::move(main_);
    }
    if (p && p->thread.joinable()) {
        p->thread.join();
    }
    if (usageThread_.joinable()) {
        usageThread_.join();
    }
}

void GeminiSession::stop() {
    bool interrupted = false;
    {
        const std::lock_guard lock(mainMutex_);
        interrupted = main_ && main_->stopped.load();
    }
    closeInputThenEnd(interrupted ? milliseconds{0} : config_.stopGrace);
    reapMain();
    joinAgents(true);
    const std::lock_guard lock(agentsMutex_);
    agents_.clear();
}

} // namespace avgen::ai
