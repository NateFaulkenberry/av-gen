"""The live-chat checks (docs/live-chat): how the installed `claude` treats messages, background agents, stops and
steering while a request runs. It runs the REAL binary against claude_live_stub.py, so no account is reached.

Usage: python3 -I claude_live_probe.py <out-dir> <claude> <scenario> [--list]

Isolation, and there is no option to loosen it: HOME, CLAUDE_CONFIG_DIR and TMPDIR are new folders in <out-dir>; the
environment is built from nothing; the key is fake; and it runs under sandbox-exec, which lets it reach only the stub's
port and Unix sockets inside <out-dir>, write only inside <out-dir>, and read none of the person's ~/.claude,
~/.claude.json, Keychains or other sessions' sockets, nor ask the Keychain service.

One child at a time, in a group of its own. At the end every process whose command names <out-dir> must be gone.
Writes stream.jsonl (each line with `_t`), requests.jsonl, mcp.jsonl, hook.jsonl, timeline.txt and summary.json.
"""
import json
import os
import pwd
import select
import shutil
import signal
import subprocess
import sys
import threading
import time
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
PY = "/usr/bin/python3"


def cmd(i, text):
    return "CMD#%s %s" % (i, text)


# Event tests: each takes one stream event.
def is_result(m):
    return m.get("type") == "result"


def launched(n):
    seen = []

    def test(m):
        if m.get("subtype") == "task_started":
            seen.append(1)
        return len(seen) >= n
    return test


def ended(n):
    seen = []

    def test(m):
        if m.get("subtype") == "task_notification":
            seen.append(1)
        return len(seen) >= n
    return test


def main_call(m):
    return m.get("type") == "assistant" and not m.get("parent_tool_use_id") and "mcp__avgen__ping" in json.dumps(m)


