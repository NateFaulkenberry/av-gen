"""A scripted Messages API stand-in for the file-access contract check (ADR-3085..3089). Like claude_agents_stub.py it
needs no account and nothing leaves the machine: the model is a script, and Claude Code's own permission checks decide
what each tool call gets.

Usage: python3 -I claude_files_stub.py <port-file> <log.jsonl> <plan.json>

The plan: {"MAIN": [call, ...], "ENGINE": [call, ...], "ART": [call, ...], "delegate": ["engine", "art"]}. A call is
{"id": "<case id>", "name": "Read" | "Glob" | "Grep" | ..., "input": {...}}. The role of a request is read from a marker
in its system prompt: ROLE=MAIN (--append-system-prompt), ROLE=ENGINE or ROLE=ART (the agent definitions' prompts).

  MAIN    turn 1: every MAIN call in one message; turn 2: one Agent call per `delegate` entry; then a closing text.
  ENGINE  turn 1: every ENGINE call in one message; then a closing text. ART likewise.

"spill": true adds, to MAIN's first message, a call of mcp__avgen__big (case id m_spill), whose answer Claude Code saves
to a file; MAIN's next turn Reads the path Claude Code named (case id m_spill_read) before it delegates. Each request is
logged with "memory": whether its system prompt tells the model of an auto memory.

Every tool_result a request carries is logged once: {"kind": "result", "role", "id" (the case id), "is_error", "text"}.
"""
import json
import re
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT_FILE, LOG, PLAN = sys.argv[1], sys.argv[2], json.load(open(sys.argv[3]))
SEEN = set()


def flat(x):
    if isinstance(x, str):
        return x
    if isinstance(x, list):
        return " ".join(flat(b.get("text", "") if isinstance(b, dict) else b) for b in x)
    return ""


def blocks_of(messages, kind):
    out = []
    for m in messages:
        c = m.get("content")
        if isinstance(c, list):
            out += [b for b in c if isinstance(b, dict) and b.get("type") == kind]
    return out


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def _log(self, **kw):
        with open(LOG, "a") as f:
            f.write(json.dumps(kw) + "\n")

    def do_HEAD(self):
        self.send_response(200)
        self.end_headers()

    def do_GET(self):
        self._json({})

    def do_POST(self):
        raw = self.rfile.read(int(self.headers.get("content-length") or 0))
        try:
            body = json.loads(raw)
        except ValueError:
            body = {}
        if "count_tokens" in self.path:
            self._json({"input_tokens": 10})
            return
        msgs = body.get("messages") or []
        found = re.findall(r"ROLE=(MAIN|ART|ENGINE)", flat(body.get("system")))
        role = found[-1] if found else "OTHER"
        tools = [t.get("name") for t in body.get("tools") or [] if isinstance(t, dict)]
        if role == "OTHER":
            self._answer(body, [{"type": "text", "text": "ok"}], "end_turn")
            return
        system = flat(body.get("system"))
        self._log(kind="request", role=role, tools=tools,
                  memory=("auto memory" in system.lower()) or ("/memory/" in system))
        for r in blocks_of(msgs, "tool_result"):
            key = (role, r.get("tool_use_id"))
            if key in SEEN:
                continue
            SEEN.add(key)
            text = r.get("content")
            self._log(kind="result", role=role, id=r.get("tool_use_id"), is_error=bool(r.get("is_error")),
                      text=flat(text) if not isinstance(text, str) else text)
        uses = blocks_of(msgs, "tool_use")
        mine = PLAN.get(role, [])
        agent_tool = next((n for n in ("Agent", "Task") if n in tools), "Agent")
        if not uses and mine:
            blocks = [{"type": "tool_use", "id": c["id"], "name": c["name"], "input": c["input"]} for c in mine]
            if role == "MAIN" and PLAN.get("spill"):
                blocks.append({"type": "tool_use", "id": "m_spill", "name": "mcp__avgen__big", "input": {}})
            self._answer(body, blocks, "tool_use")
            return
        if role == "MAIN" and PLAN.get("spill") and not any(u.get("id") == "m_spill_read" for u in uses):
            spilled = [r for r in blocks_of(msgs, "tool_result") if r.get("tool_use_id") == "m_spill"]
            text = flat(spilled[0].get("content")) if spilled and not isinstance(spilled[0].get("content"), str) else (
                spilled[0].get("content") if spilled else "")
            found = re.search(r"(/[^\s]*tool-results/[^\s]+?\.(?:txt|json))", text or "")
            if found:
                self._answer(body, [{"type": "tool_use", "id": "m_spill_read", "name": "Read",
                                     "input": {"file_path": found.group(1), "limit": 8}}], "tool_use")
                return
        if role == "MAIN" and PLAN.get("delegate") and not any(u.get("name") in ("Agent", "Task") for u in uses):
            blocks = [{"type": "tool_use", "id": "agent_%s" % k, "name": agent_tool,
                       "input": {"description": "probe " + k, "prompt": "ROLE=%s probe" % k.upper(), "subagent_type": k}}
                      for k in PLAN["delegate"]]
            self._answer(body, blocks, "tool_use")
            return
        self._answer(body, [{"type": "text", "text": "%s: done" % role.lower()}], "end_turn")

    def _answer(self, body, blocks, stop):
        model = body.get("model", "stub-model")
        self.send_response(200)
        self.send_header("content-type", "text/event-stream")
        self.end_headers()

        def ev(name, data):
            self.wfile.write(f"event: {name}\ndata: {json.dumps(data)}\n\n".encode())

        u = {"input_tokens": 5, "output_tokens": 2}
        ev("message_start", {"type": "message_start", "message": {"id": "msg_stub", "type": "message", "role": "assistant",
            "model": model, "content": [], "stop_reason": None, "stop_sequence": None, "usage": u}})
        for i, b in enumerate(blocks):
            if b["type"] == "text":
                ev("content_block_start", {"type": "content_block_start", "index": i, "content_block": {"type": "text", "text": ""}})
                ev("content_block_delta", {"type": "content_block_delta", "index": i, "delta": {"type": "text_delta", "text": b["text"]}})
            else:
                ev("content_block_start", {"type": "content_block_start", "index": i,
                    "content_block": {"type": "tool_use", "id": b["id"], "name": b["name"], "input": {}}})
                ev("content_block_delta", {"type": "content_block_delta", "index": i,
                    "delta": {"type": "input_json_delta", "partial_json": json.dumps(b["input"])}})
            ev("content_block_stop", {"type": "content_block_stop", "index": i})
        ev("message_delta", {"type": "message_delta", "delta": {"stop_reason": stop, "stop_sequence": None}, "usage": {"output_tokens": 2}})
        ev("message_stop", {"type": "message_stop"})
        self.wfile.flush()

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
