"""mcp.server package entry with PEP 562 lazy re-exports.

Patched from the eager upstream __init__ (which imported fastmcp, ~530ms)
to keep stdio server startup inside the doubao CLI MCP helper's
initialize budget. See the note in mcp/__init__.py.
"""

import importlib

_NAME_TO_MODULE = {
    "FastMCP": ".fastmcp",
    "NotificationOptions": ".lowlevel",
    "Server": ".lowlevel",
    "InitializationOptions": ".models",
}

__all__ = sorted(_NAME_TO_MODULE)


def __getattr__(name):
    target = _NAME_TO_MODULE.get(name)
    if target is None:
        try:
            module = importlib.import_module(f".{name}", __name__)
        except ImportError:
            raise AttributeError(f"module {__name__!r} has no attribute {name!r}") from None
        globals()[name] = module
        return module
    value = getattr(importlib.import_module(target, __name__), name)
    globals()[name] = value
    return value


def __dir__():
    return sorted(set(globals()) | set(_NAME_TO_MODULE))
