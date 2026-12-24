"""Single-process host for the zeqi + ai-memory + creatorhub tool sets.

The doubao MCP helper budgets ~800ms per connector for spawn->initialize and
replaces (never merges) the child environment with the mcpServers "env"
entries. With three separate python spawns per chat, opening several kimi
chats at once blows the budget and Orca sees creatorhub HELPER_UNAVAILABLE.
Tool names across the three servers are already disjoint (zeqi_*, memory_*,
CreatorHub allowlist), so one connector can serve all of them: one spawn,
one interpreter boot, identical tool names on the wire.

Run with the trio's env in the mcpServers definition:
CREATORHUB_URL / ZEQI_URL / ZEQI_DATA_DIR / AI_MEMORY_VAULT_PATH.
"""
from __future__ import annotations

import importlib.util
import os
import sys

import mcp_stdio_bootstrap as bootstrap

HERE = os.path.dirname(os.path.abspath(__file__))
CREATORHUB_SERVER = os.environ.get(
    "CREATORHUB_MCP_PATH", r"E:\Workbenches\creatorhub\app\agent\mcp_server.py"
)


def _load(name: str, path: str):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


zeqi_mod = _load("zeqi_mcp_server", os.path.join(HERE, "zeqi_mcp_server.py"))
memory_mod = _load("ai_memory_mcp_server", os.path.join(HERE, "ai_memory_mcp_server.py"))


class Trio:
    def __init__(self):
        self._zeqi = zeqi_mod.build_server()
        self._memory = memory_mod.build_server()
        self._creatorhub = None
        self._ch_names = frozenset()
        base = os.environ.get("CREATORHUB_URL") or ""
        if base:
            try:
                ch_mod = _load("creatorhub_mcp_server", CREATORHUB_SERVER)
                self._creatorhub = ch_mod.build_server(base)
                self._ch_names = ch_mod.ALLOWED_TOOLS
            except Exception as exc:  # misconfigured url / missing file: trio still serves the rest
                print(f"trio: creatorhub part disabled: {exc}", file=sys.stderr)

    def tools(self):
        out = []
        for label, handler in (
            ("zeqi", self._zeqi),
            ("ai-memory", self._memory),
            ("creatorhub", self._creatorhub),
        ):
            if handler is None:
                continue
            try:
                out.extend(handler.tools())
            except Exception as exc:
                print(f"trio: {label} tools failed: {exc}", file=sys.stderr)
        return out

    async def call(self, name, arguments):
        if name.startswith("zeqi_"):
            return await self._zeqi.call(name, arguments)
        if name.startswith("memory_"):
            return await self._memory.call(name, arguments)
        if self._creatorhub is not None and name in self._ch_names:
            return await self._creatorhub.call(name, arguments)
        raise ValueError(f"未知工具：{name}")


if __name__ == "__main__":
    bootstrap.run(Trio(), "creatorhub")
