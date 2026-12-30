#include "api/attach_endpoint.hpp"

#include "api/jsonrpc_server.hpp"
#include "api/session.hpp"
#include "core/log.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <list>
#include <mutex>
#include <sstream>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/proc_info.h>
#endif

namespace avgen::api {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

constexpr std::size_t kTicketHexLength = 64; // 32 bytes of entropy
constexpr std::size_t kMaxTicketLine = 256;
constexpr int kMaxAncestry = 256; // parents walked before giving up

constexpr std::string_view kNeverOffered[] = {
    "project.create", "project.open", "project.close", "project.save", "project.save_as", "project.export",
};

// The tools whose offer is the role policy's to make (`AttachOptions::offered`), not refused outright.
constexpr bool isRoleScoped(std::string_view tool) { return tool == "project.save" || tool == "project.export"; }

void setCloexec(int fd) {
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void setNoSigpipe([[maybe_unused]] int fd) {
#if defined(SO_NOSIGPIPE)
    const int on = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
}

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0; // SO_NOSIGPIPE is set on every socket here
#endif

bool sendAll(int fd, std::string_view bytes, bool socket) {
    std::size_t done = 0;
    while (done < bytes.size()) {
        const ssize_t n = socket ? ::send(fd, bytes.data() + done, bytes.size() - done, kSendFlags)
                                 : ::write(fd, bytes.data() + done, bytes.size() - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

// The peer's effective uid and pid, or nothing when the platform cannot say.
struct PeerCredentials {
    uid_t uid = 0;
    pid_t pid = 0;
};

std::optional<PeerCredentials> peerCredentials(int fd) {
#if defined(__APPLE__)
    PeerCredentials c;
    gid_t gid = 0;
    if (::getpeereid(fd, &c.uid, &gid) != 0) {
        return std::nullopt;
    }
    socklen_t len = sizeof c.pid;
    if (::getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &c.pid, &len) != 0 || c.pid <= 0) {
        return std::nullopt;
    }
    return c;
#elif defined(__linux__)
    struct ucred cred{};
    socklen_t len = sizeof cred;
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || cred.pid <= 0) {
        return std::nullopt;
    }
    return PeerCredentials{cred.uid, cred.pid};
#else
    (void)fd;
    return std::nullopt;
#endif
}

constexpr bool kHavePeerCredentials =
#if defined(__APPLE__) || defined(__linux__)
    true;
#else
    false;
#endif

struct ProcessInfo {
    pid_t parent = 0;
    ProcessStartTime start = 0;
};

// A live (not zombie) process's parent and start time.
std::optional<ProcessInfo> processInfo(pid_t pid) {
    if (pid <= 0) {
        return std::nullopt;
    }
#if defined(__APPLE__)
    struct proc_bsdinfo info{};
    const int n = ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, static_cast<int>(sizeof info));
    if (n != static_cast<int>(sizeof info)) {
        return std::nullopt;
    }
    constexpr std::uint32_t kZombie = 5; // SZOMB, <sys/proc.h>
    if (info.pbi_status == kZombie) {
        return std::nullopt;
    }
    return ProcessInfo{static_cast<pid_t>(info.pbi_ppid),
                       static_cast<ProcessStartTime>(info.pbi_start_tvsec) * 1'000'000u +
                           static_cast<ProcessStartTime>(info.pbi_start_tvusec)};
#elif defined(__linux__)
    std::ifstream in(fmt::format("/proc/{}/stat", static_cast<long long>(pid)));
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::size_t close = text.rfind(')');
    if (close == std::string::npos) {
        return std::nullopt;
    }
    std::istringstream fields(text.substr(close + 1));
    std::vector<std::string> f;
    for (std::string t; fields >> t;) {
        f.push_back(std::move(t));
    }
    // After the command: state(3) ppid(4) ... starttime(22).
    if (f.size() < 20 || f[0] == "Z" || f[0] == "X") {
        return std::nullopt;
    }
    return ProcessInfo{static_cast<pid_t>(std::stol(f[1])), static_cast<ProcessStartTime>(std::stoull(f[19]))};
#else
    return std::nullopt;
#endif
}

bool validRole(const std::string& role) {
    if (role.empty() || role.size() > 32 || role.front() == '-') {
        return false;
    }
    return std::all_of(role.begin(), role.end(),
                       [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

Result<std::string> mintTicket() {
    std::array<unsigned char, kTicketHexLength / 2> bytes{};
    if (::getentropy(bytes.data(), bytes.size()) != 0) {
        return fail("attach: no entropy for a ticket: {}", std::strerror(errno));
    }
    std::string hex;
    hex.reserve(kTicketHexLength);
    for (const unsigned char b : bytes) {
        hex += fmt::format("{:02x}", b);
    }
    return hex;
}

// Equal in time independent of where they differ. `expected` always has kTicketHexLength characters.
bool ticketEquals(std::string_view given, std::string_view expected) {
    unsigned char diff = given.size() == expected.size() ? 0 : 1;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const unsigned char g = i < given.size() ? static_cast<unsigned char>(given[i]) : 0;
        diff |= static_cast<unsigned char>(g ^ static_cast<unsigned char>(expected[i]));
    }
    return diff == 0;
}

// The first line, at most kMaxTicketLine bytes, read one byte at a time so nothing past it is consumed (the
// protocol server reads the rest). Empty on timeout, end of input or an over-long line.
std::optional<std::string> readTicketLine(int fd, std::chrono::steady_clock::time_point deadline) {
    std::string line;
    while (line.size() <= kMaxTicketLine) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            return std::nullopt;
        }
        pollfd p{fd, POLLIN, 0};
        const int r = ::poll(&p, 1, static_cast<int>(left.count()));
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            return std::nullopt;
        }
        char c = 0;
        const ssize_t n = ::recv(fd, &c, 1, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return std::nullopt;
        }
        if (c == '\n') {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            return line;
        }
        line += c;
    }
    return std::nullopt;
}

} // namespace

