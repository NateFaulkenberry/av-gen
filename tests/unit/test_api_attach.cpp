// ADR-2321 (U-17): the attach endpoint -- the AF_UNIX socket a Claude Code child reaches Studio's assistant session
// through -- and its relay, `avgen mcp --attach`. ADR-2320 (U-18): the assistant's own session kind.
//
// The test thread is the HOST thread: it pumps the session's queue while it waits for answers, as Studio's frame
// loop does. Process trees come from tests/tools/attach_helper.cpp (the real relay, a "claude" parent, a sleeper).
// Every run folder is made under a private mkdtemp folder in /tmp (an AF_UNIX path must stay under 104 bytes).

#include "ai/control_plane.hpp"
#include "ai/tool_api.hpp"
#include "api/attach_endpoint.hpp"
#include "api/describe.hpp"
#include "api/jsonrpc_server.hpp"
#include "api/mcp_shaper.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "ui/session/operator_session.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json"; }

// A private parent folder, short enough for AF_UNIX.
struct ParentDir {
    fs::path path;
    ParentDir() {
        std::string t = "/tmp/avat-XXXXXX";
        REQUIRE(::mkdtemp(t.data()) != nullptr);
        path = t;
    }
    ~ParentDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// One end of a newline-delimited JSON stream: a socket (read == write) or a child's pipes.
struct Stream {
    int readFd = -1;
    int writeFd = -1;
    std::string buffer;
    bool eof = false;

    // False when the other end has gone (a refused connection may be shut before the write).
    bool send(const std::string& line) {
        const std::string l = line + "\n";
        std::size_t done = 0;
        while (done < l.size()) {
            const ssize_t n = ::write(writeFd, l.data() + done, l.size() - done);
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
    bool send(const json& message) { return send(message.dump()); }
    // Reads what is there within `wait`; true when something arrived or input ended.
    bool poll(std::chrono::milliseconds wait) {
        if (eof) {
            return true;
        }
        pollfd p{readFd, POLLIN, 0};
        if (::poll(&p, 1, static_cast<int>(wait.count())) <= 0) {
            return false;
        }
        char chunk[8192];
        const ssize_t n = ::read(readFd, chunk, sizeof chunk);
        if (n <= 0) {
            eof = true;
            return true;
        }
        buffer.append(chunk, static_cast<std::size_t>(n));
        return true;
    }
    std::optional<json> takeLine() {
        const std::size_t nl = buffer.find('\n');
        if (nl == std::string::npos) {
            return std::nullopt;
        }
        const json j = json::parse(buffer.substr(0, nl), nullptr, false);
        buffer.erase(0, nl + 1);
        return j;
    }
};

Stream connectRaw(const fs::path& socket) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
#if defined(SO_NOSIGPIPE)
    const int on = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, socket.c_str(), sizeof addr.sun_path - 1);
    REQUIRE(::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0);
    return Stream{fd, fd};
}

// A child process with its stdin and stdout on pipes.
struct Child {
    pid_t pid = -1;
    Stream io;
    int exitCode = -1;

    void closeInput() {
        if (io.writeFd >= 0) {
            ::close(io.writeFd);
            io.writeFd = -1;
        }
    }
    // Waits for it to exit (it was started by this test, so it is ours to reap).
    int wait(std::chrono::milliseconds timeout = 10s) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (pid > 0) {
            int status = 0;
            const pid_t r = ::waitpid(pid, &status, WNOHANG);
            if (r == pid) {
                exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
                pid = -1;
                break;
            }
            if (std::chrono::steady_clock::now() > deadline) {
                ::kill(pid, SIGKILL); // our own child, recorded at spawn
                ::waitpid(pid, &status, 0);
                pid = -1;
                exitCode = -2;
                break;
            }
            std::this_thread::sleep_for(5ms);
        }
        return exitCode;
    }
    ~Child() {
        closeInput();
        if (io.readFd >= 0) {
            ::close(io.readFd);
        }
        if (pid > 0) {
            wait(5s);
        }
    }
};

std::unique_ptr<Child> spawnHelper(const std::vector<std::string>& args, const std::optional<std::string>& ticket) {
    int toChild[2];
    int fromChild[2];
    REQUIRE(::pipe(toChild) == 0);
    REQUIRE(::pipe(fromChild) == 0);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, toChild[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fromChild[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, toChild[1]);
    posix_spawn_file_actions_addclose(&actions, fromChild[0]);
    std::vector<std::string> env;
    for (char** e = environ; *e != nullptr; ++e) {
        if (std::strncmp(*e, "AVGEN_ATTACH_TICKET=", 20) != 0) {
            env.emplace_back(*e);
        }
    }
    if (ticket) {
        env.push_back(std::string(api::kAttachTicketEnv) + "=" + *ticket);
    }
    std::vector<char*> envp;
    for (std::string& e : env) {
        envp.push_back(e.data());
    }
    envp.push_back(nullptr);
    std::vector<std::string> argvStrings{AVGEN_ATTACH_HELPER};
    argvStrings.insert(argvStrings.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (std::string& a : argvStrings) {
        argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    auto child = std::make_unique<Child>();
    const int r = ::posix_spawn(&child->pid, AVGEN_ATTACH_HELPER, &actions, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    ::close(toChild[0]);
    ::close(fromChild[1]);
    ::fcntl(toChild[1], F_SETFD, FD_CLOEXEC);
    ::fcntl(fromChild[0], F_SETFD, FD_CLOEXEC);
    REQUIRE(r == 0);
    child->io = Stream{fromChild[0], toChild[1]};
    return child;
}

// The assistant's session on a host this thread pumps.
struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> session;
    ParentDir parent;
    std::thread::id hostThread = std::this_thread::get_id();

    explicit Rig(api::ClientKind kind = api::ClientKind::StudioAgent) {
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "avgen-studio", "1"};
        auto s = api::Session::create(std::move(o), host);
        REQUIRE(s.has_value());
        session = std::move(*s);
        session->pump(); // this thread is the host thread
    }

    std::unique_ptr<api::AttachEndpoint> endpoint(api::AttachCallHook hook = {},
                                                  std::function<bool(std::string_view, std::string_view)> offered = {},
                                                  std::chrono::milliseconds childPoll = 20ms) {
        api::AttachOptions o;
        o.parentDir = parent.path;
        o.session = session.get();
        o.hook = std::move(hook);
        o.offered = std::move(offered);
        o.handshakeTimeout = 3000ms;
        o.childPollInterval = childPoll;
        auto ep = api::AttachEndpoint::start(std::move(o));
        INFO((ep ? std::string() : ep.error().message));
        REQUIRE(ep.has_value());
        return std::move(*ep);
    }

    // Pumps the host until `done` or the timeout; true when done.
    bool pumpUntil(const std::function<bool()>& done, std::chrono::milliseconds timeout = 5s) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            session->pump();
            if (done()) {
                return true;
            }
            std::this_thread::sleep_for(2ms);
        }
        session->pump();
        return done();
    }

    // The answer to request `id` on `s` (notifications skipped), pumping meanwhile.
    std::optional<json> answer(Stream& s, const json& id, std::chrono::milliseconds timeout = 5s) {
        std::optional<json> found;
        pumpUntil(
            [&] {
                s.poll(1ms);
                while (auto line = s.takeLine()) {
                    if (line->is_object() && line->contains("id") && line->at("id") == id) {
                        found = *line;
                    }
                }
                return found.has_value() || s.eof;
            },
            timeout);
        return found;
    }
};