# (wait for this event test or None, seconds after it, action, argument)
SCENARIOS = {
    "status": {"steps": [(None, 0, "say", cmd(1, "agents art:12 engine:6")), (launched(2), 3, "say", cmd(2, "status"))], "quiet": 12},
    "midturn": {"steps": [(None, 0, "say", cmd(1, "ping 8")), (main_call, 2, "say", cmd(2, "status")), (None, 1, "say", cmd(3, "status"))], "quiet": 5},
    "late": {"steps": [(None, 0, "say", cmd(1, "slow 6")), (None, 3, "say", cmd(2, "status"))], "quiet": 5},
    "absorb": {"steps": [(None, 0, "say", cmd(1, "agents art:3")), (launched(1), 1, "say", cmd(2, "ping 9"))], "quiet": 6},
    "together": {"steps": [(None, 0, "say", cmd(1, "agents art:5 engine:5"))], "quiet": 6},
    "slowwake": {"steps": [(None, 0, "say", cmd(1, "agents art:4")), (launched(1), 1, "say", cmd(2, "slow 10"))], "quiet": 6},
    "sigint": {"steps": [(None, 0, "say", cmd(1, "agents art:90 engine:90")), (launched(2), 2, "say", cmd(2, "ping 90")),
                         (main_call, 2, "say", cmd(3, "status")), (None, 1, "sigint", None)], "quiet": 12},
    "sigintidle": {"steps": [(None, 0, "say", cmd(1, "agents art:90 engine:90")), (is_result, 3, "sigint", None)], "quiet": 12},
    "interrupt": {"steps": [(None, 0, "say", cmd(1, "agents art:90 engine:90")), (launched(2), 2, "say", cmd(2, "ping 90")),
                            (main_call, 2, "say", cmd(3, "status")),
                            (None, 1, "control", {"subtype": "interrupt", "cancel_queued": True})], "quiet": 12},
    "stopone": {"steps": [(None, 0, "say", cmd(1, "agents art:90 engine:10")), (launched(2), 3, "say", cmd(2, "stop art"))], "quiet": 10},
    "steer": {"steps": [(None, 0, "say", cmd(1, "agents art:4x5")), (launched(1), 5, "say", cmd(2, "send @art STEER now"))], "quiet": 8, "hook": "guard"},
    "refuse": {"steps": [(None, 0, "say", cmd(1, "agents art:2 engine:40")), (ended(1), 3, "say", cmd(2, "send no-such-session-xyz STEER")),
                         (None, 3, "say", cmd(3, "send 00000000-0000-4000-8000-000000000000 STEER")), (None, 3, "say", cmd(4, "send main STEER")),
                         (None, 3, "say", cmd(5, "send @art STEER")), (None, 3, "say", cmd(6, "send engine STEER")),
                         (None, 3, "say", cmd(7, "send * STEER")), (None, 3, "say", cmd(8, "send uds:/tmp/no-such.sock STEER")),
                         (None, 3, "say", cmd(9, "send @engine STEER"))], "quiet": 10, "hook": "guard"},
    "cap": {"steps": [(None, 0, "say", cmd(1, "agents art:12 engine:12 art2:12"))], "quiet": 16},
    "rate": {"steps": [(None, 0, "say", cmd(1, "agents art:rate"))], "quiet": 25, "retries": "2"},
    "resume": {"steps": [(None, 0, "say", cmd(1, "agents art:90 engine:90")), (is_result, 3, "kill", None),
                         (None, 1, "relaunch", None), (None, 0, "say", cmd(2, "status"))], "quiet": 12},
    "merge": {"steps": [(None, 0, "say", cmd(1, "agents art:3 engine:3")), (launched(2), 1, "say", cmd(2, "ping 9"))], "quiet": 6},
    "steerlate": {"steps": [(None, 0, "say", cmd(1, "agents art:2x1s8")), (launched(1), 5, "say", cmd(2, "send @art STEER now"))], "quiet": 10, "hook": "guard"},
    "mainrate": {"steps": [(None, 0, "say", cmd(1, "agents art:12 engine:40")), (launched(2), 2, "say", cmd(2, "rate"))], "quiet": 12, "retries": "2"},
    # As Studio would ship it: SendMessage is not offered. The cap (2) is full when one is stopped and replaced.
    "replace": {"steps": [(None, 0, "say", cmd(1, "agents art:60 engine:12")), (launched(2), 3, "say", cmd(2, "stop art") + "\n" + cmd(3, "agents art2:3"))],
                "quiet": 6, "nosend": True},
    # The input closes with messages still queued, in a turn and while an agent works.
    "closequeued": {"steps": [(None, 0, "say", cmd(1, "ping 6")), (main_call, 1, "say", cmd(2, "status")), (None, 1, "say", cmd(3, "slow 3")),
                              (None, 0, "close", None)], "quiet": 8},
    "closeagents": {"steps": [(None, 0, "say", cmd(1, "agents art:8")), (launched(1), 2, "say", cmd(2, "slow 3")), (None, 0, "close", None)], "quiet": 8},
    "killqueued": {"steps": [(None, 0, "say", cmd(1, "ping 30")), (main_call, 2, "say", cmd(2, "status")), (None, 1, "kill", None),
                             (None, 1, "relaunch", None), (None, 0, "say", cmd(3, "status"))], "quiet": 6},
    "stopthensend": {"steps": [(None, 0, "say", cmd(1, "agents art:60")), (launched(1), 3, "say", cmd(2, "stop art")),
                               (ended(1), 3, "say", cmd(3, "send @art STEER"))], "quiet": 6, "hook": "guard", "strict": True},
    "slash": {"steps": [(None, 0, "say", "/help @nothing.txt " + cmd(1, "status"))], "quiet": 4},
}
# The hook fails in each way it can; the target is an agent that IS running, so only the hook stands in the way.
# "strict-": SendMessage is not in --allowedTools, so it would run only on the hook's word if it needed permission (it does not).
for how in ("crash", "missing", "timeout", "garbage", "silent", "nolist", "stale", "othersession", "none"):
    for kind in ("hook-", "strict-"):
        SCENARIOS[kind + how] = {"steps": [(None, 0, "say", cmd(1, "agents art:6x3")), (launched(1), 4, "say", cmd(2, "send @art STEER now"))],
                                 "quiet": 4, "hook": how, "strict": kind == "strict-"}
for name in ("steer", "refuse", "steerlate"):
    SCENARIOS["strict-" + name] = dict(SCENARIOS[name], strict=True)

