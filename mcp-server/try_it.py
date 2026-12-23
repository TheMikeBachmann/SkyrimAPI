#!/usr/bin/env python3
"""Talk to the MCP server by hand and print every message, to see what Claude Code does.

    python3 mcp-server/try_it.py                         # handshake, list tools, call observe
    python3 mcp-server/try_it.py give_item '{"item": "Iron Dagger"}'

Uses the real game at 127.0.0.1:8790 unless SKYRIM_API_PORT points elsewhere
(e.g. 8799 with tools/mock_server.py --port 8799).
"""
import json
import subprocess
import sys
from pathlib import Path

server = subprocess.Popen([sys.executable, str(Path(__file__).with_name("skyrim_mcp.py"))],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
next_id = 0


def show(arrow, msg, limit=600):
    text = json.dumps(msg)
    print(f"{arrow} {text[:limit]}{' …' if len(text) > limit else ''}\n")


def request(method, params=None):
    global next_id
    next_id += 1
    msg = {"jsonrpc": "2.0", "id": next_id, "method": method, **({"params": params} if params is not None else {})}
    show("client →", msg)
    server.stdin.write(json.dumps(msg) + "\n")
    server.stdin.flush()
    while True:  # responses can arrive out of order; wait for ours
        reply = json.loads(server.stdout.readline())
        if reply.get("id") == next_id:
            show("server ←", reply)
            return reply


def notify(method):
    msg = {"jsonrpc": "2.0", "method": method}
    show("client →", msg)
    server.stdin.write(json.dumps(msg) + "\n")
    server.stdin.flush()


request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                       "clientInfo": {"name": "try_it", "version": "1"}})
notify("notifications/initialized")
tools = request("tools/list")["result"]["tools"]
print("tools:", ", ".join(t["name"] for t in tools), "\n")
request("prompts/list")
name = sys.argv[1] if len(sys.argv) > 1 else "observe"
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
reply = request("tools/call", {"name": name, "arguments": args})
print("result text:\n" + reply["result"]["content"][0]["text"][:3000])
server.stdin.close()
server.wait(timeout=5)