json initializeRequest(int id, const std::string& name = "claude-code") {
    return json{{"jsonrpc", "2.0"},
                {"id", id},
                {"method", "initialize"},
                {"params", json{{"protocolVersion", api::kMcpProtocolRevision},
                                {"capabilities", json::object()},
                                {"clientInfo", json{{"name", name}, {"version", "2.1"}}}}}};
}

json callRequest(int id, const std::string& mcpName, json args = json::object(), json meta = nullptr) {
    json params{{"name", mcpName}, {"arguments", std::move(args)}};
    if (!meta.is_null()) {
        params["_meta"] = std::move(meta);
    }
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"method", "tools/call"}, {"params", std::move(params)}};
}

std::string mcpName(api::Session& session, const std::string& tool) {
    const api::McpNameTable names(api::toolCatalogue(session.tools()).at("tools"));
    const auto n = names.mcpNameFor(tool);
    REQUIRE(n.has_value());
    return *n;
}

// Registers this test process as the "claude" child: a connection from it is the child itself.
void registerSelf(api::AttachEndpoint& ep) {
    const auto start = api::processStartTime(::getpid());
    REQUIRE(start.has_value());
    REQUIRE(ep.registerChild(::getpid(), *start).has_value());
}

std::vector<std::string> reasons(const api::AttachEndpoint& ep, api::AttachEvent::Kind kind) {
    std::vector<std::string> out;
    for (const api::AttachEvent& e : ep.events()) {
        if (e.kind == kind) {
            out.push_back(e.reason);
        }
    }
    return out;
}

bool hasAttached(const api::AttachEndpoint& ep, const std::string& role) {
    for (const api::AttachEvent& e : ep.events()) {
        if (e.kind == api::AttachEvent::Kind::Attached && e.role == role) {
            return true;
        }
    }
    return false;
}

// Waits (pumping) for `n` events.
bool eventsReach(Rig& rig, const api::AttachEndpoint& ep, std::size_t n) {
    return rig.pumpUntil([&] { return ep.events().size() >= n; });
}

} // namespace

// ---- the run folder and the socket -----------------------------------------------------------------------------------

TEST_CASE("The attach run folder is 0700 and it and the socket are gone after stop", "[api][attach][adr2321]") {
    Rig rig;
    auto ep = rig.endpoint();
    const fs::path dir = ep->runDir();
    const fs::path socket = ep->socketPath();
    CHECK(dir.parent_path() == rig.parent.path);
    CHECK(socket.parent_path() == dir);
    struct stat st{};
    REQUIRE(::lstat(dir.c_str(), &st) == 0);
    CHECK(S_ISDIR(st.st_mode));
    CHECK((st.st_mode & 0777) == 0700);
    REQUIRE(::lstat(socket.c_str(), &st) == 0);
    CHECK(S_ISSOCK(st.st_mode));
    CHECK(ep->running());
    ep->stop();
    CHECK_FALSE(ep->running());
    CHECK_FALSE(fs::exists(socket));
    CHECK_FALSE(fs::exists(dir));
    ep->stop(); // idempotent
    CHECK_FALSE(ep->issueTicket("avgen").has_value());
}

TEST_CASE("The attach endpoint refuses a relative parent and bad role names, and one ticket and child each",
          "[api][attach][adr2321]") {
    Rig rig;
    api::AttachOptions bad;
    bad.parentDir = "relative/dir";
    bad.session = rig.session.get();
    CHECK_FALSE(api::AttachEndpoint::start(bad).has_value());
    auto ep = rig.endpoint();
    CHECK_FALSE(ep->issueTicket("").has_value());
    CHECK_FALSE(ep->issueTicket("Avgen").has_value());
    CHECK_FALSE(ep->issueTicket("-x").has_value());
    CHECK_FALSE(ep->issueTicket("a b").has_value());
    const auto t = ep->issueTicket("avgen");
    REQUIRE(t.has_value());
    CHECK(t->size() == 64);
    CHECK(t->find_first_not_of("0123456789abcdef") == std::string::npos);
    CHECK_FALSE(ep->issueTicket("avgen").has_value()); // one per role
    const auto art = ep->issueTicket("avgen-art");
    REQUIRE(art.has_value());
    CHECK(*art != *t);
    registerSelf(*ep);
    CHECK_FALSE(ep->registerChild(::getpid(), *api::processStartTime(::getpid())).has_value()); // once
}

TEST_CASE("A temporary folder too long for the attach socket falls back to /tmp", "[api][attach][adr2321]") {
    CHECK(api::attachParentDir("/tmp") == "/tmp");
    // sun_path holds 103 bytes; the run folder and socket add 22 to the parent.
    const fs::path fits("/" + std::string(80, 'a'));
    CHECK(api::attachParentDir(fits) == fits);
    CHECK(api::attachParentDir(fs::path("/" + std::string(81, 'a'))) == "/tmp");
}

