"""The file-access contract driver (ADR-3085..3089): runs the REAL `claude` with a given argv against
claude_files_stub.py, so no account is used and nothing leaves the machine. Claude Code's own permission checks decide
each scripted Read, Glob and Grep; this records what each got.

Usage: python3 -I claude_files_probe.py <out-dir> <claude> <spec.json>

spec: {"argv": [...]  the arguments after the executable (Studio's own, from claudeArguments),
       "cwd": "...", "home": "..." (HOME for the child: a scratch home, never the person's),
       "plan": {...} (claude_files_stub.py's plan), "timeout": 90,
       "config": "..." (optional: the CLAUDE_CONFIG_DIR to use, made if missing; default <out>/account),
       "env": {...} (optional: more variables for the child, e.g. CLAUDE_CODE_PROJECT_DIR_NAME)}
Writes <out>/results.json: {"exit": ..., "results": {"<case id>": {"role", "is_error", "text"}}, "requests": [...]}.
A throwaway CLAUDE_CONFIG_DIR is made under <out> with an apiKeyHelper that prints a fake key; credential variables are
never passed on.
"""
import json
import os
import select
import shutil
import signal
import subprocess
import sys
import time

OUT, CLAUDE, SPEC = sys.argv[1], sys.argv[2], json.load(open(sys.argv[3]))
HERE = os.path.dirname(os.path.abspath(__file__))
shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(OUT)
config = SPEC.get("config") or os.path.join(OUT, "account")
os.makedirs(config, mode=0o700, exist_ok=True)
log, portfile, plan = (os.path.join(OUT, n) for n in ("stub.jsonl", "port", "plan.json"))
json.dump(SPEC["plan"], open(plan, "w"))
helper = os.path.join(OUT, "fake-key.sh")
with open(helper, "w") as f:
    f.write("#!/bin/sh\necho sk-ant-contract-not-a-real-key\n")
os.chmod(helper, 0o700)
with open(os.path.join(config, "settings.json"), "w") as f:
    json.dump({"apiKeyHelper": helper, "env": {"CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC": "1", "DISABLE_AUTOUPDATER": "1"}}, f)

stub = subprocess.Popen(["/usr/bin/python3", "-I", os.path.join(HERE, "claude_files_stub.py"), portfile, log, plan])
for _ in range(200):
    if os.path.exists(portfile) and open(portfile).read():
        break
    time.sleep(0.05)
port = open(portfile).read()

env = {k: v for k, v in os.environ.items() if k in ("PATH", "TMPDIR", "USER", "LANG", "SHELL")}
env.update({"HOME": SPEC["home"], "CLAUDE_CONFIG_DIR": config, "ANTHROPIC_BASE_URL": "http://127.0.0.1:" + port,
            "CLAUDE_CODE_DISABLE_BACKGROUND_TASKS": "1", "CLAUDE_CODE_MAX_SUBAGENT_SPAWN_DEPTH": "1"})
env.update(SPEC.get("env", {}))
p = subprocess.Popen([CLAUDE] + SPEC["argv"], cwd=SPEC["cwd"], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.PIPE, text=True, start_new_session=True)
p.stdin.write(json.dumps({"type": "user", "message": {"role": "user", "content": [{"type": "text", "text": "probe"}]}}) + "\n")
p.stdin.flush()
stream = open(os.path.join(OUT, "stream.jsonl"), "w")
deadline = time.time() + SPEC.get("timeout", 90)
done = False
while time.time() < deadline and not done:
    r, _, _ = select.select([p.stdout], [], [], 0.5)
    if r:
        line = p.stdout.readline()
        if not line:
            break
        stream.write(line)
        try:
            done = json.loads(line).get("type") == "result"
        except ValueError:
            pass
    elif p.poll() is not None:
        break
try:
    p.stdin.close()
except Exception:
    pass
time.sleep(0.5)
if p.poll() is None:
    os.killpg(p.pid, signal.SIGKILL)
err = p.stderr.read()[-4000:] if p.stderr else ""
stub.terminate()
stream.close()

results, requests = {}, []
if os.path.exists(log):
    for line in open(log):
        m = json.loads(line)
        if m["kind"] == "result":
            results[m["id"]] = {"role": m["role"], "is_error": m["is_error"], "text": m["text"][:2000]}
        else:
            requests.append(m)
json.dump({"exit": p.poll(), "finished": done, "stderr": err, "results": results, "requests": requests},
          open(os.path.join(OUT, "results.json"), "w"), indent=1)
print("exit=%s finished=%s results=%d" % (p.poll(), done, len(results)))
