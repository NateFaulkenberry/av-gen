"""A scripted Messages API stand-in for the live-chat checks (docs/live-chat). No account, nothing leaves the machine.

Usage: python3 -I claude_live_stub.py <port-file> <log.jsonl>

The main thread (ROLE=MAIN in its system prompt) does what the person's messages tell it: a user message carries
`CMD#<id> <verb> <args>`, each run once.
  status                 a short text answer
  ping <s>               calls its own server's ping, which sleeps <s> seconds
  agents art:<s>x<n> ..  starts one agent per word, in one message; each makes <n> pings of <s> seconds ("rate": answers 429);
                         "<s>x<n>s<t>": its report takes <t> seconds to begin
  stop <agent>           TaskStop on the agent started for that word ("art" or "art2")
  send <target> <text>   SendMessage; "@art" is that agent's id, anything else is used as written
  rate                   answers 429 from here on
  slow <s>               a text answer that takes <s> seconds to begin
Anything else (a tool result, an agent's report) gets a short text. An agent that reads "STEER" says so in its report.
"""
import json
import re
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT_FILE, LOG = sys.argv[1], sys.argv[2]
lock = threading.Lock()
done, counter = set(), [0]
TYPES = {"art": "ART", "engine": "ENGINE"}


def number():
    with lock:
        counter[0] += 1
        return counter[0]