TEST_CASE("The attach endpoint stops by itself when the registered child exits", "[api][attach][adr2321]") {
    Rig rig;
    auto ep = rig.endpoint();
    const fs::path dir = ep->runDir();
    const fs::path socket = ep->socketPath();
    auto sleeper = spawnHelper({"sleep"}, std::nullopt);
    const auto start = api::processStartTime(sleeper->pid);
    REQUIRE(start.has_value());
    REQUIRE(ep->registerChild(sleeper->pid, *start).has_value());
    std::this_thread::sleep_for(60ms);
    CHECK(ep->running());
    sleeper->closeInput();
    CHECK(sleeper->wait() == 0);
    CHECK(rig.pumpUntil([&] { return !ep->running(); }));
    CHECK_FALSE(fs::exists(socket));
    CHECK_FALSE(fs::exists(dir));
    CHECK(reasons(*ep, api::AttachEvent::Kind::ChildExited).size() == 1);
}

// ---- the peer check ------------------------------------------------------------------------------------------------------

TEST_CASE("A relay descended from the registered child attaches; one that is not is refused", "[api][attach][adr2321]") {
    Rig rig;
    auto ep = rig.endpoint();
    const std::string ticket = *ep->issueTicket("avgen");
    // The registered "claude": a parent process whose own child will be the relay.
    auto sleeper = spawnHelper({"sleep"}, std::nullopt);
    REQUIRE(ep->registerChild(sleeper->pid, *api::processStartTime(sleeper->pid)).has_value());

    // A sibling of the registered child (this test's child, not the sleeper's) with the right ticket: refused, and
    // the ticket is not spent.
    {
        auto sibling = spawnHelper({"mcp", "--attach", ep->socketPath().string()}, ticket);
        REQUIRE(eventsReach(rig, *ep, 1));
        CHECK(reasons(*ep, api::AttachEvent::Kind::Refused) == std::vector<std::string>{"not-descendant"});
        sibling->closeInput();
        CHECK(sibling->wait() == 0);
    }
    // This process (the child's parent) connecting itself: refused the same way.
    {
        Stream raw = connectRaw(ep->socketPath());
        raw.send(ticket);
        REQUIRE(eventsReach(rig, *ep, 2));
        CHECK(reasons(*ep, api::AttachEvent::Kind::Refused).back() == "not-descendant");
        ::close(raw.readFd);
    }
    CHECK(ep->attachedRoles().empty());
    sleeper->closeInput();
    sleeper->wait();
}

TEST_CASE("A relay under the registered child attaches and speaks MCP for the ticket's role", "[api][attach][adr2321]") {
    Rig rig;
    auto ep = rig.endpoint();
    const std::string ticket = *ep->issueTicket("avgen");
    auto claude = spawnHelper({"parent", AVGEN_ATTACH_HELPER, "mcp", "--attach", ep->socketPath().string()}, ticket);
    REQUIRE(ep->registerChild(claude->pid, *api::processStartTime(claude->pid)).has_value());
    claude->io.send(initializeRequest(1));
    const auto init = rig.answer(claude->io, 1);
    REQUIRE(init.has_value());
    INFO(init->dump());
    REQUIRE(init->contains("result"));
    CHECK(init->at("result").at("_meta").at(api::kMcpMetaServer).at("session").at("role") == "avgen");
    CHECK(init->at("result").at("_meta").at(api::kMcpMetaServer).at("session").at("client").at("kind") == "studio-agent");
    CHECK(rig.session->client().name == "avgen-studio"); // the borrowed session keeps its own name
    CHECK(hasAttached(*ep, "avgen"));
    CHECK(ep->attachedRoles() == std::vector<std::string>{"avgen"});
    claude->io.send(json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});

    // A call straight to Session::call (no hook installed).
    claude->io.send(callRequest(2, mcpName(*rig.session, "session.info")));
    const auto info = rig.answer(claude->io, 2);
    REQUIRE(info.has_value());
    INFO(info->dump());
    CHECK(info->at("result").at("isError") == false);
    CHECK(info->at("result").at("structuredContent").at("result").at("client").at("kind") == "studio-agent");

    // Closing the relay's input ends the connection; the child exits and the endpoint goes with it.
    claude->closeInput();
    CHECK(claude->wait() == 0);
    CHECK(rig.pumpUntil([&] { return !ep->running(); }));
    CHECK_FALSE(fs::exists(ep->socketPath()));
    CHECK(reasons(*ep, api::AttachEvent::Kind::ChildExited).size() == 1);
}

TEST_CASE("A registered child whose start time differs (a reused pid) admits no one", "[api][attach][adr2321]") {
    Rig rig;
    const auto start = api::processStartTime(::getpid());
    REQUIRE(start.has_value());
    {
        // The handshake's own check (the watcher slowed down so the connection is handled first).
        auto ep = rig.endpoint({}, {}, 60s);
        const std::string ticket = *ep->issueTicket("avgen");
        REQUIRE(ep->registerChild(::getpid(), *start + 1).has_value());
        Stream raw = connectRaw(ep->socketPath());
        raw.send(ticket);
        REQUIRE(eventsReach(rig, *ep, 1));
        CHECK(reasons(*ep, api::AttachEvent::Kind::Refused) == std::vector<std::string>{"child-start-time"});
        ::close(raw.readFd);
    }
    {
        // The watcher's: the process at that pid is not the one registered, so the child counts as gone.
        auto ep = rig.endpoint();
        REQUIRE(ep->registerChild(::getpid(), *start + 1).has_value());
        CHECK(rig.pumpUntil([&] { return !ep->running(); }));
        CHECK(reasons(*ep, api::AttachEvent::Kind::ChildExited).size() == 1);
        CHECK_FALSE(fs::exists(ep->runDir()));
    }
}

// ---- tickets -------------------------------------------------------------------------------------------------------------

