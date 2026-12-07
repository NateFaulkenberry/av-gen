"""A fake MCP server for the [.claude-cli] Piece 0 checks: stdio JSON-RPC, no dependencies.

Usage: python3 -I claude_fake_mcp.py <server-name> <log.jsonl>

Stands in for Studio's relay (`avgen mcp --attach`) and for the Blender MCP. Logs one line per event: connect (pid,
ppid, whether AVGEN_ATTACH_TICKET was set, never its value), initialize (client info), tools/list, tools/call (the
whole params including any _meta), disconnect (stdin EOF). Offers one tool, `ping`, whose optional `sleep` argument
holds the call open that many seconds.
"""
import json
import os
import sys
import time

NAME, LOG = sys.argv[1], sys.argv[2]


def log(event, **kw):
    kw.update(event=event, server=NAME, pid=os.getpid(), ppid=os.getppid(), t=round(time.time(), 3))
    with open(LOG, "a") as f:
        f.write(json.dumps(kw) + "\n")


def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


log("connect", ticket_env=bool(os.environ.get("AVGEN_ATTACH_TICKET")))
for line in sys.stdin:
    try:
        m = json.loads(line)
    except ValueError:
        continue
    method, mid = m.get("method"), m.get("id")
    if method == "initialize":
        log("initialize", client=m["params"].get("clientInfo"), protocol=m["params"].get("protocolVersion"))
        send({"jsonrpc": "2.0", "id": mid, "result": {"protocolVersion": m["params"].get("protocolVersion", "2025-03-26"),
              "capabilities": {"tools": {}}, "serverInfo": {"name": NAME, "version": "0"}}})
    elif method == "tools/list":
        log("tools_list")
        send({"jsonrpc": "2.0", "id": mid, "result": {"tools": [{"name": "ping", "description": "Answers pong after an optional sleep.",
              "inputSchema": {"type": "object", "properties": {"sleep": {"type": "number"}}}}]}})
    elif method == "tools/call":
        p = m.get("params", {})
        log("call_start", params=p)
        time.sleep(float((p.get("arguments") or {}).get("sleep") or 0))
        log("call_end")
        send({"jsonrpc": "2.0", "id": mid, "result": {"content": [{"type": "text", "text": "pong from " + NAME}]}})
    elif mid is not None:
        send({"jsonrpc": "2.0", "id": mid, "result": {}})
log("disconnect")
