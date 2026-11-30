# ADR-2321: The attach endpoint: an AF_UNIX MCP socket into Studio's assistant session, and its relay

- Status: Accepted (2026-11-29), eng/claude-attach (U-17; plan `114-studio-ui-overhaul/05-claude-accounts/PLAN.md`
  §2.2-2.4, §8)
- Code: `api/attach_endpoint.*` (`AttachEndpoint`, `attachOffersTool`, `processStartTime`), `api/attach_relay.cpp`
  (`runAttachRelay`, depending on nothing but the C library),
  `api/attach_call.hpp` (`AttachCall`, `AttachCallHook`), `api/jsonrpc_server.*` (`ProtocolServer`,
  `ProtocolServerOptions`), `app/main.cpp` (`avgen mcp --attach`)
- Tests: `tests/unit/test_api_attach.cpp` `[attach][adr2321]`, with the helper `tests/tools/attach_helper.cpp`

## Context

Studio's assistant becomes unmodified Claude Code (`claude -p`), a child process Studio spawns. Claude Code reaches
tools only through MCP servers it starts itself. Nothing let another process reach Studio's host (readiness E39). The
attach endpoint is the narrow fix: it serves the assistant session Studio already has, to that one child, and
nothing else.

## Alternatives considered

1. A TCP port on localhost.
2. A second `avgen mcp` process with its own engine (the S8 headless path).
3. An AF_UNIX socket in a private folder, with a relay that Claude Code starts as its MCP server.

## Decision

1. **Transport.** `AttachEndpoint::start` makes a run folder (`mkdtemp`, mode 0700, checked to be this user's) under
   the folder Studio names (its own temporary folder) and listens on `<run>/s`, an AF_UNIX stream socket (mode 0600).
   Every descriptor is close-on-exec, so the listening socket never leaks into the child. One endpoint per child.
2. **Peer check, on every accept, before the ticket is read:**
   - the peer's uid (`getpeereid`; Linux `SO_PEERCRED`) is this process's effective uid;
   - the child is registered (`registerChild(pid, startTime)`; a connection that arrives first waits for it up to the
     handshake timeout), and its start time now is the one recorded at spawn: a reused pid fails;
   - the peer's pid (`LOCAL_PEERPID`; Linux `SO_PEERCRED`), walked up its parents, reaches the child.
3. **Tickets.** `issueTicket(role)` mints 32 bytes from `getentropy` as 64 hex characters, one per role per endpoint.
   The relay's first line is the ticket. It is compared in constant time against every ticket, so the timing says
   nothing about which one matched. The role is the ticket's; nothing the client sends (its `clientInfo`, any
   `_meta`) can claim one. A successful handshake spends the ticket, so a second connection for the role is refused
   (`role-connected` while the first lives, `ticket-used` after). A refused peer does not spend it.
4. **The relay.** `avgen mcp --attach <socket>` takes exactly that argument and no other; anything else is a usage
   error (exit 2) before it connects. It reads the ticket only from `AVGEN_ATTACH_TICKET` (never argv, which every
   process on the machine can read), unsets it, connects, sends it, and copies bytes both ways. End of stdin
   half-closes the socket. It starts no log, engine, device or file access. Studio passes the ticket in `mcp.json`'s
   `env` block.
5. **The server.** Each attached connection runs `ProtocolServer` (the `avgen serve` / `avgen mcp` server, now public
   and over any session) with `ServeProtocol::Mcp` on the borrowed assistant session. For a borrowed session it does
   not close the session at end of input, does not rename the session's client from `initialize`, adds no log sink
   to the global logger, and takes no job listener. `initialize` reports the role in `session.role`.
6. **The call hook.** With a hook installed, each `tools/call` becomes an `AttachCall {role, requestId, tool (the
   catalogue name), arguments, cancel}`, handed to the hook on the host thread (through the host queue, as every call
   is), with a `reply` that may be called once, later, from any thread. The reader keeps reading meanwhile. A reply
   after the connection ended is dropped (the output stream is closed under its lock before the fd is closed). A
   connection that closes cancels every call it still has in the hook; `notifications/cancelled` cancels one; the
   endpoint stopping cancels all. With no hook the server calls `Session::call` directly, with the connection's cancel
   token. `_meta` `avgen/transaction` and `avgen/irreversible` are refused on an attached connection: the runner owns
   transactions.
7. **Role filtering.** `attachOffersTool` never offers `transaction.*`, the project lifecycle (`project.create`,
   `project.open`, `project.close`, `project.save`, `project.save_as`) or the performance-mode setter
   (`session.set_performance_mode`, ADR-2320). `AttachOptions::offered(role, tool)` can only narrow further. A call to
   a tool the role is not offered is answered with the ordinary envelope, `PERMISSION_DENIED`, and runs nothing.
8. **End.** The socket and the run folder are removed on `stop()`, on destruction, and on the endpoint's own when the
   registered child exits (it checks the child's start time every `childPollInterval`; a zombie counts as gone).
   `stop()` releases a reader waiting for the host through the cancel token, so it is safe from the host thread
   (but not from inside the hook or a tool body).

## Threat model

- **Another user** cannot reach the socket (0700 folder) and is refused by uid if they could.
- **Another process of the same user** that is not under the child is refused by the descent check, even holding a
  ticket. Same-user code can read memory and the Keychain anyway (`ai/credentials.hpp`), so the aim is to keep the
  socket from being an easier door than that: no TCP port, no ticket on a command line, no listener after the child.
- **The child's own descendants** (Claude Code's other MCP servers, hooks) pass the descent check; the ticket stops
  them. The assistant gets no Bash (plan §2.2), so it cannot read the ticket from its own environment by shell.
- **Pid reuse** of the child is caught by its start time.
- **What an attached agent can do** is bounded by the assistant session's permissions (ADR-2320: no live control, no
  grants, no performance mode), the role filter, and the runner behind the hook.

## Rationale

AF_UNIX gives the kernel's answer to "who is this" (uid and pid), which TCP cannot. A relay keeps Claude Code
unmodified: it starts a stdio MCP server as it always does. Reusing the existing server keeps one MCP implementation.

## Consequences

- `ProtocolServer` is now the public face of the serve loop; `serve()` is a thin wrapper over it.
- Studio's later work (U-20): spawn the child with the run folder's `mcp.json`, register it, install the ToolRunner
  as the hook.

## Rejected alternatives

- TCP on localhost: any local process can connect, and the peer cannot be named.
- A separate engine process: it would not see the open project or share its undo.

## Revisit triggers

- E5 (the show hold in the engine), E7' (more roles: `avgen-engine`, `avgen-art`).
- Claude Code changing how it launches stdio MCP servers (the relay's process tree).
