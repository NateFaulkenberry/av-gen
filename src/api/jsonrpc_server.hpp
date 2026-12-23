#pragma once

// `avgen serve --stdio`: newline-delimited JSON-RPC 2.0 over a pair of file descriptors (ADR-2155, Engine API
// stage S2; 02-session-api.md sections 6, 9 and 10). The protocol is documented in docs/api/protocol.md, which is
// generated from the tables below (`protocolMarkdown`), so the document and the server cannot disagree.
//
// Threads:
//   - the HOST thread (the one `serve` is called on) owns the engine and runs `EngineHost::run`;
//   - the READER thread reads lines, parses them, validates the envelope and -- through `Session::call`, on its
//     own thread -- the tool arguments against the immutable registry, then waits for the host to run the body.
//     It never touches the engine. Requests are answered one at a time, in the order they arrive;
//   - every write (responses and notifications, from either thread) goes through one writer mutex, a whole line
//     at a time.
//
// A tool failure is a successful JSON-RPC response whose `result` is the envelope with `success: false`. Only a
// fault in the protocol itself -- a line that is not JSON, an envelope that is not JSON-RPC 2.0, an unknown
// method, malformed `params`, a call before `initialize` -- is a JSON-RPC error. An unknown TOOL is a tool result
// (`NOT_FOUND`), not an unknown method.
//
// Shutdown: a `shutdown` request, or end of input, closes the session on the host thread -- an open explicit
// transaction is rolled back -- and ends the loop. The project is never saved for the client.
//
// ADR-2162: the same loop speaks MCP (`avgen mcp`, `ServeProtocol::Mcp`). Only the method table and the shape of
// the answers differ, and the shapes come from api/mcp_shaper.hpp; the reader, the writer, the host thread, the
// argument checks and `Session::call` are this file's, for both protocols.

#include "ai/tool_api.hpp"
#include "api/attach_call.hpp"
#include "api/engine_host.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::api {

// The protocol's own version, separate from the API level (which versions the tool catalogue).
inline constexpr int kProtocolVersion = 1;
inline constexpr const char* kProtocolName = "avgen-jsonrpc";

// One row per method or notification the server knows, in the order the protocol document lists them.
struct RpcMethod {
    std::string_view name;
    std::string_view kind;   // "request" (client to server), "notification" (client to server, no reply) or
                             // "server notification" (server to client)
    std::string_view params; // what it takes
    std::string_view result; // what it answers
    std::string_view summary;
};
[[nodiscard]] std::span<const RpcMethod> rpcMethods();

// The JSON-RPC error codes the server answers with (02-session-api.md section 9).
inline constexpr int kParseError = -32700;
inline constexpr int kInvalidRequest = -32600;
inline constexpr int kMethodNotFound = -32601;
inline constexpr int kInvalidParams = -32602;
inline constexpr int kInternalError = -32603;
inline constexpr int kNotInitialized = -32002;

struct RpcErrorRow {
    int code;
    std::string_view name;
    std::string_view when;
};
[[nodiscard]] std::span<const RpcErrorRow> rpcErrors();

// docs/api/protocol.md (a generated artefact, api/describe.hpp).
[[nodiscard]] std::string protocolMarkdown();

// Which protocol the server speaks on the stream (ADR-2162).
enum class ServeProtocol : std::uint8_t {
    JsonRpc, // `avgen serve --stdio`: docs/api/protocol.md
    Mcp,     // `avgen mcp`: docs/api/mcp.md
};

struct ServeOptions {
    HostFlags flags;
    ServeProtocol protocol = ServeProtocol::JsonRpc;
    // Tools added beside the standard catalogue (a test's probe), as `SessionOptions::extraTools`.
    std::vector<ai::Tool> extraTools;
    // ADR-2159: the host's GPU half. Empty: a CPU host (render tools `UNAVAILABLE`).
    RenderBackendFactory renderBackend;
    // ADR-3204: the song-analysis providers (the app builds them); empty: not available.
    music::SongProviders songProviders;
};

// The server itself, over a session someone else owns: `serve` runs one over its own EngineHost; ADR-2321's attach
// endpoint runs one per attached connection over Studio's assistant session.
struct ProtocolServerOptions {
    ServeProtocol protocol = ServeProtocol::JsonRpc;
    // Reader thread, once input has ended (serve: stop the host loop).
    std::function<void()> onInputEnd;
    // Whether end of input (and `shutdown`) closes the session. False for a borrowed session.
    bool closeSessionAtEnd = true;
    // Engine log lines as notifications. Adds a sink to the global logger, so only for a server started before
    // other threads log (serve); never for a connection attached to a running Studio.
    bool forwardLog = true;
    // Job progress as notifications (the session's job table has one listener).
    bool jobNotifications = true;
    // Whether `initialize`'s clientInfo renames the session's client (ADR-2161). False for a borrowed session, whose
    // name is its owner's.
    bool identifyClient = true;
    // `outFd` is a socket: written with send() so a closed peer is an error, never SIGPIPE.
    bool socket = false;
    // ---- ADR-2321: an attached connection ----
    std::string role;                                   // the ticket's role; empty for serve
    std::function<bool(std::string_view tool)> offered; // what tools/list offers and tools/call accepts; empty: all
    AttachCallHook callHook;                            // empty: Session::call directly
    ai::CancelToken connectionCancel;                   // fired by the owner to release a waiting reader
};

class ProtocolServer {
public:
    ProtocolServer(Session& session, int inFd, int outFd, ProtocolServerOptions options);
    ~ProtocolServer(); // joins
    ProtocolServer(const ProtocolServer&) = delete;
    ProtocolServer& operator=(const ProtocolServer&) = delete;
    // Starts the reader thread.
    void start();
    // Waits for the reader to end (its input ended), cancels the calls still in the hook, and closes the output:
    // nothing is written to `outFd` after it, so its owner may close the fd. Closes neither fd.
    void join();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool started_ = false;
    bool joined_ = false;
};

// Runs a server reading requests from `inFd` and writing to `outFd` until `shutdown` or end of input, with the
// calling thread as the host thread. Returns 0, or 7 when the session could not be created. Closes neither fd.
[[nodiscard]] int serve(ServeOptions options, int inFd, int outFd);

// `avgen serve --stdio [--root d] [--read-root d] [--write-root d] [--allow-subprocess] [--allow-network]`, and with
// `ServeProtocol::Mcp` `avgen mcp [--stdio] [the same flags]`: protects stdout and serves stdin/stdout. Exit code
// 0, 2 for usage, 7 for a host failure.
[[nodiscard]] int runServeCommand(int argc, char** argv, RenderBackendFactory renderBackend = {},
                                  ServeProtocol protocol = ServeProtocol::JsonRpc,
                                  music::SongProviders songProviders = {});
[[nodiscard]] const char* serveUsage();
[[nodiscard]] const char* mcpUsage();

} // namespace avgen::api
