"""Fast stdio JSON-RPC bootstrap for the doubao CLI MCP helper.

The helper's initialize budget is ~800ms. Importing the mcp SDK (pydantic
model builds in mcp.types alone are ~255ms, plus the rest of the stack)
pushes spawn->initialize past that deadline. This module speaks the
newline-delimited MCP stdio framing with plain dicts so the servers start
in ~150ms. Handler objects expose .tools() and .call(name, args) instead
of the SDK's decorators.
"""
from __future__ import annotations

import json
import os
import sys

# The doubao MCP helper spawns children with ONLY the mcpServers "env" entries
# (the base environment is replaced, not merged). A Windows process without
# SYSTEMROOT cannot initialize Winsock: every socket() call raises
# WinError 10106, which breaks `import asyncio` (pulls in _overlapped) and all
# HTTP. Restore the minimum Windows vars unless the definition already set them.
os.environ.setdefault("SYSTEMROOT", r"C:\Windows")

SUPPORTED_PROTOCOL_VERSIONS = ("2024-11-05", "2025-03-26", "2025-06-18")
LATEST_PROTOCOL_VERSION = SUPPORTED_PROTOCOL_VERSIONS[-1]


def run(handlers, server_name: str, server_version: str = "1.0.0") -> None:
    try:
        sys.stdin.reconfigure(encoding="utf-8")
        sys.stdout.reconfigure(encoding="utf-8", line_buffering=True)
    except (AttributeError, ValueError):
        pass
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except json.JSONDecodeError:
            continue
        _handle(msg, handlers, server_name, server_version)


def _send(obj: dict) -> None:
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def _handle(msg: dict, handlers, name: str, version: str) -> None:
    method = msg.get("method")
    mid = msg.get("id")
    if method == "initialize":
        requested = (msg.get("params") or {}).get("protocolVersion") or LATEST_PROTOCOL_VERSION
        chosen = requested if requested in SUPPORTED_PROTOCOL_VERSIONS else LATEST_PROTOCOL_VERSION
        _send({
            "jsonrpc": "2.0",
            "id": mid,
            "result": {
                "protocolVersion": chosen,
                "capabilities": {"tools": {}},
                "serverInfo": {"name": name, "version": version},
            },
        })
    elif method == "ping":
        _send({"jsonrpc": "2.0", "id": mid, "result": {}})
    elif method == "tools/list":
        try:
            tools = handlers.tools()
        except Exception as exc:  # backend down: stay READY with no tools
            print(f"{name}: tools/list failed: {exc}", file=sys.stderr)
            tools = []
        _send({"jsonrpc": "2.0", "id": mid, "result": {"tools": tools}})
    elif method == "tools/call":
        params = msg.get("params") or {}
        import asyncio

        try:
            content = asyncio.run(handlers.call(params.get("name"), params.get("arguments") or {}))
            _send({"jsonrpc": "2.0", "id": mid, "result": {"content": content, "isError": False}})
        except Exception as exc:  # MCP convention: tool failures ride in the result
            _send({
                "jsonrpc": "2.0",
                "id": mid,
                "result": {
                    "content": [{"type": "text", "text": f"Error executing tool {params.get('name')}: {exc}"}],
                    "isError": True,
                },
            })
    elif str(method or "").startswith("notifications/"):
        return
    elif mid is not None:
        _send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": f"Method not found: {method}"}})
