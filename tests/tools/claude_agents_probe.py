"""Piece 0 driver (the C2 plan, section 7): runs the REAL `claude` with Studio's flags against claude_agents_stub.py and
claude_fake_mcp.py, so nothing reaches an account. It makes a throwaway CLAUDE_CONFIG_DIR (an apiKeyHelper that prints a
fake key), scrubs credential variables, sends one stream-json user message, and writes <out>/summary.json plus the raw
stream, the stub's request log and the fake servers' connection log.

Usage: python3 -I claude_agents_probe.py <out-dir> <claude> <scenario> [options-json]
Options (all optional): real (true: no stub, no throwaway config: ONE tiny real run), prompt, branch (1 inline servers | 2 session servers), bg_off (bool, default true), depth, concurrent,
  models {art, engine}, sigint_after (seconds after the first tool call starts), main_tools, timeout, agents_as
  ("file" | "json"), max_turns, plugin_dir (a plugin folder: passed as --plugin-dir, and both agents name Studio's two skills).
"""
import json
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time

OUT, CLAUDE, SCENARIO = sys.argv[1], sys.argv[2], sys.argv[3]
OPT = json.loads(sys.argv[4]) if len(sys.argv) > 4 else {}
HERE = os.path.dirname(os.path.abspath(__file__))
import shutil
shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(OUT, exist_ok=True)
config = os.path.join(OUT, "account")
project = os.path.join(OUT, "project")
os.makedirs(config, mode=0o700, exist_ok=True)
os.makedirs(project, exist_ok=True)
requests, mcplog, portfile = (os.path.join(OUT, n) for n in ("requests.jsonl", "mcp.jsonl", "port"))
helper = os.path.join(OUT, "fake-key.sh")
with open(helper, "w") as f:
    f.write("#!/bin/sh\necho sk-ant-contract-not-a-real-key\n")
os.chmod(helper, 0o700)
with open(os.path.join(config, "settings.json"), "w") as f:
    json.dump({"apiKeyHelper": helper, "env": {"CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC": "1", "DISABLE_AUTOUPDATER": "1"}}, f)

stub = subprocess.Popen(["/usr/bin/python3", "-I", os.path.join(HERE, "claude_agents_stub.py"), portfile, requests, SCENARIO])
for _ in range(200):
    if os.path.exists(portfile) and open(portfile).read():
        break
    time.sleep(0.05)
port = open(portfile).read()


def server(name):
    return {"type": "stdio", "command": "/usr/bin/python3",
            "args": ["-I", os.path.join(HERE, "claude_fake_mcp.py"), name, mcplog], "env": {"AVGEN_ATTACH_TICKET": "fake-ticket-" + name}}


branch = OPT.get("branch", 1)
models = OPT.get("models", {"art": "opus", "engine": "sonnet"})
agents = {}
for kind, role in (("art", "ART"), ("engine", "ENGINE")):
    a = {"description": "The %s agent." % kind, "prompt": "ROLE=%s. Call the ping tool once, then say finished." % role,
         "tools": ["mcp__avgen-%s__*" % kind, "Read"] + (["Glob", "Grep"] if kind == "engine" else []) + ["WebSearch", "WebFetch"]
         + (["Agent"] if OPT.get("agent_tool") and kind == "art" else []), "model": models[kind], "maxTurns": 6}
    if branch == 1:
        a["mcpServers"] = [{"avgen-%s" % kind: server("avgen-%s" % kind)}]
    if OPT.get("plugin_dir"):  # Piece 7: preload Studio's skills on both agents, as Studio's agents.json does
        a["skills"] = ["avgen-studio:scene-authoring", "avgen-studio:art-handoff"]
    agents[kind] = a
servers = {"avgen": server("avgen")}
if branch == 2:
    servers["avgen-art"] = server("avgen-art")
    servers["avgen-engine"] = server("avgen-engine")
mcp = os.path.join(OUT, "mcp.json")
json.dump({"mcpServers": servers}, open(mcp, "w"))
agents_file = os.path.join(OUT, "agents.json")
json.dump(agents, open(agents_file, "w"))
allowed = "mcp__avgen__*,Read(/%s/**),WebSearch,WebFetch" % project  # as Studio's claudeArguments (ADR-2880, ADR-3085)
denied = []
if branch == 1:
    allowed += ",mcp__avgen-art__*,mcp__avgen-engine__*"
else:
    allowed += ",mcp__avgen-art__*,mcp__avgen-engine__*"
    denied = ["--disallowedTools", "mcp__avgen-art__*,mcp__avgen-engine__*"] if OPT.get("deny_main", True) else []
argv = [CLAUDE, "-p", "--input-format", "stream-json", "--output-format", "stream-json", "--verbose", "--model", OPT.get("main_model", "opus"),
        "--mcp-config", mcp, "--strict-mcp-config", "--setting-sources", "user", "--tools", OPT.get("main_tools", "Read,Glob,Grep,Task,ToolSearch,WebSearch,WebFetch"),
        "--allowedTools", allowed, "--permission-mode", "dontAsk", "--permission-prompts", "none",
        "--append-system-prompt", "ROLE=MAIN", "--add-dir", project, "--max-turns", str(OPT.get("max_turns", 8)),
        "--agents", agents_file if OPT.get("agents_as", "file") == "file" else json.dumps(agents)] + denied
