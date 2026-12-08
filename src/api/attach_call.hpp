#pragma once

// ADR-2321: the call hook of the attach endpoint (api/attach_endpoint.hpp). A `tools/call` that arrives over an
// attached connection is handed to Studio's tool runner through this hook instead of going straight to
// `Session::call`, so the runner keeps its transaction per iteration, its proposals and its deferred work.
//
//   - The hook is invoked on the HOST thread (the frame loop), once per call, and must return promptly: deferred
//     work goes elsewhere and answers later.
//   - `reply` may be called once, later, from any thread; the server writes the answer to the connection that
//     asked. A second call, or a call after the connection closed, does nothing.
//   - A connection that closes, a `notifications/cancelled` for the request, and the endpoint stopping all fire
//     `cancel`.
//   - `role` is the one bound to the connection's ticket, never anything the client said.

#include "ai/tool_context.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <string>

namespace avgen::api {

struct AttachCall {
    std::string role;
    nlohmann::json requestId; // the JSON-RPC id of the `tools/call`
    std::string tool;         // the catalogue name (`scene.create_node`), not the MCP name
    nlohmann::json arguments; // an object
    // ADR-2413: `_meta["claudecode/toolUseId"]`, the id of the `tool_use` block Claude Code is running this call for.
    // A LABEL the runner joins to the stream it reads itself; it is never trusted as an identity (the role above is).
    std::string toolUseId;
    ai::CancelToken cancel;
};

// `result` is the call envelope (`CallResult::toWire()`); the server shapes it for MCP.
using AttachReply = std::function<void(nlohmann::json result)>;
using AttachCallHook = std::function<void(const AttachCall& call, AttachReply reply)>;

} // namespace avgen::api