TEST_CASE("Attach tickets: a wrong one is refused, a ticket is reusable once its connection closes, one connection per role",
          "[api][attach][adr2321]") {
    Rig rig;
    auto ep = rig.endpoint();
    const std::string ticket = *ep->issueTicket("avgen");
    registerSelf(*ep);
    std::size_t n = 0;
    {
        Stream wrong = connectRaw(ep->socketPath());
        std::string bad = ticket;
        bad[10] = bad[10] == 'a' ? 'b' : 'a';
        wrong.send(bad);
        REQUIRE(eventsReach(rig, *ep, ++n));
        CHECK(reasons(*ep, api::AttachEvent::Kind::Refused).back() == "bad-ticket");
        // The refusal is one error line, then the end.
        rig.pumpUntil([&] { wrong.poll(1ms); return wrong.eof; });
        const auto line = wrong.takeLine();
        REQUIRE(line.has_value());
        CHECK(line->at("error").at("message") == "attach refused");
        ::close(wrong.readFd);
    }
    {
        Stream empty = connectRaw(ep->socketPath());
        empty.send(std::string());
        REQUIRE(eventsReach(rig, *ep, ++n));
        CHECK(reasons(*ep, api::AttachEvent::Kind::Refused).back() == "no-ticket");
        ::close(empty.readFd);
    }
    Stream first = connectRaw(ep->socketPath());
    first.send(ticket);
    REQUIRE(eventsReach(rig, *ep, ++n));
    CHECK(hasAttached(*ep, "avgen"));
    {
        Stream second = connectRaw(ep->socketPath());
        second.send(ticket);
        REQUIRE(eventsReach(rig, *ep, ++n));
        CHECK(reasons(*ep, api::AttachEvent::Kind::Refused).back() == "role-connected");
        ::close(second.readFd);
    }
    first.send(initializeRequest(1));
    REQUIRE(rig.answer(first, 1).has_value());
    ::close(first.readFd);
    REQUIRE(eventsReach(rig, *ep, ++n)); // detached
    CHECK(ep->attachedRoles().empty());
    // ADR-2413: a delegated agent's inline server starts a new relay for each delegation, so the same ticket attaches
    // again once the last connection closed -- from a descendant of the registered child, with the same peer checks.
    for (int again = 0; again < 2; ++again) {
        Stream next = connectRaw(ep->socketPath());
        next.send(ticket);
        REQUIRE(eventsReach(rig, *ep, ++n)); // attached
        CHECK(ep->attachedRoles() == std::vector<std::string>{"avgen"});
        next.send(initializeRequest(1));
        REQUIRE(rig.answer(next, 1).has_value());
        ::close(next.readFd);
        REQUIRE(eventsReach(rig, *ep, ++n)); // detached
    }
    int attached = 0;
    for (const api::AttachEvent& e : ep->events()) {
        attached += e.kind == api::AttachEvent::Kind::Attached ? 1 : 0;
    }
    CHECK(attached == 3);
}

TEST_CASE("A second connection for a role waits for the first to close, then attaches; a reused ticket still needs the peer checks",
          "[api][attach][adr2413]") {
    Rig rig;
    auto ep = rig.endpoint();
    const std::string ticket = *ep->issueTicket("art");
    registerSelf(*ep);
    Stream first = connectRaw(ep->socketPath());
    first.send(ticket);
    first.send(initializeRequest(1));
    REQUIRE(rig.answer(first, 1).has_value());
    // The next relay connects while the dying one's close has not been seen yet: it waits for the role to free.
    Stream second = connectRaw(ep->socketPath());
    second.send(ticket);
    std::this_thread::sleep_for(100ms);
    CHECK(ep->attachedRoles() == std::vector<std::string>{"art"}); // still the first
    ::close(first.readFd);
    second.send(initializeRequest(1));
    const auto ok = rig.answer(second, 1);
    REQUIRE(ok.has_value());
    CHECK(ok->at("result").at("_meta").at(api::kMcpMetaServer).at("session").at("role") == "art");
    CHECK(reasons(*ep, api::AttachEvent::Kind::Refused).empty());
    ::close(second.readFd);
}

