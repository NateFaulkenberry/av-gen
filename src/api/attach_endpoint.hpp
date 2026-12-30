#pragma once

// The attach endpoint (ADR-2321, U-17): how a Claude Code child that Studio spawned reaches Studio's running engine.
//
//   Studio ── AttachEndpoint (AF_UNIX socket in a 0700 run folder) ◀══ one connection per role ══ avgen mcp --attach
//                │                                                                                  (a dumb relay:
//                ▼ ProtocolServer (MCP) → the call hook → Studio's runner → the assistant's api::Session   lines, both ways)
//
// It serves the assistant Session Studio already has; it creates no session of its own. Every connection must pass,
// in order:
//   1. the peer check: the peer's uid (getpeereid / SO_PEERCRED) is this process's; the peer's pid, walked up its
//      parents, reaches the child Studio registered; and that child's start time is still the one recorded at spawn
//      (a reused pid fails here);
//   2. the ticket: the first line is a ticket `issueTicket` minted, compared in constant time. The ticket names the
//      role; the client never does. A ticket is reusable (ADR-2413): a Claude Code agent's inline MCP server starts a
//      new relay for each delegation, so a role attaches once per delegation. Only one connection per role is live
//      at a time (a second waits for the first to close, then is refused `role-connected` when it does not), and
//      every connection passes the peer check again.
// Then the connection speaks MCP with `tools/list` filtered for its role (never `transaction.*`, the project
// lifecycle tools or the performance-mode setter) and each `tools/call` handed to the hook (api/attach_call.hpp).
//
// The socket and the run folder are removed when the endpoint stops: on `stop()`, on destruction, and on its own
// when the registered child exits (the endpoint watches it).
//
// POSIX only (macOS and Linux). Studio's usage:
//
//   auto ep = AttachEndpoint::start({.parentDir = studioTemp, .session = &assistant, .hook = runner});
//   std::string ticket = *(*ep)->issueTicket("avgen");   // into mcp.json's env block: AVGEN_ATTACH_TICKET
//   pid_t child = spawn claude ... "--mcp-config", (*ep)->runDir() / "mcp.json";
//   (*ep)->registerChild(child, *processStartTime(child));
//   ... (*ep)->stop() when the child is gone (or let the endpoint notice).

#include "api/attach_call.hpp"
#include "core/error.hpp"

#include <sys/types.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::api {

class Session;

// The environment variable the relay reads its ticket from. Never a command-line argument: argv is visible to every
// process on the machine; the environment of another user's process is not.
inline constexpr const char* kAttachTicketEnv = "AVGEN_ATTACH_TICKET";

// The tools no attached role is ever offered: `transaction.*` (the runner owns transactions), the project lifecycle
// (`project.create`, `project.open`, `project.close`, `project.save`, `project.save_as`: the person's, Q-N9),
// `project.export` (ADR-3413) and the performance-mode setter (E48). One exception, which `attachOffersTool` does not know
// about: the endpoint hands `project.save` and `project.export` to the role `AttachOptions::offered` names for them (the
// orchestrator, ADR-3157), and to no role when there is no such policy.
// `lifecycle` (U-4, ADR-2391; off by default): those project tools are offered too, so that an assistant the
// person allowed to switch projects can ask, and the engine's refusal to discard unsaved work becomes a decision card.
[[nodiscard]] bool attachOffersTool(std::string_view tool, bool lifecycle = false);

// A process's start time, as an opaque value comparable only with another answer from this function on this machine
// (macOS: microseconds since the epoch; Linux: clock ticks since boot). Empty when there is no such process or it has
// exited (a zombie counts as exited).
using ProcessStartTime = std::uint64_t;
[[nodiscard]] std::optional<ProcessStartTime> processStartTime(pid_t pid);
// The parent of a live process, or empty.
[[nodiscard]] std::optional<pid_t> parentProcess(pid_t pid);

// Where to make run folders: `preferred`, or /tmp when the socket under it would be longer than AF_UNIX allows (a long
// TMPDIR would otherwise fail every request to the assistant).
[[nodiscard]] std::filesystem::path attachParentDir(const std::filesystem::path& preferred);