bool attachOffersTool(std::string_view tool, bool lifecycle) {
    if (tool.starts_with("transaction.") || tool == kPerformanceModeSetter || tool == kPersonCreativeDirectionTool) {
        return false; // ADR-3203: the person's own writing is never an agent's tool, lifecycle or not
    }
    if (lifecycle) {
        return true;
    }
    return std::find(std::begin(kNeverOffered), std::end(kNeverOffered), tool) == std::end(kNeverOffered);
}

std::optional<ProcessStartTime> processStartTime(pid_t pid) {
    if (auto info = processInfo(pid)) {
        return info->start;
    }
    return std::nullopt;
}

std::optional<pid_t> parentProcess(pid_t pid) {
    if (auto info = processInfo(pid)) {
        return info->parent;
    }
    return std::nullopt;
}

const char* attachEventKindName(AttachEvent::Kind kind) {
    switch (kind) {
    case AttachEvent::Kind::Attached: return "attached";
    case AttachEvent::Kind::Refused: return "refused";
    case AttachEvent::Kind::Detached: return "detached";
    case AttachEvent::Kind::ChildExited: return "child-exited";
    case AttachEvent::Kind::Stopped: return "stopped";
    }
    return "refused";
}

// ---- the endpoint ------------------------------------------------------------------------------------------------

struct AttachEndpoint::State {
    struct Ticket {
        std::string role;
        std::string secret;
        bool connected = false;
    };
    struct Connection {
        int fd = -1;
        std::thread thread;
        std::atomic<bool> finished{false};
        ai::CancelToken cancel;
    };

    AttachOptions options;
    fs::path runDir;
    fs::path socketPath;
    int listenFd = -1;
    int wake[2] = {-1, -1};
    std::thread acceptThread;
    std::atomic<bool> stopping{false};
    std::mutex stopMutex; // serialises stop()

    mutable std::mutex mutex; // everything below
    mutable std::condition_variable changed;
    std::vector<Ticket> tickets;
    std::optional<pid_t> child;
    ProcessStartTime childStart = 0;
    std::vector<AttachEvent> events;
    bool stopped = false;

    std::list<std::unique_ptr<Connection>> connections; // accept thread only

    void record(AttachEvent::Kind kind, std::string role, std::string reason) {
        if (kind == AttachEvent::Kind::Refused) {
            log::warn("attach: a connection was refused ({}{})", reason, role.empty() ? "" : ", role " + role);
        } else {
            log::info("attach: {}{}", attachEventKindName(kind), role.empty() ? "" : " " + role);
        }
        {
            const std::lock_guard lock(mutex);
            events.push_back(AttachEvent{kind, std::move(role), std::move(reason)});
        }
        changed.notify_all();
    }

    bool childGone() {
        std::optional<pid_t> pid;
        ProcessStartTime start = 0;
        {
            const std::lock_guard lock(mutex);
            pid = child;
            start = childStart;
        }
        if (!pid) {
            return false;
        }
        const auto now = processStartTime(*pid);
        return !now || *now != start;
    }