TEST_CASE("An attached connection's role is its ticket's, whatever the client says", "[api][attach][adr2321]") {
    Rig rig;
    std::mutex m;
    std::vector<std::string> roles;
    auto ep = rig.endpoint(
        [&](const api::AttachCall& call, api::AttachReply reply) {
            {
                const std::lock_guard lock(m);
                roles.push_back(call.role);
            }
            api::CallResult r;
            r.result = json{{"role", call.role}};
            reply(r.toWire());
        },
        [](std::string_view role, std::string_view tool) { return role != "avgen-art" || tool == "session.info"; });
    (void)*ep->issueTicket("avgen");
    const std::string art = *ep->issueTicket("avgen-art");
    registerSelf(*ep);
    Stream s = connectRaw(ep->socketPath());
    s.send(art);
    s.send(initializeRequest(1, "avgen")); // the client calls itself the other role
    const auto init = rig.answer(s, 1);
    REQUIRE(init.has_value());
    CHECK(init->at("result").at("_meta").at(api::kMcpMetaServer).at("session").at("role") == "avgen-art");
    s.send(callRequest(2, mcpName(*rig.session, "session.info"), json::object(), json{{"avgen/role", "avgen"}}));
    const auto r = rig.answer(s, 2);
    REQUIRE(r.has_value());
    CHECK(r->at("result").at("structuredContent").at("result").at("role") == "avgen-art");
    {
        const std::lock_guard lock(m);
        CHECK(roles == std::vector<std::string>{"avgen-art"});
    }
    // The role's own narrowing: only session.info is listed for it.
    s.send(json{{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/list"}});
    const auto list = rig.answer(s, 3);
    REQUIRE(list.has_value());
    REQUIRE(list->at("result").at("tools").size() == 1);
    CHECK(list->at("result").at("tools").at(0).at("_meta").at(api::kMcpMetaTool) == "session.info");
    ::close(s.readFd);
}

// ---- role filtering ------------------------------------------------------------------------------------------------------

TEST_CASE("tools/list over attach never offers transactions, the project lifecycle or performance mode",
          "[api][attach][adr2321]") {
    CHECK_FALSE(api::attachOffersTool("transaction.begin"));
    CHECK_FALSE(api::attachOffersTool("transaction.commit"));
    CHECK_FALSE(api::attachOffersTool("project.open"));
    CHECK_FALSE(api::attachOffersTool("project.create"));
    CHECK_FALSE(api::attachOffersTool("project.close"));
    CHECK_FALSE(api::attachOffersTool("project.save"));
    CHECK_FALSE(api::attachOffersTool("project.save_as"));
    CHECK_FALSE(api::attachOffersTool("project.export"));
    CHECK_FALSE(api::attachOffersTool(api::kPerformanceModeSetter));
    CHECK(api::attachOffersTool("project.validate"));
    CHECK(api::attachOffersTool("session.info"));

    Rig rig;
    auto ep = rig.endpoint();
    const std::string ticket = *ep->issueTicket("avgen");
    registerSelf(*ep);
    Stream s = connectRaw(ep->socketPath());
    s.send(ticket);
    s.send(initializeRequest(1));
    REQUIRE(rig.answer(s, 1).has_value());
    s.send(json{{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}});
    const auto list = rig.answer(s, 2);
    REQUIRE(list.has_value());
    const json& tools = list->at("result").at("tools");
    std::size_t catalogue = rig.session->tools().size();
    std::size_t hidden = 0;
    for (const ai::Tool* t : rig.session->tools().all()) {
        hidden += api::attachOffersTool(t->definition.name) ? 0 : 1;
    }
    CHECK(hidden >= 10); // four transaction tools, five lifecycle tools and the export
    CHECK(tools.size() == catalogue - hidden);
    bool sawInfo = false;
    for (const json& t : tools) {
        const std::string name = t.at("_meta").at(api::kMcpMetaTool).get<std::string>();
        CHECK_FALSE(name.starts_with("transaction."));
        CHECK(name != "project.open");
        CHECK(name != "project.create");
        CHECK(name != "project.close");
        CHECK(name != "project.save");
        CHECK(name != "project.save_as");
        CHECK(name != "project.export");
        CHECK(name != std::string(api::kPerformanceModeSetter));
        sawInfo = sawInfo || name == "session.info";
    }
    CHECK(sawInfo);

    // A call to a hidden tool is refused with the ordinary envelope, and nothing runs.
    s.send(callRequest(3, mcpName(*rig.session, "transaction.begin"), json{{"label", "x"}}));
    const auto txn = rig.answer(s, 3);
    REQUIRE(txn.has_value());
    INFO(txn->dump());
    CHECK(txn->at("result").at("isError") == true);
    CHECK(txn->at("result").at("structuredContent").at("error").at("code") == "PERMISSION_DENIED");
    CHECK(rig.session->call("transaction.status").result.value("state", std::string{}) != "open");
    s.send(callRequest(4, mcpName(*rig.session, "project.save")));
    const auto save = rig.answer(s, 4);
    REQUIRE(save.has_value());
    CHECK(save->at("result").at("structuredContent").at("error").at("code") == "PERMISSION_DENIED");
    // So is a call that tries to name a transaction or accept an irreversible step.
    s.send(callRequest(5, mcpName(*rig.session, "session.info"), json::object(),
                       json{{api::kMcpMetaTransaction, "txn-1"}}));
    const auto meta = rig.answer(s, 5);
    REQUIRE(meta.has_value());
    CHECK(meta->at("result").at("structuredContent").at("error").at("code") == "PERMISSION_DENIED");
    ::close(s.readFd);
}

TEST_CASE("The role policy may offer project.save and project.export, and nothing else, of the project's lifecycle", "[api][attach][adr3157]") {
    // The orchestrator is offered the two; the engine agent is not; nobody is offered Save As, open, create or close.
    const auto listed = [](const std::string& role) {
        Rig rig;
        auto ep = rig.endpoint({}, [](std::string_view who, std::string_view tool) {
            return (tool != "project.save" && tool != "project.export") || who == "avgen"; // the orchestrator's alone
        });
        const std::string ticket = *ep->issueTicket(role);
        registerSelf(*ep);
        Stream s = connectRaw(ep->socketPath());
        s.send(ticket);
        s.send(initializeRequest(1));
        REQUIRE(rig.answer(s, 1).has_value());
        s.send(json{{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}});
        const auto list = rig.answer(s, 2);
        REQUIRE(list.has_value());
        std::set<std::string> names;
        for (const json& t : list->at("result").at("tools")) {
            names.insert(t.at("_meta").at(api::kMcpMetaTool).get<std::string>());
        }
        ::close(s.readFd);
        return names;
    };
    const std::set<std::string> orchestrator = listed("avgen");
    const std::set<std::string> engine = listed("engine");
    CHECK(orchestrator.contains("project.save"));
    CHECK_FALSE(engine.contains("project.save"));
    CHECK(orchestrator.contains("project.export"));
    CHECK_FALSE(engine.contains("project.export"));
    for (const std::set<std::string>* names : {&orchestrator, &engine}) {
        CHECK_FALSE(names->contains("project.save_as"));
        CHECK_FALSE(names->contains("project.open"));
        CHECK_FALSE(names->contains("project.create"));
        CHECK_FALSE(names->contains("project.close"));
        CHECK(names->contains("project.validate"));
    }
}

// ---- the call hook ---------------------------------------------------------------------------------------------------------

TEST_CASE("Attached calls run through the hook on the host thread, and a reply from another thread arrives",
          "[api][attach][adr2321]") {
    Rig rig;
    std::atomic<int> calls{0};
    std::thread::id seen;
    std::string tool;
    json args;
    std::vector<std::thread> repliers;
    auto ep = rig.endpoint([&](const api::AttachCall& call, api::AttachReply reply) {
        seen = std::this_thread::get_id();
        tool = call.tool;
        args = call.arguments;
        calls.fetch_add(1);
        repliers.emplace_back([reply = std::move(reply)] {
            std::this_thread::sleep_for(30ms);
            api::CallResult r;
            r.result = json{{"from", "hook"}};
            r.summary = "answered later";
            reply(r.toWire());
            reply(r.toWire()); // a second reply is ignored
        });
    });
    const std::string ticket = *ep->issueTicket("avgen");
    registerSelf(*ep);
    Stream s = connectRaw(ep->socketPath());
    s.send(ticket);
    s.send(initializeRequest(1));
    REQUIRE(rig.answer(s, 1).has_value());
    s.send(callRequest(2, mcpName(*rig.session, "parameter.get"), json{{"paths", {"scene/volumeDensity"}}}));
    const auto r = rig.answer(s, 2);
    REQUIRE(r.has_value());
    INFO(r->dump());
    CHECK(calls.load() == 1);
    CHECK(seen == rig.hostThread);
    CHECK(tool == "parameter.get"); // the catalogue name, not the MCP name
    CHECK(args == json{{"paths", {"scene/volumeDensity"}}});
    CHECK(r->at("result").at("structuredContent").at("result").at("from") == "hook");
    CHECK(r->at("result").at("isError") == false);
    // Exactly one answer for the id.
    rig.pumpUntil([&] { s.poll(1ms); return false; }, 100ms);
    CHECK_FALSE(s.takeLine().has_value());
    for (std::thread& t : repliers) {
        t.join();
    }
    ::close(s.readFd);
}

TEST_CASE("Closing an attached connection cancels its in-flight calls", "[api][attach][adr2321]") {
    Rig rig;
    std::mutex m;
    std::vector<ai::CancelToken> tokens;
    std::vector<api::AttachReply> replies;
    auto ep = rig.endpoint([&](const api::AttachCall& call, api::AttachReply reply) {
        const std::lock_guard lock(m);
        tokens.push_back(call.cancel);
        replies.push_back(std::move(reply)); // never answered while the connection lives
    });
    const std::string ticket = *ep->issueTicket("avgen");
    registerSelf(*ep);
    Stream s = connectRaw(ep->socketPath());
    s.send(ticket);
    s.send(initializeRequest(1));
    REQUIRE(rig.answer(s, 1).has_value());
    const std::string info = mcpName(*rig.session, "session.info");
    s.send(callRequest(2, info));
    s.send(callRequest(3, info));
    REQUIRE(rig.pumpUntil([&] {
        const std::lock_guard lock(m);
        return tokens.size() == 2;
    }));
    // notifications/cancelled reaches one call's token.
    s.send(json{{"jsonrpc", "2.0"}, {"method", "notifications/cancelled"}, {"params", json{{"requestId", 3}}}});
    REQUIRE(rig.pumpUntil([&] {
        const std::lock_guard lock(m);
        return tokens[1].cancelled();
    }));
    {
        const std::lock_guard lock(m);
        CHECK_FALSE(tokens[0].cancelled());
    }
    ::close(s.readFd);
    CHECK(rig.pumpUntil([&] {
        const std::lock_guard lock(m);
        return tokens[0].cancelled();
    }));
    REQUIRE(rig.pumpUntil([&] { return ep->attachedRoles().empty(); }));
    // A late reply, after the connection is gone, does nothing.
    const std::lock_guard lock(m);
    replies[0](api::CallResult{}.toWire());
    ep->stop();
    replies[1](api::CallResult{}.toWire());
}

TEST_CASE("Stopping the endpoint releases a connection whose call waits for the host", "[api][attach][adr2321]") {
    Rig rig;
    auto ep = rig.endpoint(); // no hook: Session::call, which waits for this thread to pump
    const std::string ticket = *ep->issueTicket("avgen");
    registerSelf(*ep);
    Stream s = connectRaw(ep->socketPath());
    s.send(ticket);
    s.send(initializeRequest(1));
    REQUIRE(rig.answer(s, 1).has_value());
    s.send(callRequest(2, mcpName(*rig.session, "session.info")));
    std::this_thread::sleep_for(50ms); // the reader is now waiting on the queue, which this thread is not pumping
    const auto t0 = std::chrono::steady_clock::now();
    ep->stop(); // from the host thread: must not wait for a pump
    CHECK(std::chrono::steady_clock::now() - t0 < 3s);
    CHECK_FALSE(ep->running());
    ::close(s.readFd);
}

// ---- the relay -----------------------------------------------------------------------------------------------------------

TEST_CASE("The attach relay takes its ticket from the environment only and refuses any other argument",
          "[api][attach][adr2321]") {
    Rig rig;
    auto ep = rig.endpoint();
    const std::string ticket = *ep->issueTicket("avgen");
    registerSelf(*ep); // a relay started by this test would pass the peer check
    const std::string socket = ep->socketPath().string();
    {
        auto r = spawnHelper({"mcp", "--attach", socket, "--ticket", ticket}, std::nullopt);
        CHECK(r->wait() == 2);
    }
    {
        auto r = spawnHelper({"mcp", "--attach", socket, "--root", "/tmp"}, ticket);
        CHECK(r->wait() == 2);
    }
    {
        auto r = spawnHelper({"mcp", "--attach", socket}, std::nullopt); // no ticket in the environment
        CHECK(r->wait() == 2);
    }
    {
        auto r = spawnHelper({"mcp", "--attach", "--ticket", ticket}, ticket);
        CHECK(r->wait() == 2);
    }
    std::this_thread::sleep_for(50ms);
    CHECK(ep->events().empty()); // none of them even connected
    // From the environment it attaches, and relays both ways.
    auto relay = spawnHelper({"mcp", "--attach", socket}, ticket);
    relay->io.send(initializeRequest(7));
    const auto init = rig.answer(relay->io, 7);
    REQUIRE(init.has_value());
    CHECK(init->contains("result"));
    CHECK(hasAttached(*ep, "avgen"));
    relay->closeInput();
    CHECK(relay->wait() == 0);
}

TEST_CASE("The attach relay exits 3 when the socket cannot be reached", "[api][attach][adr2321]") {
    ParentDir dir;
    auto r = spawnHelper({"mcp", "--attach", (dir.path / "nothing").string()}, std::string(64, 'a'));
    CHECK(r->wait() == 3);
}

// ---- ADR-2320: the assistant's session kind -------------------------------------------------------------------------------

TEST_CASE("Studio's assistant is a StudioAgent session and the person's is Studio", "[api][session][adr2320]") {
    CHECK(std::string(api::clientKindName(api::ClientKind::StudioAgent)) == "studio-agent");
    CHECK(std::string(api::clientKindName(api::ClientKind::Studio)) == "studio");
    CHECK(ai::studioSessionOptions().client.kind == api::ClientKind::StudioAgent);
    CHECK(ui::session::operatorSessionOptions(ui::session::OperatorRoots{}).client.kind == api::ClientKind::Studio);
    app::Engine engine(app::EngineMode::Offline);
    ai::ControlPlane plane(engine, nullptr);
    plane.session().pump(); // this thread is the host thread
    CHECK(plane.session().client().kind == api::ClientKind::StudioAgent);
    const auto info = plane.session().call("session.info");
    REQUIRE(info.success);
    CHECK(info.result.at("client").at("kind") == "studio-agent");
}

TEST_CASE("A StudioAgent session never holds liveControl and may not receive grants", "[api][session][adr2320]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    for (const api::ClientKind kind : {api::ClientKind::Studio, api::ClientKind::StudioAgent}) {
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "k", "1"};
        o.permissions.liveControl = true;
        auto s = api::Session::create(std::move(o), host);
        REQUIRE(s.has_value());
        CHECK((*s)->permissions().liveControl == (kind == api::ClientKind::Studio));
        // Narrowing never widens it back.
        api::SessionPermissions wider = (*s)->permissions();
        wider.liveControl = true;
        if (kind == api::ClientKind::StudioAgent) {
            CHECK_FALSE((*s)->narrow(wider).has_value());
            CHECK_FALSE((*s)->permissions().liveControl);
        }
    }
    CHECK(api::mayReceiveGrants(api::ClientKind::Studio));
    for (const api::ClientKind k : {api::ClientKind::StudioAgent, api::ClientKind::Cli, api::ClientKind::JsonRpc,
                                    api::ClientKind::Mcp, api::ClientKind::Test}) {
        CHECK_FALSE(api::mayReceiveGrants(k));
    }
}

TEST_CASE("Only the person's session receives a folder grant, and only for an existing absolute folder",
          "[api][session][adr2662]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    const std::filesystem::path chosen = std::filesystem::temp_directory_path() / "avgen-grant-test";
    std::filesystem::create_directories(chosen / "inner");
    for (const api::ClientKind kind : {api::ClientKind::Studio, api::ClientKind::StudioAgent, api::ClientKind::Mcp,
                                       api::ClientKind::JsonRpc, api::ClientKind::Test}) {
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "k", "1"};
        auto s = api::Session::create(std::move(o), host);
        REQUIRE(s.has_value());
        const bool person = kind == api::ClientKind::Studio;
        CHECK((*s)->grantWriteRoot(chosen).has_value() == person);
        CHECK((*s)->permissions().writeRoots.size() == (person ? 1u : 0u));
        if (person) {
            const api::PathPolicy paths((*s)->permissions(), nullptr);
            CHECK(paths.forWrite((chosen / "Tide Garden" / "Tide Garden.json").string()).has_value());
            CHECK((*s)->grantWriteRoot(chosen / "inner").has_value()); // inside a root already: nothing new
            CHECK((*s)->permissions().writeRoots.size() == 1u);
            CHECK_FALSE((*s)->grantWriteRoot("relative/folder").has_value());
            CHECK_FALSE((*s)->grantWriteRoot(chosen / "missing").has_value());
        }
    }
    std::filesystem::remove_all(chosen);
}

