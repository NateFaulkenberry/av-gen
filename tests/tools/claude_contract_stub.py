"""U-20's [.claude-cli] contract test: a local stand-in for the Messages API, so the REAL Claude Code runs with no
Anthropic account and no request leaves the machine (the Claude accounts plan's probe method, extended).

Usage: python3 -I claude_contract_stub.py <port-file> <log.jsonl>

Binds 127.0.0.1 on a free port and writes the port to <port-file>. Every request is logged (path and body, never an
auth header). POST .../messages:
  - the first request of the conversation is answered with a tool_use for mcp__avgen__project_get_state (so Claude
    Code calls AV Gen's attach endpoint), after a ToolSearch for it when Claude Code defers its MCP tools;
  - any other request is answered with text naming how many messages it carried and the first words of each user
    text, so a resumed conversation's context is visible in the reply itself.
Streams SSE when the request asks for it.
"""

import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT_FILE = sys.argv[1]
LOG = sys.argv[2]
TOOL = "mcp__avgen__project_get_state"


def user_texts(messages):
    out = []
    for m in messages:
        if m.get("role") != "user":
            continue
        c = m.get("content")
        if isinstance(c, str):
            out.append(c)
            continue
        if any(b.get("type") == "tool_result" for b in c or []):
            continue  # a tool's answer (and Claude Code's own note beside it), not the person's words
        for b in c or []:
            if b.get("type") == "text" and not b.get("text", "").startswith("<system-reminder>"):
                out.append(b["text"])
    return out


def last_user_has_tool_result(messages):
    for m in reversed(messages):
        if m.get("role") != "user":
            continue
        c = m.get("content")
        return isinstance(c, list) and any(b.get("type") == "tool_result" for b in c)
    return False


def any_tool_use(messages, name):
    for m in messages:
        c = m.get("content")
        if m.get("role") == "assistant" and isinstance(c, list):
            if any(b.get("type") == "tool_use" and b.get("name") == name for b in c):
                return True
    return False


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def _log(self, body):
        with open(LOG, "a") as f:
            f.write(json.dumps({"method": self.command, "path": self.path, "body": body}) + "\n")

    def do_HEAD(self):
        self._log(None)
        self.send_response(200)
        self.end_headers()

    def do_GET(self):
        self._log(None)
        self._json({})

    def do_POST(self):
        n = int(self.headers.get("content-length") or 0)
        raw = self.rfile.read(n)
        try:
            body = json.loads(raw)
        except ValueError:
            body = {"_raw": raw[:2000].decode("utf-8", "replace")}
        self._log(body)
        if "count_tokens" in self.path:
            self._json({"input_tokens": 10})
            return
        msgs = body.get("messages") or []
        tools = [t.get("name") for t in body.get("tools") or [] if isinstance(t, dict)]
        model = body.get("model", "stub-model")
        usage = {"input_tokens": 10, "output_tokens": 5}
        first = len(user_texts(msgs)) == 1
        searched = any_tool_use(msgs, "ToolSearch")
        called = any_tool_use(msgs, TOOL)
        if first and not called and TOOL in tools and (searched or "ToolSearch" not in tools):
            blocks = [{"type": "tool_use", "id": "toolu_contract_1", "name": TOOL, "input": {}}]
            stop = "tool_use"
        elif first and not called and not searched and "ToolSearch" in tools:
            # Claude Code defers MCP tools behind its tool search when there are many: load ours first.
            blocks = [{"type": "tool_use", "id": "toolu_contract_0", "name": "ToolSearch",
                       "input": {"query": "select:" + TOOL, "max_results": 1}}]
            stop = "tool_use"
        else:
            users = [t.strip()[:60] for t in user_texts(msgs)]
            text = f"stub: request carried {len(msgs)} messages; user texts: {users}"
            blocks = [{"type": "text", "text": text}]
            stop = "end_turn"
        if body.get("stream"):
            self.send_response(200)
            self.send_header("content-type", "text/event-stream")
            self.end_headers()

            def ev(name, data):
                self.wfile.write(f"event: {name}\ndata: {json.dumps(data)}\n\n".encode())

            ev("message_start", {"type": "message_start", "message": {"id": "msg_stub", "type": "message",
                "role": "assistant", "model": model, "content": [], "stop_reason": None, "stop_sequence": None,
                "usage": usage}})
            for i, b in enumerate(blocks):
                if b["type"] == "text":
                    ev("content_block_start", {"type": "content_block_start", "index": i,
                        "content_block": {"type": "text", "text": ""}})
                    ev("content_block_delta", {"type": "content_block_delta", "index": i,
                        "delta": {"type": "text_delta", "text": b["text"]}})
                else:
                    ev("content_block_start", {"type": "content_block_start", "index": i,
                        "content_block": {"type": "tool_use", "id": b["id"], "name": b["name"], "input": {}}})
                    ev("content_block_delta", {"type": "content_block_delta", "index": i,
                        "delta": {"type": "input_json_delta", "partial_json": json.dumps(b["input"])}})
                ev("content_block_stop", {"type": "content_block_stop", "index": i})
            ev("message_delta", {"type": "message_delta", "delta": {"stop_reason": stop, "stop_sequence": None},
                "usage": {"output_tokens": 5}})
            ev("message_stop", {"type": "message_stop"})
            self.wfile.flush()
        else:
            self._json({"id": "msg_stub", "type": "message", "role": "assistant", "model": model,
                        "content": blocks, "stop_reason": stop, "stop_sequence": None, "usage": usage})

    def _json(self, obj):
        b = json.dumps(obj).encode()
        self.send_response(200)
        self.send_header("content-type", "application/json")
        self.send_header("content-length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)


server = ThreadingHTTPServer(("127.0.0.1", 0), H)
with open(PORT_FILE, "w") as f:
    f.write(str(server.server_address[1]))
server.serve_forever()
