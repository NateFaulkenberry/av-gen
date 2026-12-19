"""A one-tool MCP server for the file-access contract check: `big` answers about 130,000 characters, more than Claude
Code hands a model, so Claude Code saves it to the session's tool-results folder and tells the model to Read it there.

Usage: python3 -I claude_big_mcp.py
"""
import json
import sys


def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


for line in sys.stdin:
    try:
        m = json.loads(line)
    except ValueError:
        continue
    method, mid = m.get("method"), m.get("id")
    if method == "initialize":
        send({"jsonrpc": "2.0", "id": mid, "result": {"protocolVersion": m["params"].get("protocolVersion", "2025-03-26"),
              "capabilities": {"tools": {}}, "serverInfo": {"name": "avgen", "version": "0"}}})
    elif method == "tools/list":
        send({"jsonrpc": "2.0", "id": mid, "result": {"tools": [{"name": "big", "description": "A large answer",
                                                                 "inputSchema": {"type": "object", "properties": {}}}]}})
    elif method == "tools/call":
        text = "BIGRESULT needle\n" + ("x" * 80 + "\n") * 1600
        send({"jsonrpc": "2.0", "id": mid, "result": {"content": [{"type": "text", "text": text}]}})
    elif mid is not None:
        send({"jsonrpc": "2.0", "id": mid, "result": {}})
