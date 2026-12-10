"""A scripted Messages API stand-in for the Piece 0 subagent checks (the C2 plan, section 7). Like
claude_contract_stub.py it needs no account and nothing leaves the machine; unlike it, the model is a script.

Usage: python3 -I claude_agents_stub.py <port-file> <log.jsonl> <scenario>

The role of a request is read from a marker in its system prompt: ROLE=MAIN (--append-system-prompt), ROLE=ART or
ROLE=ENGINE (the agent definitions' prompts). Every request is logged: time, role, model, tool names, the number of
messages, the system-prompt markers, and the usage block it sent. Scenarios:
  single    main delegates once to `art`; art calls its server's ping; main closes.
  parallel  main delegates to `art` and `engine` in ONE message; each calls ping with sleep 3.
  twice     main delegates to `art` twice, one after the other; each art run calls ping.
  slow      like single, but the ping sleeps 60 s (for SIGINT and Stop).
  rate      like single, but art's request is answered with HTTP 429 (a usage limit).
  nest      like single, but art (given the Agent tool) delegates onward to engine: a nested agent.
  plain     no delegation: main just answers (the model and tool visibility checks read the log).
The model's answers carry a usage block with distinct token counts per role, so per-message usage can be read back.
"""
import json
import re
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT_FILE, LOG, SCENARIO = sys.argv[1], sys.argv[2], sys.argv[3]
USAGE = {"MAIN": (11, 3), "ART": (22, 4), "ENGINE": (33, 5)}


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
        kw["t"] = round(time.time(), 3)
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
        system = flat(body.get("system"))
        found = re.findall(r"ROLE=(MAIN|ART|ENGINE)", system)
        role = found[-1] if found else "OTHER"  # a request that is none of ours (title, summary, ...)
        tools = [t.get("name") for t in body.get("tools") or [] if isinstance(t, dict)]
        self._log(kind="request", role=role, model=body.get("model"), tools=tools, messages=len(msgs),
                  markers=found, path=self.path,
                  skills=[n for n in ("AVGEN-SKILL scene-authoring", "AVGEN-SKILL art-handoff") if n in raw.decode("utf-8", "replace")],
                  mentions=[n for n in ("mcp__avgen__ping", "mcp__avgen-art__ping", "mcp__avgen-engine__ping") if n in raw.decode("utf-8", "replace")])
        if role == "OTHER":
            self._answer(body, [{"type": "text", "text": "ok"}], "end_turn", (5, 2))
            return
        results = blocks_of(msgs, "tool_result")
        uses = blocks_of(msgs, "tool_use")
        agent_tool = next((n for n in ("Agent", "Task") if n in tools), "Agent")
        blocks, stop = None, "end_turn"
        if role == "MAIN":
            n_agent_uses = len([u for u in uses if u.get("name") in ("Agent", "Task")])
            if SCENARIO == "plain":
                blocks = [{"type": "text", "text": "main: plain answer"}]
            elif SCENARIO == "parallel" and n_agent_uses == 0:
                blocks, stop = [self._agent("art", "carve", 1), self._agent("engine", "wire", 2)], "tool_use"
            elif SCENARIO == "twice" and n_agent_uses < 2:
                blocks, stop = [self._agent("art", "carve %d" % (n_agent_uses + 1), n_agent_uses + 1)], "tool_use"
            elif SCENARIO in ("single", "slow", "rate", "nest") and n_agent_uses == 0:
                blocks, stop = [self._agent("art", "carve", 1)], "tool_use"
            else:
                blocks = [{"type": "text", "text": "main: all done after %d results" % len(results)}]
        else:
            server = "avgen-art" if role == "ART" else "avgen-engine"
            tool = "mcp__%s__ping" % server
            if SCENARIO == "rate" and role == "ART":
                self._log(kind="rate_limit", role=role)
                data = json.dumps({"type": "error", "error": {"type": "rate_limit_error", "message": "Number of request tokens has exceeded your per-minute rate limit"}}).encode()
                self.send_response(429)
                self.send_header("content-type", "application/json")
                self.send_header("retry-after", "1")
                self.send_header("content-length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
                return
            if SCENARIO == "nest" and role == "ART" and not any(u.get("name") in ("Agent", "Task") for u in uses):
                blocks, stop = [self._agent("engine", "nested wire", 9)], "tool_use"
            elif not any(u.get("name") == tool for u in uses):
                sleep = 60 if SCENARIO == "slow" else (3 if SCENARIO == "parallel" else 0)
                blocks = [{"type": "tool_use", "id": "toolu_%s_%d" % (role.lower(), len(msgs)), "name": tool, "input": {"sleep": sleep}}]
                stop = "tool_use"
            else:
                blocks = [{"type": "text", "text": "%s: finished" % role.lower()}]
        self._answer(body, blocks, stop, USAGE[role])

    def _agent(self, kind, desc, n):
        marker = {"art": "ART", "engine": "ENGINE"}[kind]
        return {"type": "tool_use", "id": "toolu_agent_%s_%d" % (kind, n), "name": "Agent",
                "input": {"description": desc, "prompt": "ROLE=%s please call ping" % marker, "subagent_type": kind}}

    def _answer(self, body, blocks, stop, usage):
        for b in blocks:
            if b["type"] == "tool_use" and b["name"] == "Agent" and "Agent" not in [t.get("name") for t in body.get("tools") or []]:
                b["name"] = "Task"
        u = {"input_tokens": usage[0], "output_tokens": usage[1]}
        model = body.get("model", "stub-model")
        self.send_response(200)
        self.send_header("content-type", "text/event-stream")
        self.end_headers()

        def ev(name, data):
            self.wfile.write(f"event: {name}\ndata: {json.dumps(data)}\n\n".encode())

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
        ev("message_delta", {"type": "message_delta", "delta": {"stop_reason": stop, "stop_sequence": None}, "usage": {"output_tokens": usage[1]}})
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