GUARD = r'''
import json, os, sys, time
how, listing, log = sys.argv[1:4]
call = json.load(sys.stdin)
to = str((call.get("tool_input") or {}).get("to"))
def note(v):
    open(log, "a").write(json.dumps({"t": time.time(), "to": to, "verdict": v, "agent_id": call.get("agent_id")}) + "\n")
if how == "crash":
    note("crash"); sys.exit(1)
if how == "silent":
    note("silent"); sys.exit(0)
if how == "timeout":
    note("hang"); time.sleep(60)
if how == "garbage":
    note("garbage"); print("{not json"); sys.exit(0)
try:
    j = json.load(open(listing))
    ok = j["session"] == call["session_id"] and 0 <= time.time() - j["written"] < 10 and to in j["running"]
except Exception as e:
    ok = False
note("allow" if ok else "refuse")
if not ok:
    sys.stderr.write("only an agent that is running for this request can be messaged; start a new one instead")
    sys.exit(2)
print(json.dumps({"hookSpecificOutput": {"hookEventName": "PreToolUse", "permissionDecision": "allow"}}))
'''


class Probe:
    def __init__(self, out, claude, name):
        self.out, self.claude, self.name, self.sc = os.path.realpath(out), os.path.realpath(claude), name, SCENARIOS[name]
        shutil.rmtree(self.out, ignore_errors=True)
        for d in ("home", "account", "tmp", "project"):
            os.makedirs(self.p(d), mode=0o700)
        self.t0, self.events, self.sent, self.ids, self.running, self.err = time.time(), [], {}, {}, {}, []
        self.session, self.child, self.exits, self.notes = str(uuid.uuid4()), None, [], []
        self.hook, self.state, self.count = self.sc.get("hook"), "running", None

    def p(self, *a):
        return os.path.join(self.out, *a)

    def now(self):
        return round(time.time() - self.t0, 2)

    def note(self, text):
        self.notes.append((self.now(), text))

    def write(self, name, text, mode=0o600):
        with open(self.p(name), "w") as f:
            f.write(text)
        os.chmod(self.p(name), mode)
        return self.p(name)

    def profile(self, port):
        home = os.path.realpath(pwd.getpwuid(os.getuid()).pw_dir)
        q = json.dumps
        return "\n".join([
            "(version 1)", "(allow default)",
            "(deny network*)",
            '(allow network-outbound (remote ip "localhost:%d"))' % port,
            "(allow network* (local unix-socket (subpath %s)))" % q(self.out),
            "(allow network* (remote unix-socket (subpath %s)))" % q(self.out),
            "(deny file-write*)",
            '(allow file-write* (subpath %s) (literal "/dev/null") (literal "/dev/tty") (literal "/dev/dtracehelper"))' % q(self.out),
            "(deny file-read* (subpath %s) (prefix %s) (subpath %s) (prefix \"/private/tmp/cc-socks-\"))"
            % (q(home + "/.claude"), q(home + "/.claude.json"), q(home + "/Library/Keychains")),
            '(deny mach-lookup (global-name "com.apple.SecurityServer") (global-name "com.apple.securityd.xpc") (global-name "com.apple.secd"))',
        ]) + "\n"

    def prepare(self, port):
        self.sb = self.write("sandbox.sb", self.profile(port))
        helper = self.write("fake-key.sh", "#!/bin/sh\necho sk-ant-contract-not-a-real-key\n", 0o700)
        self.write("account/settings.json", json.dumps({"apiKeyHelper": helper}))
        def server(n):
            return {"type": "stdio", "command": PY, "args": ["-I", os.path.join(HERE, "claude_fake_mcp.py"), n, self.p("mcp.jsonl")]}
        self.write("mcp.json", json.dumps({"mcpServers": {"avgen": server("avgen")}}))
        self.write("agents.json", json.dumps({k: {
            "description": "The %s agent." % k, "prompt": "ROLE=%s." % k.upper(), "tools": ["mcp__avgen-%s__*" % k, "Read"],
            "mcpServers": [{"avgen-%s" % k: server("avgen-%s" % k)}], "model": "haiku", "background": True} for k in ("art", "engine")}))
        settings = {"crossSessionInbound": "refuse"}
        if self.hook and self.hook != "none":
            guard = self.write("guard.py", GUARD) if self.hook != "missing" else self.p("not-there.py")
            settings["hooks"] = {"PreToolUse": [{"matcher": "SendMessage", "hooks": [
                {"type": "command", "command": PY, "args": ["-I", guard, self.hook, self.p("running.json"), self.p("hook.jsonl")], "timeout": 3 if self.hook == "timeout" else 20, "onFailure": "block"}]}]}
        self.write("settings.json", json.dumps(settings))
        self.env = {"PATH": "/usr/bin:/bin", "HOME": self.p("home"), "TMPDIR": self.p("tmp"), "LANG": "en_US.UTF-8", "SHELL": "/bin/sh",
                    "USER": "probe", "CLAUDE_CONFIG_DIR": self.p("account"), "CLAUDE_CODE_TMPDIR": self.p("tmp"),
                    "ANTHROPIC_BASE_URL": "http://127.0.0.1:%d" % port,
                    "CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC": "1", "DISABLE_UPDATES": "1",
                    "CLAUDE_CODE_PROJECT_DIR_NAME": "p-probe", "CLAUDE_CODE_DISABLE_AUTO_MEMORY": "1",
                    "CLAUDE_CODE_MCP_TOOL_IDLE_TIMEOUT": "0", "CLAUDE_CODE_MCP_AUTO_BACKGROUND_MS": "0", "CLAUDE_CODE_FORK_SUBAGENT": "0",
                    "CLAUDE_CODE_EMIT_SESSION_STATE_EVENTS": "1", "CLAUDE_CODE_MAX_SUBAGENT_SPAWN_DEPTH": "1",
                    "CLAUDE_CODE_MAX_CONCURRENT_SUBAGENTS": "2"}
        if "retries" in self.sc:
            self.env["CLAUDE_CODE_MAX_RETRIES"] = self.sc["retries"]

    def launch(self, resume=False):
        argv = ["/usr/bin/sandbox-exec", "-f", self.sb, self.claude, "-p", "--input-format", "stream-json", "--output-format", "stream-json",
                "--verbose", "--replay-user-messages", "--model", "haiku", "--mcp-config", self.p("mcp.json"), "--strict-mcp-config",
                "--setting-sources", "user", "--settings", self.p("settings.json"),
                "--tools", "Read,Glob,Grep,Task,ToolSearch,WebSearch,WebFetch,TaskStop" + ("" if self.sc.get("nosend") else ",SendMessage"),
                "--allowedTools", "mcp__avgen__*,mcp__avgen-art__*,mcp__avgen-engine__*,TaskStop" + ("" if self.sc.get("strict") or self.sc.get("nosend") else ",SendMessage"),
                "--permission-mode", "dontAsk", "--permission-prompts", "none", "--append-system-prompt", "ROLE=MAIN",
                "--add-dir", self.p("project"), "--agents", self.p("agents.json")]
        argv += ["--resume", self.p("account", "projects", "p-probe", self.session + ".jsonl")] if resume else ["--session-id", self.session]
        self.child = subprocess.Popen(argv, cwd=self.p("project"), env=self.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, start_new_session=True)
        self.note("launched pid %d%s" % (self.child.pid, " (resume)" if resume else ""))
        c = self.child
        threading.Thread(target=lambda: self.err.extend(c.stderr.read().decode("utf-8", "replace").splitlines()[-20:]), daemon=True).start()

    def line(self, obj):
        try:
            self.child.stdin.write((json.dumps(obj) + "\n").encode())
            self.child.stdin.flush()
        except (BrokenPipeError, ValueError) as e:
            self.note("write failed: %s" % e)

    def act(self, what, arg):
        if what == "say":
            u = str(uuid.uuid4())
            self.sent[u] = arg
            self.note("SENT %s" % arg)
            self.line({"type": "user", "uuid": u, "priority": "next", "origin": {"kind": "human"}, "client_composed": True,
                       "parent_tool_use_id": None, "message": {"role": "user", "content": [{"type": "text", "text": arg}]}})
        elif what == "control":
            self.note("CONTROL %s" % arg)
            self.line({"type": "control_request", "request_id": "r1", "request": arg})
        elif what == "sigint":
            # As Studio does: the child itself. sandbox-exec replaces itself with claude, so the pid is claude's.
            self.note("SIGINT; processes before: %d" % len(self.left()))
            os.kill(self.child.pid, signal.SIGINT)
        elif what == "kill":
            self.note("KILL group")
            os.killpg(self.child.pid, signal.SIGKILL)
            self.child.wait()
            self.running.clear()
        elif what == "close":
            self.note("CLOSE input")
            self.child.stdin.close()
        elif what == "relaunch":
            self.launch(resume=True)

    def left(self):
        ps = subprocess.run(["/bin/ps", "-axo", "pid=,ppid=,command="], capture_output=True, text=True).stdout.splitlines()
        mine = {str(os.getpid()), str(self.stub.pid)}
        return [x.strip()[:160] for x in ps if self.out in x and x.split()[0] not in mine and "claude_live_probe" not in x]

    def listing(self):
        """What Studio would keep in its run folder: the agents running now, refreshed while they run."""
        if self.hook in (None, "nolist"):
            return
        data = {"session": self.session, "written": time.time(), "running": sorted(self.running)}
        if self.hook == "stale":
            data["written"] -= 3600
        if self.hook == "othersession":
            data["session"] = str(uuid.uuid4())
        tmp = self.write("running.tmp", json.dumps(data))
        os.replace(tmp, self.p("running.json"))

    def observe(self, m):
        s = m.get("subtype")
        if s == "session_state_changed":
            self.state = m["state"]
        if s == "task_started" and m.get("task_type") == "local_agent":
            self.running[m["task_id"]] = m.get("description")
            self.ids.setdefault(m.get("description"), m["task_id"])
            with open(self.p("requests.jsonl.ids"), "w") as f:
                json.dump(self.ids, f)
        elif s == "task_notification":
            self.running.pop(m.get("task_id"), None)
        self.listing()

    def run(self):
        self.stub = subprocess.Popen([PY, "-I", os.path.join(HERE, "claude_live_stub.py"), self.p("port"), self.p("requests.jsonl")])
        while not (os.path.exists(self.p("port")) and open(self.p("port")).read()):
            time.sleep(0.05)
        try:
            self.prepare(int(open(self.p("port")).read()))
            self.launch()
            self.loop()
        finally:
            self.finish()

    def loop(self):
        steps, buffer = list(self.sc["steps"]), b""
        ready = time.time() if steps[0][0] is None else None
        last, deadline, listed = time.time(), time.time() + 240, 0.0
        raw = open(self.p("stream.jsonl"), "w")
        while time.time() < deadline:
            if time.time() - listed > 1:
                listed = time.time()
                self.listing()
                n = len(self.left())
                if n != self.count:
                    self.count = n
                    self.note("processes: %d" % n)
            while steps and ready is not None and time.time() >= ready + steps[0][1]:
                _, _, what, arg = steps.pop(0)
                self.act(what, arg)
                if what == "relaunch":
                    buffer = b""
                last = time.time()
                ready = time.time() if steps and steps[0][0] is None else None
            if self.child.poll() is not None and not steps:
                self.note("child exited %s" % self.child.returncode)
            fd = self.child.stdout
            r, _, _ = select.select([fd], [], [], 0.05) if self.child.poll() is None or not steps else ([], [], [])
            if r:
                chunk = os.read(fd.fileno(), 65536)
                if not chunk:
                    if not steps:
                        break
                    time.sleep(0.05)
                buffer += chunk
                while b"\n" in buffer:
                    line, buffer = buffer.split(b"\n", 1)
                    try:
                        m = json.loads(line)
                    except ValueError:
                        continue
                    m["_t"], last = self.now(), time.time()
                    raw.write(json.dumps(m) + "\n")
                    self.events.append(m)
                    self.observe(m)
                    if steps and ready is None and steps[0][0](m):
                        ready = time.time()
            elif not steps and not self.running and self.state == "idle" and time.time() - last > self.sc["quiet"]:
                break
            elif not steps and time.time() - last > 100:
                self.note("gave up: silent for 100 s")
                break
        raw.close()

    def finish(self):
        self.note("before the end: exit=%s, processes: %d" % (self.child.poll() if self.child else None, len(self.left())))
        if self.child and self.child.poll() is None:
            t = time.time()
            self.child.stdin.close()
            try:
                self.child.wait(10)
                self.note("input closed: exit %s after %.1f s" % (self.child.returncode, time.time() - t))
            except subprocess.TimeoutExpired:
                self.note("input closed: still there after 10 s; its group is killed")
        if self.child:
            try:
                os.killpg(self.child.pid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                pass
            self.child.wait()
        time.sleep(0.5)
        left = self.left()
        self.stub.terminate()
        self.stub.wait()
        self.note("LEFT RUNNING: %s" % (left or "nothing"))
        lines = [(t, "      " + x) for t, x in self.notes] + [(m["_t"], self.short(m)) for m in self.events]
        for name in ("mcp.jsonl", "requests.jsonl", "hook.jsonl"):
            if os.path.exists(self.p(name)):
                for x in map(json.loads, open(self.p(name))):
                    if name == "mcp.jsonl" and x["event"] in ("initialize", "tools_list"):
                        continue
                    lines.append((round(x["t"] - self.t0, 2), "    [%s] %s" % (name.split(".")[0], self.brief(x))))
        lines.sort(key=lambda x: x[0])
        text = "\n".join("%7.2f %s" % x for x in lines) + "\nstderr: %s\n" % self.err
        self.write("timeline.txt", text)
        self.write("summary.json", json.dumps({"scenario": self.name, "left": left, "ids": self.ids, "sent": self.sent}))
        print(text)

    def brief(self, x):
        if "event" in x:
            return "%s %s pid=%d %s" % (x["event"], x["server"], x["pid"], json.dumps(x["params"].get("_meta")) if "params" in x else "")
        if "verdict" in x:
            return "%s -> %s" % (x["to"], x["verdict"])
        if x.get("kind") == "request":
            return "%s request, %d messages, tools=%d last=%r" % (x["role"], x["messages"], len(x["tools"]), x["last"][-260:])
        return json.dumps({k: v for k, v in x.items() if k != "t"})

    def short(self, m):
        who = "main" if not m.get("parent_tool_use_id") else m["parent_tool_use_id"]
        bits = []
        for k in ("status", "state", "task_id", "run_id", "tool_use_id", "agent_id", "is_backgrounded", "spawn_depth", "summary", "patch", "isReplay",
                  "origin", "num_turns", "is_error", "terminal_reason", "queued_turn_count", "result", "user_message_uuid", "subagent_retry",
                  "error", "response"):
            if k in m:
                bits.append("%s=%s" % (k, json.dumps(m[k])[:220]))
        for u in m.get("user_message_uuids") or []:
            bits.append("answers=%r" % self.sent.get(u, u))
        if "uuid" in m and m["uuid"] in self.sent:
            bits.append("uuid=%r" % self.sent[m["uuid"]])
        if "tasks" in m:
            bits.append("tasks=%s" % [t.get("description") for t in m["tasks"]])
        c = (m.get("message") or {}).get("content")
        for b in c if isinstance(c, list) else [{"type": "text", "text": c}] if c else []:
            t = b.get("type")
            bits.append("%s(%s)" % (t, "%s %s %s" % (b.get("name"), b.get("id"), json.dumps(b.get("input"))[:120]) if t == "tool_use"
                                    else "%s err=%s %s" % (b.get("tool_use_id"), b.get("is_error"), json.dumps(b.get("content"))[:300]) if t == "tool_result"
                                    else repr(b.get("text"))[:200]))
        if isinstance(m.get("tool_use_result"), dict):
            bits.append("tool_use_result.status=%s" % m["tool_use_result"].get("status"))
        return "%s/%s <%s> %s" % (m.get("type"), m.get("subtype"), who, " ".join(bits))


if __name__ == "__main__":
    if "--list" in sys.argv:
        print("\n".join(SCENARIOS))
    else:
        Probe(*sys.argv[1:4]).run()