TEST_CASE("Only the person's session may set performance mode", "[api][session][adr2320]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    // The setter ADR-2176 proposes, registered as a probe: the session refuses it by kind, before its body.
    const auto probe = [&host] {
        ai::Tool t;
        t.definition.name = std::string(api::kPerformanceModeSetter);
        t.definition.title = "set performance mode";
        t.definition.description = "test probe";
        t.definition.inputSchema = ai::schema::object(json::object());
        t.definition.annotations.mutatesSession = true;
        t.execute = [&host](const json&, ai::ToolContext&) {
            host.setPerformanceMode(true);
            return ai::ToolResult::ok(json{{"on", true}}, "on");
        };
        return t;
    };
    for (const api::ClientKind kind :
         {api::ClientKind::StudioAgent, api::ClientKind::Mcp, api::ClientKind::JsonRpc, api::ClientKind::Studio}) {
        host.setPerformanceMode(false);
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "k", "1"};
        o.extraTools.push_back(probe());
        auto s = api::Session::create(std::move(o), host);
        REQUIRE(s.has_value());
        (*s)->pump();
        const api::CallResult r = (*s)->call(api::kPerformanceModeSetter);
        INFO(api::clientKindName(kind) << ": " << r.summary);
        if (kind == api::ClientKind::Studio) {
            CHECK(r.success);
            CHECK(host.performanceMode());
        } else {
            REQUIRE_FALSE(r.success);
            CHECK(r.error->code == ai::ToolErrorCode::PermissionDenied);
            CHECK_FALSE(host.performanceMode());
            CHECK_FALSE((*s)->availability(api::kPerformanceModeSetter).permitted);
        }
        CHECK(api::maySetPerformanceMode(kind) == (kind == api::ClientKind::Studio));
    }
}