if OPT.get("plugin_dir"):
    argv += ["--plugin-dir", OPT["plugin_dir"]]
env = {k: v for k, v in os.environ.items() if k in ("PATH", "HOME", "TMPDIR", "USER", "LANG", "SHELL")}
if not OPT.get("real"):  # real: the CLI authenticates itself from the Mac's own login; this script never reads it
    env.update({"CLAUDE_CONFIG_DIR": config, "ANTHROPIC_BASE_URL": "http://127.0.0.1:" + port})
env.update({"CLAUDE_CODE_MCP_TOOL_IDLE_TIMEOUT": "0",
            "CLAUDE_CODE_MAX_SUBAGENT_SPAWN_DEPTH": str(OPT.get("depth", 1)),
            "CLAUDE_CODE_MAX_CONCURRENT_SUBAGENTS": str(OPT.get("concurrent", 2))})
if OPT.get("bg_off", True):
    env["CLAUDE_CODE_DISABLE_BACKGROUND_TASKS"] = "1"
t0 = time.time()
p = subprocess.Popen(argv, cwd=project, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True)
raw = open(os.path.join(OUT, "stream.jsonl"), "w")
events = []
extra_after_result = []
done = threading.Event()
err = []
threading.Thread(target=lambda: err.extend(p.stderr.read().splitlines()[-30:]), daemon=True).start()
p.stdin.write(json.dumps({"type": "user", "message": {"role": "user", "content": [{"type": "text", "text": OPT.get("prompt", "do the thing")}]}}) + "\n")
p.stdin.flush()
sigint_at = [None]


def watcher():
    after = OPT.get("sigint_after")
    if after is None:
        return
    while not done.is_set():
        if os.path.exists(mcplog) and "call_start" in open(mcplog).read():
            time.sleep(after)
            sigint_at[0] = round(time.time() - t0, 2)
            os.kill(p.pid, signal.SIGINT)  # as Studio's ClaudeSession::interrupt does: the child only
            return
        time.sleep(0.1)


threading.Thread(target=watcher, daemon=True).start()
result_at = None
deadline = t0 + OPT.get("timeout", 90)
import select
while time.time() < deadline:
    r, _, _ = select.select([p.stdout], [], [], 0.5)
    if r:
        line = p.stdout.readline()
        if not line:
            break
        raw.write(line)
        try:
            m = json.loads(line)
        except ValueError:
            continue
        m["_t"] = round(time.time() - t0, 2)
        events.append(m)
        if m.get("type") == "result" and (result_at is None):
            result_at = m["_t"]
            if OPT.get("followup") and p.poll() is None:
                try:
                    p.stdin.write(json.dumps({"type": "user", "message": {"role": "user", "content": [{"type": "text", "text": "and again"}]}}) + "\n")
                    p.stdin.flush()
                except Exception:
                    pass
            # keep reading for a short time: does anything follow the result?
            deadline = min(deadline, time.time() + OPT.get("after_result", 6))
    elif p.poll() is not None:
        break
done.set()
exited = p.poll()
if exited is None:
    try:
        p.stdin.close()
    except Exception:
        pass
    time.sleep(1)
    exited = p.poll()
    if exited is None:
        os.killpg(p.pid, signal.SIGKILL)
        exited = "killed-by-probe"
os.killpg(p.pid, signal.SIGKILL) if False else None
stub.terminate()
raw.close()


def short(m):
    d = {"t": m["_t"], "type": m.get("type"), "sub": m.get("subtype"), "parent": m.get("parent_tool_use_id")}
    msg = m.get("message")
    if isinstance(msg, dict):
        d["usage"] = msg.get("usage") and {k: msg["usage"].get(k) for k in ("input_tokens", "output_tokens")}
        d["model"] = msg.get("model")
        d["content"] = [(b.get("type"), b.get("name") or (b.get("text") or "")[:40], b.get("id")) for b in msg.get("content", []) if isinstance(b, dict)] if isinstance(msg.get("content"), list) else str(msg.get("content"))[:40]
    if m.get("type") == "system":
        d["keys"] = sorted(k for k in m.keys() if k not in ("type", "subtype", "_t"))
        for k in ("tools", "mcp_servers", "agents", "skills", "plugins", "model", "task_id", "description", "status", "tool_use_id", "task_type"):
            if k in m:
                d[k] = m[k]
    if m.get("type") == "result":
        d.update({k: m.get(k) for k in ("subtype", "is_error", "num_turns", "result", "terminal_reason", "usage", "modelUsage") if k in m})
        d["result"] = str(d.get("result"))[:200]
    return d


summary = {"scenario": SCENARIO, "options": OPT, "exit": exited, "result_at": result_at, "sigint_at": sigint_at[0], "stderr_tail": err[-8:],
           "events": [short(e) for e in events]}
json.dump(summary, open(os.path.join(OUT, "summary.json"), "w"), indent=1)
print("exit=%s result_at=%s events=%d" % (exited, result_at, len(events)))
