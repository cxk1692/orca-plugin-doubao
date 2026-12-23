"""mcp package entry with PEP 562 lazy re-exports.

Patched from the eager upstream __init__ (which imported the full client
stack, ~600ms) so stdio servers can start inside the doubao CLI MCP
helper's ~1s initialize budget. Attribute access behaves identically;
each name imports its real module on first use.
"""

import importlib

_NAME_TO_MODULE = {
    "ClientSession": ".client.session",
    "ClientSessionGroup": ".client.session_group",
    "StdioServerParameters": ".client.stdio",
    "stdio_client": ".client.stdio",
    "ServerSession": ".server.session",
    "stdio_server": ".server.stdio",
    "McpError": ".shared.exceptions",
    "UrlElicitationRequiredError": ".shared.exceptions",
    "SamplingRole": ".types",
}

_TYPES_NAMES = [
    "CallToolRequest",
    "ClientCapabilities",
    "ClientNotification",
    "ClientRequest",
    "ClientResult",
    "CompleteRequest",
    "CreateMessageRequest",
    "CreateMessageResult",
    "CreateMessageResultWithTools",
    "ErrorData",
    "GetPromptRequest",
    "GetPromptResult",
    "Implementation",
    "IncludeContext",
    "InitializedNotification",
    "InitializeRequest",
    "InitializeResult",
    "JSONRPCError",
    "JSONRPCRequest",
    "JSONRPCResponse",
    "ListPromptsRequest",
    "ListPromptsResult",
    "ListResourcesRequest",
    "ListResourcesResult",
    "ListToolsResult",
    "LoggingLevel",
    "LoggingMessageNotification",
    "Notification",
    "PingRequest",
    "ProgressNotification",
    "PromptsCapability",
    "ReadResourceRequest",
    "ReadResourceResult",
    "Resource",
    "ResourcesCapability",
    "ResourceUpdatedNotification",
    "RootsCapability",
    "SamplingCapability",
    "SamplingContent",
    "SamplingContextCapability",
    "SamplingMessage",
    "SamplingMessageContentBlock",
    "SamplingToolsCapability",
    "ServerCapabilities",
    "ServerNotification",
    "ServerRequest",
    "ServerResult",
    "SetLevelRequest",
    "StopReason",
    "SubscribeRequest",
    "Tool",
    "ToolChoice",
    "ToolResultContent",
    "ToolsCapability",
    "ToolUseContent",
    "UnsubscribeRequest",
]
for _n in _TYPES_NAMES:
    _NAME_TO_MODULE[_n] = ".types"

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
    attr = "Role" if name == "SamplingRole" else name
    value = getattr(importlib.import_module(target, __name__), attr)
    globals()[name] = value
    return value


def __dir__():
    return sorted(set(globals()) | set(_NAME_TO_MODULE))