TEST_CASE("while a take plays every client may read and none may change anything", "[api][session][live][take]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    bool watching = true;
    host.setWatchingTake([&watching] { return watching; });
    for (const api::ClientKind kind : {api::ClientKind::Studio, api::ClientKind::StudioAgent, api::ClientKind::Mcp}) {
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "k", "1"};
        auto s = api::Session::create(std::move(o), host);
        REQUIRE(s.has_value());
        (*s)->pump();
        INFO(api::clientKindName(kind));
        watching = true;
        const api::CallResult held = (*s)->call("scene.create_node", json{{"name", "held"}, {"kind", "group"}});
        REQUIRE_FALSE(held.success);
        CHECK(held.error->code == ai::ToolErrorCode::Busy);
        CHECK(held.error->message.find("take is playing") != std::string::npos);
        CHECK(engine.composition()->findNode("held") == nullptr);
        CHECK((*s)->call("session.info").success);
        CHECK_FALSE((*s)->availability("scene.create_node").available);
        watching = false;
        const std::string name = std::string("made-") + api::clientKindName(kind);
        CHECK((*s)->call("scene.create_node", json{{"name", name}, {"kind", "group"}}).success);
    }
}

TEST_CASE("E5: the assistant is under the live policy, and only the person's session is exempt or may approve",
          "[api][session][live][adr2412]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    bool show = true;
    host.setShowPredicate([&show] { return show; });
    const auto session = [&host](api::ClientKind kind) {
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "k", "1"};
        o.policy = api::HostPolicy::Live;
        auto s = api::Session::create(std::move(o), host);
        REQUIRE(s.has_value());
        (*s)->pump();
        return std::move(*s);
    };
    auto agent = session(api::ClientKind::StudioAgent);
    const api::CallResult held = agent->call("scene.create_node", json{{"name", "a"}, {"kind", "group"}});
    REQUIRE_FALSE(held.success);
    CHECK(held.error->code == ai::ToolErrorCode::Busy);
    // The assistant cannot approve its own call, and an external client's flag is ignored.
    api::CallOptions approved;
    approved.showApproved = true;
    CHECK_FALSE(agent->call("scene.create_node", json{{"name", "a"}, {"kind", "group"}}, approved).success);
    CHECK_FALSE(session(api::ClientKind::JsonRpc)
                    ->call("scene.create_node", json{{"name", "j"}, {"kind", "group"}}, approved)
                    .success);
    CHECK(agent->call("scene.get_summary", json::object()).success); // reads stay available
    auto person = session(api::ClientKind::Studio);
    CHECK(person->call("scene.create_node", json{{"name", "p"}, {"kind", "group"}}).success);
    auto external = session(api::ClientKind::Mcp);
    const api::CallResult refused = external->call("scene.create_node", json{{"name", "e"}, {"kind", "group"}});
    REQUIRE_FALSE(refused.success);
    CHECK(refused.error->code == ai::ToolErrorCode::Busy);
    CHECK(api::exemptFromLivePolicy(api::ClientKind::Studio));
    CHECK_FALSE(api::exemptFromLivePolicy(api::ClientKind::StudioAgent));
    CHECK_FALSE(api::exemptFromLivePolicy(api::ClientKind::Mcp));
    CHECK(api::maySetShowApproved(api::ClientKind::Studio));
    CHECK_FALSE(api::maySetShowApproved(api::ClientKind::StudioAgent));
    CHECK_FALSE(api::maySetShowApproved(api::ClientKind::Mcp));
}