    void acceptLoop() {
        const auto interval = std::max(options.childPollInterval, std::chrono::milliseconds{1});
        auto nextCheck = std::chrono::steady_clock::now() + interval;
        while (!stopping.load(std::memory_order_acquire)) {
            pollfd fds[2] = {{listenFd, POLLIN, 0}, {wake[0], POLLIN, 0}};
            const auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(nextCheck - std::chrono::steady_clock::now());
            const int n = ::poll(fds, 2, static_cast<int>(std::clamp<long long>(wait.count(), 0, interval.count())));
            reapFinished();
            if (stopping.load(std::memory_order_acquire)) {
                break;
            }
            // The child is checked on its own schedule, not on every accept.
            if (std::chrono::steady_clock::now() >= nextCheck) {
                nextCheck = std::chrono::steady_clock::now() + interval;
                if (childGone()) {
                    record(AttachEvent::Kind::ChildExited, {}, {});
                    break;
                }
            }
            if (n > 0 && (fds[0].revents & POLLIN) != 0) {
                const int fd = ::accept(listenFd, nullptr, nullptr);
                if (fd < 0) {
                    continue;
                }
                setCloexec(fd);
                setNoSigpipe(fd);
                auto conn = std::make_unique<Connection>();
                conn->fd = fd;
                Connection* c = conn.get();
                conn->thread = std::thread([this, c] {
                    handle(*c);
                    c->finished.store(true, std::memory_order_release);
                });
                connections.push_back(std::move(conn));
            }
        }
        teardown();
    }