def text_of(content):
    if isinstance(content, str):
        return content
    out = []
    for b in content or []:
        if isinstance(b, dict):
            out.append(b.get("text") or "")
            if b.get("type") == "tool_result":
                out.append(text_of(b.get("content")))
    return "\n".join(out)


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def log(self, **kw):
        kw["t"] = round(time.time(), 3)
        with lock, open(LOG, "a") as f:
            f.write(json.dumps(kw) + "\n")

    def do_HEAD(self):
        self.send_response(200)
        self.end_headers()

    def do_GET(self):
        self.plain(200, {})

    def plain(self, status, obj, extra=()):
        b = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("content-type", "application/json")
        self.send_header("content-length", str(len(b)))
        for k, v in extra:
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(b)

    def do_POST(self):
        raw = self.rfile.read(int(self.headers.get("content-length") or 0))
        body = json.loads(raw or b"{}")
        if "count_tokens" in self.path:
            return self.plain(200, {"input_tokens": 10})
        msgs = body.get("messages") or []
        found = re.findall(r"ROLE=(MAIN|ART|ENGINE)", text_of(body.get("system")))
        role = found[-1] if found else "OTHER"
        tools = [t.get("name") for t in body.get("tools") or [] if isinstance(t, dict)]
        user_text = "\n".join(text_of(m.get("content")) for m in msgs if m.get("role") != "assistant")
        self.log(kind="request", role=role, model=body.get("model"), tools=tools, messages=len(msgs),
                 last=text_of(msgs[-1].get("content"))[-1500:] if msgs else "")
        if role == "MAIN":
            blocks, delay = self.main(user_text)
        elif role == "OTHER":
            blocks, delay = [{"type": "text", "text": "ok"}], 0
        else:
            blocks, delay = self.agent(role, msgs, user_text)
        if blocks is None:
            return self.plain(429, {"type": "error", "error": {"type": "rate_limit_error", "message": "rate limited (stub)"}},
                              [("retry-after", "1")])
        time.sleep(delay)
        try:
            self.answer(body, blocks, role)
        except (BrokenPipeError, ConnectionResetError):
            self.log(kind="dropped", role=role)  # Claude Code cut the request off

    def main(self, user_text):
        ids = dict(re.findall(r"AGENT=(\w+)[\s\S]{0,40}?id=(\w+)", user_text))
        blocks, delay, said = [], 0, []
        if re.search(r"CMD#\w+ rate", user_text):
            return None, 0
        for cid, verb, args in re.findall(r"CMD#(\w+) (\w+) ?([^\n<\"\\]*)", user_text):
            with lock:
                if cid in done:
                    continue
                done.add(cid)
            self.log(kind="command", id=cid, verb=verb, args=args)
            w = args.split()
            if verb == "ping":
                blocks.append(self.use("mcp__avgen__ping", {"sleep": float(w[0])}))
            elif verb == "agents":
                for word in w:
                    name, _, plan = word.partition(":")
                    kind = re.sub(r"\d+$", "", name)
                    blocks.append(self.use("Agent", {"description": name, "subagent_type": kind,
                                                     "prompt": "NAME=%s PLAN=%s" % (name, plan)}, "toolu_%s" % name))
            elif verb == "stop":
                blocks.append(self.use("TaskStop", {"task_id": self.agent_id(user_text, w[0])}))
            elif verb == "send":
                to = self.agent_id(user_text, w[0][1:]) if w[0].startswith("@") else w[0]
                blocks.append(self.use("SendMessage", {"to": to, "summary": "steer", "message": " ".join(w[1:])}))
            elif verb == "slow":
                delay = float(w[0])
                said.append("slow answer %s" % cid)
            else:
                said.append("answer %s" % cid)
        if said or not blocks:
            blocks.insert(0, {"type": "text", "text": "main: " + (", ".join(said) or "noted")})
        return blocks, delay

    def agent_id(self, text, name):
        # The launch results come back in the order of the calls; the driver writes the ids it saw in the stream here.
        try:
            with open(LOG + ".ids") as f:
                return json.load(f).get(name, "unknown-" + name)
        except (OSError, ValueError):
            return "unknown-" + name

    def agent(self, role, msgs, user_text):
        plan = re.findall(r"PLAN=(\S+)", user_text)[0]
        name = re.findall(r"NAME=(\w+)", user_text)[0]
        if plan == "rate":
            return None, 0
        plan, _, last = plan.partition("s")
        seconds, _, times = plan.partition("x")
        used = sum(1 for m in msgs if m.get("role") == "assistant" and isinstance(m.get("content"), list)
                   for b in m["content"] if b.get("type") == "tool_use")
        steered = "STEER" in user_text
        if steered:
            self.log(kind="steered", name=name, pings=used)
        if used < int(times or 1) and not steered:
            return [self.use("mcp__avgen-%s__ping" % role.lower(), {"sleep": float(seconds)}, "toolu_%s_call%d" % (name, used))], 0
        return [{"type": "text", "text": "%s report%s" % (name, " (steered)" if steered else "")}], 0 if steered else float(last or 0)

    def use(self, tool, arguments, ident=None):
        return {"type": "tool_use", "id": ident or "toolu_m%d" % number(), "name": tool, "input": arguments}

    def answer(self, body, blocks, role):
        usage = {"MAIN": (11, 3), "ART": (22, 4), "ENGINE": (33, 5)}.get(role, (5, 2))
        stop = "tool_use" if any(b["type"] == "tool_use" for b in blocks) else "end_turn"
        self.send_response(200)
        self.send_header("content-type", "text/event-stream")
        self.end_headers()

        def ev(name, **data):
            self.wfile.write(("event: %s\ndata: %s\n\n" % (name, json.dumps(dict(type=name, **data)))).encode())

        ev("message_start", message={"id": "msg_stub%d" % number(), "type": "message", "role": "assistant", "content": [],
                                     "model": body.get("model", "stub"), "stop_reason": None, "stop_sequence": None,
                                     "usage": {"input_tokens": usage[0], "output_tokens": 0}})
        for i, b in enumerate(blocks):
            if b["type"] == "text":
                ev("content_block_start", index=i, content_block={"type": "text", "text": ""})
                ev("content_block_delta", index=i, delta={"type": "text_delta", "text": b["text"]})
            else:
                ev("content_block_start", index=i, content_block=dict(b, input={}))
                ev("content_block_delta", index=i, delta={"type": "input_json_delta", "partial_json": json.dumps(b["input"])})
            ev("content_block_stop", index=i)
        ev("message_delta", delta={"stop_reason": stop, "stop_sequence": None}, usage={"output_tokens": usage[1]})
        ev("message_stop")
        self.wfile.flush()


server = ThreadingHTTPServer(("127.0.0.1", 0), H)
server.daemon_threads = True
with open(PORT_FILE, "w") as f:
    f.write(str(server.server_address[1]))
server.serve_forever()