// ---- ADR-2413: the tool_use id, and what no client can set ---------------------------------------------------------------

TEST_CASE("An attached call carries Claude Code's tool_use id as a label; the role stays the ticket's",
          "[api][attach][adr2413][security]") {
    Rig rig;
    std::mutex m;
    std::vector<std::pair<std::string, std::string>> seen; // role, toolUseId
    auto ep = rig.endpoint([&](const api::AttachCall& call, api::AttachReply reply) {
        {
            const std::lock_guard lock(m);
            seen.emplace_back(call.role, call.toolUseId);
        }
        reply(api::CallResult{}.toWire());
    });
    const std::string ticket = *ep->issueTicket("art");
    registerSelf(*ep);
    Stream s = connectRaw(ep->socketPath());
    s.send(ticket);
    s.send(initializeRequest(1, "engine")); // the client names itself as another role
    REQUIRE(rig.answer(s, 1).has_value());
    const std::string info = mcpName(*rig.session, "session.info");
    // The id as Claude Code sends it, alongside keys a hostile client might add to pass as someone else.
    s.send(callRequest(2, info, json::object(),
                       json{{"claudecode/toolUseId", "toolu_01ABC"}, {"avgen/role", "engine"}, {"avgen/actor", {{"role", "person"}}},
                            {"claudecode/agentId", "engine"}}));
    REQUIRE(rig.answer(s, 2).has_value());
    // A non-string id is ignored; a long one is cut.
    s.send(callRequest(3, info, json::object(), json{{"claudecode/toolUseId", json{{"x", 1}}}}));
    REQUIRE(rig.answer(s, 3).has_value());
    s.send(callRequest(4, info, json::object(), json{{"claudecode/toolUseId", std::string(500, 'z')}}));
    REQUIRE(rig.answer(s, 4).has_value());
    s.send(callRequest(5, info, json::object()));
    REQUIRE(rig.answer(s, 5).has_value());
    ::close(s.readFd);
    const std::lock_guard lock(m);
    REQUIRE(seen.size() == 4);
    CHECK(seen[0] == std::pair<std::string, std::string>{"art", "toolu_01ABC"});
    CHECK(seen[1] == std::pair<std::string, std::string>{"art", ""});
    CHECK(seen[2].first == "art");
    CHECK(seen[2].second.size() == 128);
    CHECK(seen[3] == std::pair<std::string, std::string>{"art", ""});
}

TEST_CASE("A client of a plain connection cannot set an actor or a delegation by anything it sends",
          "[api][attach][adr2413][security]") {
    Rig rig(api::ClientKind::Mcp); // an outside client's session kind: its actor is named from the kind and `initialize`
    REQUIRE(rig.engine.loadFile(helixScene()).has_value());
    int fds[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    api::ProtocolServerOptions po;
    po.protocol = api::ServeProtocol::Mcp;
    po.closeSessionAtEnd = false;
    po.forwardLog = false;
    po.jobNotifications = false;
    po.socket = true;
    api::ProtocolServer server(*rig.session, fds[0], fds[0], std::move(po));
    server.start();
    Stream s{fds[1], fds[1]};
    s.send(initializeRequest(1, "outside-client"));
    REQUIRE(rig.answer(s, 1).has_value());
    const auto begun = rig.session->call("transaction.begin", json{{"label", "plain"}});
    REQUIRE(begun.success);
    const std::string id = begun.result.at("id").get<std::string>();
    const json meta{{"avgen/transaction", id}, {"avgen/actor", {{"role", "engine"}, {"delegation", "toolu_A"}}},
                    {"claudecode/toolUseId", "toolu_B"}, {"avgen/role", "engine"}};
    // With an `actor` among the arguments (the schema may refuse it; if it does not, it is never read) and without.
    s.send(callRequest(2, mcpName(*rig.session, "parameter.set"),
                       json{{"path", "scene/volumeDensity"}, {"value", 0.4}, {"actor", {{"role", "engine"}}}}, meta));
    REQUIRE(rig.answer(s, 2).has_value());
    s.send(callRequest(3, mcpName(*rig.session, "parameter.set"), json{{"path", "scene/volumeDensity"}, {"value", 0.5}}, meta));
    REQUIRE(rig.answer(s, 3).has_value());
    const auto status = rig.session->call("transaction.status", json{{"id", id}});
    REQUIRE(status.success);
    CHECK(status.result.at("callLog").size() >= 1); // the clean call was recorded, as the outside client
    for (const json& entry : status.result.at("callLog")) {
        INFO(entry.dump());
        CHECK(entry.at("actor").at("role").get<std::string>().starts_with("mcp:"));
        CHECK_FALSE(entry.at("actor").contains("delegation"));
    }
    (void)rig.session->call("transaction.rollback", json{{"id", id}});
    ::close(fds[1]);
    server.join();
}