    void reapFinished() {
        for (auto it = connections.begin(); it != connections.end();) {
            if ((*it)->finished.load(std::memory_order_acquire)) {
                (*it)->thread.join();
                ::close((*it)->fd);
                it = connections.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Accept thread, once: no new connection, every connection closed, the socket and the run folder removed.
    void teardown() {
        stopping.store(true, std::memory_order_release);
        changed.notify_all(); // a handshake waiting for registerChild
        if (listenFd >= 0) {
            ::close(listenFd);
            listenFd = -1;
        }
        std::error_code ec;
        fs::remove(socketPath, ec);
        for (auto& c : connections) {
            c->cancel.cancel();               // releases a reader waiting for the host, and the calls in the hook
            ::shutdown(c->fd, SHUT_RDWR);     // ends its read
        }
        for (auto& c : connections) {
            c->thread.join();
            ::close(c->fd);
        }
        connections.clear();
        fs::remove_all(runDir, ec);
        if (ec) {
            log::warn("attach: could not remove the run folder {}: {}", runDir.string(), ec.message());
        }
        {
            const std::lock_guard lock(mutex);
            stopped = true;
        }
        record(AttachEvent::Kind::Stopped, {}, {});
    }

    void refuse(Connection& c, std::string reason, std::string role = {}) {
        const std::string line =
            json{{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", json{{"code", -32001}, {"message", "attach refused"}}}}
                .dump() +
            "\n";
        (void)sendAll(c.fd, line, true);
        ::shutdown(c.fd, SHUT_RDWR);
        record(AttachEvent::Kind::Refused, std::move(role), std::move(reason));
    }

    // Is `peer` the child, or one of its descendants?
    static bool descends(pid_t peer, pid_t child) {
        pid_t p = peer;
        for (int i = 0; i < kMaxAncestry && p > 1; ++i) {
            if (p == child) {
                return true;
            }
            const auto parent = parentProcess(p);
            if (!parent || *parent == p) {
                return false;
            }
            p = *parent;
        }
        return false;
    }

    void handle(Connection& c) {
        const auto deadline = std::chrono::steady_clock::now() + options.handshakeTimeout;
        // 1. The peer: this user, descended from the registered child, which is still the process we spawned.
        const auto peer = peerCredentials(c.fd);
        if (!peer || peer->uid != ::geteuid()) {
            refuse(c, "uid");
            return;
        }
        pid_t childPid = 0;
        ProcessStartTime start = 0;
        {
            std::unique_lock lock(mutex);
            changed.wait_until(lock, deadline, [&] { return child.has_value() || stopping.load(); });
            if (stopping.load()) {
                lock.unlock();
                refuse(c, "stopping");
                return;
            }
            if (!child) {
                lock.unlock();
                refuse(c, "no-child");
                return;
            }
            childPid = *child;
            start = childStart;
        }
        if (const auto now = processStartTime(childPid); !now || *now != start) {
            refuse(c, "child-start-time");
            return;
        }
        if (!descends(peer->pid, childPid)) {
            refuse(c, "not-descendant");
            return;
        }
        // 2. The ticket, which names the role.
        const auto line = readTicketLine(c.fd, deadline);
        if (!line || line->empty()) {
            refuse(c, "no-ticket");
            return;
        }
        std::string role;
        {
            std::unique_lock lock(mutex);
            Ticket* match = nullptr;
            for (Ticket& t : tickets) { // every ticket compared, so the time says nothing about which matched
                if (ticketEquals(*line, t.secret)) {
                    match = &t;
                }
            }
            if (match == nullptr) {
                lock.unlock();
                refuse(c, "bad-ticket");
                return;
            }
            // ADR-2413: a role's ticket is reusable (an agent's inline MCP server starts a new relay for each delegation),
            // but one connection at a time. The relay of the delegation that just ended is a dying process whose socket
            // close may be seen a moment after the next one connects, so a connection for a role still marked connected
            // waits (within the handshake deadline) for the close to be seen. The peer checks above are the real guard.
            changed.wait_until(lock, deadline, [&] { return !match->connected || stopping.load(); });
            if (stopping.load()) {
                lock.unlock();
                refuse(c, "stopping");
                return;
            }
            if (match->connected) {
                const std::string r = match->role;
                lock.unlock();
                refuse(c, "role-connected", r);
                return;
            }
            match->connected = true;
            role = match->role;
        }
        record(AttachEvent::Kind::Attached, role, {});
        // 3. MCP over the assistant's session, filtered for the role, calls through the hook.
        ProtocolServerOptions po;
        po.protocol = ServeProtocol::Mcp;
        po.closeSessionAtEnd = false;
        po.forwardLog = false;
        po.jobNotifications = false;
        po.identifyClient = false;
        po.socket = true;
        po.role = role;
        po.offered = [role, narrow = options.offered, lifecycle = options.offerProjectLifecycle](std::string_view tool) {
            // `project.save` (ADR-3157) and `project.export` (ADR-3413) are the role policy's to hand out: with no policy to ask,
            // nobody is offered them.
            if (isRoleScoped(tool) && !lifecycle) {
                return narrow && narrow(role, tool);
            }
            return attachOffersTool(tool, lifecycle) && (!narrow || narrow(role, tool));
        };
        po.callHook = options.hook;
        po.connectionCancel = c.cancel;
        {
            ProtocolServer server(*options.session, c.fd, c.fd, std::move(po));
            server.start();
            server.join();
        }
        {
            const std::lock_guard lock(mutex);
            for (Ticket& t : tickets) {
                if (t.role == role) {
                    t.connected = false; // the ticket is reusable (ADR-2413): the next connection for the role may attach
                }
            }
        }
        changed.notify_all(); // a connection waiting for this role to free
        record(AttachEvent::Kind::Detached, role, {});
    }
};

AttachEndpoint::AttachEndpoint(std::shared_ptr<State> state) : state_(std::move(state)) {}

AttachEndpoint::~AttachEndpoint() { stop(); }

std::filesystem::path attachParentDir(const std::filesystem::path& preferred) {
    // The socket `start` makes: <parent>/avgen-attach-XXXXXX/s, with its terminating byte.
    const bool fits = (preferred / "avgen-attach-XXXXXX" / "s").native().size() < sizeof(sockaddr_un::sun_path);
    return fits ? preferred : std::filesystem::path("/tmp");
}

Result<std::unique_ptr<AttachEndpoint>> AttachEndpoint::start(AttachOptions options) {
    if (!kHavePeerCredentials) {
        return fail("attach: this platform cannot name a socket's peer");
    }
    if (options.session == nullptr) {
        return fail("attach: no session to serve");
    }
    std::error_code ec;
    if (options.parentDir.empty() || options.parentDir.is_relative() || !fs::is_directory(options.parentDir, ec)) {
        return fail("attach: the parent folder '{}' is not an absolute directory", options.parentDir.string());
    }
    std::string templ = (options.parentDir / "avgen-attach-XXXXXX").string();
    if (::mkdtemp(templ.data()) == nullptr) {
        return fail("attach: cannot make a run folder in '{}': {}", options.parentDir.string(), std::strerror(errno));
    }
    auto state = std::make_shared<State>();
    state->runDir = fs::path(templ);
    state->socketPath = state->runDir / "s";
    const auto abandon = [&](std::string message) -> Result<std::unique_ptr<AttachEndpoint>> {
        if (state->listenFd >= 0) {
            ::close(state->listenFd);
        }
        for (int fd : state->wake) {
            if (fd >= 0) {
                ::close(fd);
            }
        }
        std::error_code e;
        fs::remove_all(state->runDir, e);
        return fail(std::move(message));
    };
    // mkdtemp makes it 0700; say so explicitly and check it is ours.
    if (::chmod(state->runDir.c_str(), 0700) != 0) {
        return abandon(fmt::format("attach: cannot set the run folder's mode: {}", std::strerror(errno)));
    }
    struct stat st{};
    if (::lstat(state->runDir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() ||
        (st.st_mode & 077) != 0) {
        return abandon("attach: the run folder is not a private directory of this user");
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (state->socketPath.native().size() >= sizeof addr.sun_path) {
        return abandon(fmt::format("attach: the socket path '{}' is longer than AF_UNIX allows ({} bytes)",
                                   state->socketPath.string(), sizeof addr.sun_path - 1));
    }
    std::memcpy(addr.sun_path, state->socketPath.c_str(), state->socketPath.native().size() + 1);
    state->listenFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (state->listenFd < 0) {
        return abandon(fmt::format("attach: socket: {}", std::strerror(errno)));
    }
    setCloexec(state->listenFd); // never inherited by the child Studio spawns
    if (::bind(state->listenFd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
        return abandon(fmt::format("attach: bind '{}': {}", state->socketPath.string(), std::strerror(errno)));
    }
    (void)::chmod(state->socketPath.c_str(), 0600);
    if (::listen(state->listenFd, 8) != 0) {
        return abandon(fmt::format("attach: listen: {}", std::strerror(errno)));
    }
    if (::pipe(state->wake) != 0) {
        state->wake[0] = state->wake[1] = -1;
        return abandon(fmt::format("attach: pipe: {}", std::strerror(errno)));
    }
    setCloexec(state->wake[0]);
    setCloexec(state->wake[1]);
    state->options = std::move(options);
    State* s = state.get();
    state->acceptThread = std::thread([s] { s->acceptLoop(); });
    log::info("attach: listening at {}", state->socketPath.string());
    return std::unique_ptr<AttachEndpoint>(new AttachEndpoint(std::move(state)));
}

const fs::path& AttachEndpoint::runDir() const { return state_->runDir; }
const fs::path& AttachEndpoint::socketPath() const { return state_->socketPath; }

Result<std::string> AttachEndpoint::issueTicket(const std::string& role) {
    if (!validRole(role)) {
        return fail("attach: '{}' is not a role name (lowercase letters, digits and '-', at most 32)", role);
    }
    auto secret = mintTicket();
    if (!secret) {
        return std::unexpected(secret.error());
    }
    const std::lock_guard lock(state_->mutex);
    if (state_->stopped || state_->stopping.load()) {
        return fail("attach: the endpoint has stopped");
    }
    for (const State::Ticket& t : state_->tickets) {
        if (t.role == role) {
            return fail("attach: role '{}' already has its ticket", role);
        }
    }
    state_->tickets.push_back(State::Ticket{role, *secret});
    return *secret;
}

Result<void> AttachEndpoint::registerChild(pid_t pid, ProcessStartTime startTime) {
    if (pid <= 1) {
        return fail("attach: {} is not a child process", static_cast<long long>(pid));
    }
    {
        const std::lock_guard lock(state_->mutex);
        if (state_->stopped || state_->stopping.load()) {
            return fail("attach: the endpoint has stopped");
        }
        if (state_->child) {
            return fail("attach: a child is already registered (pid {})", static_cast<long long>(*state_->child));
        }
        state_->child = pid;
        state_->childStart = startTime;
    }
    state_->changed.notify_all();
    return {};
}

void AttachEndpoint::stop() {
    const std::lock_guard lock(state_->stopMutex);
    state_->stopping.store(true, std::memory_order_release);
    state_->changed.notify_all();
    if (state_->wake[1] >= 0) {
        const char b = 1;
        (void)::write(state_->wake[1], &b, 1);
    }
    if (state_->acceptThread.joinable()) {
        state_->acceptThread.join();
    }
    for (int& fd : state_->wake) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
}

bool AttachEndpoint::running() const {
    const std::lock_guard lock(state_->mutex);
    return !state_->stopped;
}

std::vector<AttachEvent> AttachEndpoint::events() const {
    const std::lock_guard lock(state_->mutex);
    return state_->events;
}

bool AttachEndpoint::waitForEvents(std::size_t count, std::chrono::milliseconds timeout) const {
    std::unique_lock lock(state_->mutex);
    return state_->changed.wait_for(lock, timeout, [&] { return state_->events.size() >= count; });
}

std::vector<std::string> AttachEndpoint::attachedRoles() const {
    const std::lock_guard lock(state_->mutex);
    std::vector<std::string> out;
    for (const State::Ticket& t : state_->tickets) {
        if (t.connected) {
            out.push_back(t.role);
        }
    }
    return out;
}

} // namespace avgen::api