struct AttachOptions {
    // Studio's own temporary folder. The run folder is made inside it, mode 0700, with a fresh random name.
    std::filesystem::path parentDir;
    // The assistant's session (ClientKind::StudioAgent). Not owned; outlives the endpoint.
    Session* session = nullptr;
    // Every `tools/call` goes through it, on the host thread. Empty: `Session::call` directly (tests).
    AttachCallHook hook;
    // Offer the project lifecycle tools as well (`attachOffersTool`'s `lifecycle`). Default: the person's alone.
    bool offerProjectLifecycle = false;
    // Narrows what a role is offered, beside `attachOffersTool`, which always applies. Empty: the base set.
    std::function<bool(std::string_view role, std::string_view tool)> offered;
    // How long a connection may take to send its ticket, and to wait for `registerChild`.
    std::chrono::milliseconds handshakeTimeout{5000};
    // How often the endpoint checks that the registered child is still alive.
    std::chrono::milliseconds childPollInterval{100};
};

struct AttachEvent {
    enum class Kind : std::uint8_t { Attached, Refused, Detached, ChildExited, Stopped };
    Kind kind = Kind::Refused;
    std::string role;   // Attached and Detached; Refused when the ticket was valid for a role
    std::string reason; // Refused: "uid", "not-descendant", "child-start-time", "no-child", "no-ticket",
                        // "bad-ticket", "role-connected", "stopping"
};
[[nodiscard]] const char* attachEventKindName(AttachEvent::Kind kind);

class AttachEndpoint {
public:
    // Makes the run folder and the listening socket and starts accepting. Fails when the parent folder is not an
    // absolute directory, the socket path would be too long for AF_UNIX, or the platform has no peer credentials.
    [[nodiscard]] static Result<std::unique_ptr<AttachEndpoint>> start(AttachOptions options);
    ~AttachEndpoint(); // stop()
    AttachEndpoint(const AttachEndpoint&) = delete;
    AttachEndpoint& operator=(const AttachEndpoint&) = delete;

    [[nodiscard]] const std::filesystem::path& runDir() const;
    [[nodiscard]] const std::filesystem::path& socketPath() const;

    // A ticket for `role` (lowercase letters, digits and '-', at most 32), 64 hex characters from the
    // system's entropy source. One per role per endpoint: a second ticket for a role is refused.
    [[nodiscard]] Result<std::string> issueTicket(const std::string& role);
    // The `claude` child Studio spawned, and its start time read right after the spawn (`processStartTime`). Once per
    // endpoint (one endpoint per child). Connections that arrive first wait for it, up to the handshake timeout.
    [[nodiscard]] Result<void> registerChild(pid_t pid, ProcessStartTime startTime);

    // Closes every connection (their in-flight calls are cancelled), unlinks the socket and removes the run folder.
    // Idempotent; any thread except from inside the hook or a tool body (it waits for the connections' readers).
    void stop();
    [[nodiscard]] bool running() const;

    // What happened, in order (for Studio's log and the tests).
    [[nodiscard]] std::vector<AttachEvent> events() const;
    // Blocks until at least `count` events have happened or `timeout` passes; true when they have.
    [[nodiscard]] bool waitForEvents(std::size_t count, std::chrono::milliseconds timeout) const;
    // The roles with a live connection now.
    [[nodiscard]] std::vector<std::string> attachedRoles() const;

    struct State; // the implementation's

private:
    explicit AttachEndpoint(std::shared_ptr<State> state);
    std::shared_ptr<State> state_;
};

// `avgen mcp --attach <socket>`: connects, sends the ticket from `AVGEN_ATTACH_TICKET` as the first line, then
// copies newline-delimited JSON between stdin/stdout and the socket until either side ends. No engine, no device,
// no file access, and no other argument: anything else on the command line is refused (exit 2) before it connects.
// Exit 0 when the stream ended, 2 for usage or a missing ticket, 3 when the socket cannot be reached.
[[nodiscard]] int runAttachRelay(int argc, char** argv);
[[nodiscard]] const char* attachRelayUsage();

} // namespace avgen::api
