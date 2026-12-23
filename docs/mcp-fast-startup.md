# MCP 冷启动提速（zeqi / ai-memory 桥接拉不起来）

## 症状

Orca 新建豆包对话报：

```
Internal error: MCP server startup failed.
{"reason":"mcp_server_start_failed","servers":[
  {"name":"zeqi","state":"FAILED","errorCode":"HELPER_UNAVAILABLE"},
  {"name":"ai-memory","state":"FAILED","errorCode":"HELPER_UNAVAILABLE"}]}
```

豆包 CLI 日志（`%LOCALAPPDATA%\doubao_cli\logs\native\doubao-*.log`）对应
`STDIO MCP initialize failed: discover and legacy initialize both failed`。
失败样本 lifecycle 824/887/951ms，成功样本最短 810ms —— helper 的
initialize 预算实测约 **800~820ms**，不是文档直觉上的 1s。

## 根因

`zeqi_mcp_server.py` / `ai_memory_mcp_server.py` 顶层 `import mcp`：

| 项 | 耗时 |
| --- | --- |
| venv python 启动 | ~50ms |
| `mcp.types` pydantic 模型构建 | ~255ms（惰性导出后仍躲不掉，server 握手必须它） |
| `mcp.shared.session` 拖入 httpx、jsonschema 等 | ~140ms |
| SDK 低层 server/session 栈 + 脚本自身 | ~150ms |

spawn→initialize 合计 700~950ms，贴着预算线，机器稍忙即超时。
仅把 `mcp/__init__.py`、`mcp/server/__init__.py` 换成 PEP 562 惰性导出
（`tools/mcp-servers/mcp__init__.lazy.py` / `mcp_server__init__.lazy.py`）
只能砍掉 client/fastmcp 侧的 eager 导入，剩余仍在 620~790ms 徘徊，
**不足以根治**（对 creatorhub 连接器仍是有益减负，保留）。

## 最终修复：raw stdio 引导，彻底不 import SDK

`tools/mcp-servers/mcp_stdio_bootstrap.py`（部署在
`E:\Workbenches\mcp-servers\`，与两个服务脚本同目录，靠脚本目录自动入
sys.path）用纯 stdlib 实现了 MCP stdio 传输的必要子集：

- initialize 协商（支持 2024-11-05 / 2025-03-26 / 2025-06-18，回显客户端版本）
- ping / tools/list / tools/call（异常按 MCP 约定回 `isError:true`）
- notifications 吞掉，其余带 id 请求回 `-32601`

两个服务脚本把 `import mcp.*` 换成引导模块，并用同名 dict 工厂 stub 顶掉
`types.Tool / types.TextContent / types.ToolAnnotations`——工具定义与调用
逻辑本体一行未动（SDK 序列化到线上本来就是这些 camelCase 字段）。

修复后实测（通过已安装 shim 直发 `session/new`，含两个 mcpServers）：

- 直测 spawn→initialize：**71~87ms**（原来 700~950ms）
- CLI 日志：两个 connector `state=READY`，zeqi lifecycle **327ms**，
  `tool catalog built ready_connector_count=2 tool_count=24`

## 应用位置

- 生效目录：`E:\Workbenches\mcp-servers\`
  （`zeqi_mcp_server.py`、`ai_memory_mcp_server.py`、`mcp_stdio_bootstrap.py`；
  本目录 `tools/mcp-servers/` 是仓库副本，三份文件必须同目录）。
- MCP 定义（`bot-tools.json` / `mcp.json`）无需改动：command/args 路径不变。
- venv 惰性补丁（可选保留）：
  `E:\Workbenches\creatorhub\.venv-mcp\Lib\site-packages\mcp\`，
  原文件备份 `__init__.py.eager.bak`。重建 venv 或升级 mcp 包后如需保留再覆盖。

## 验证

```bash
# 手工握手计时（应 <150ms）
printf '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":{"name":"p","version":"1"}}}\n' \
  | "E:/Workbenches/creatorhub/.venv-mcp/Scripts/python.exe" E:/Workbenches/mcp-servers/zeqi_mcp_server.py
```

或在 Orca 新建豆包对话，确认不再出现 `mcp_server_start_failed`。

## 边界

- 引导层不做进度通知 / completion / sampling / roots —— 这两个服务器用不到。
- 若未来工具输出要返回 image/resource 等富内容，dict 直写线格式即可，无需 SDK。
