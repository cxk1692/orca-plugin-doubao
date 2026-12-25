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

## 追加：creatorhub 拉不起来 + 沙箱子进程空环境（WinError 10106）

zeqi / ai-memory 修好后，Orca 豆包会话仍偶发
`Kimi couldn't start`，CLI 日志显示第三个 connector
（creatorhub，`python -m app.agent.mcp_server`）
`STDIO MCP initialize failed` / `HELPER_UNAVAILABLE`。

埋点实测的根因链：

1. **helper 用 mcpServers 定义里的 `env` 整体替换父环境**，沙箱子进程的
   `os.environ` 只剩定义里那几条 —— `SYSTEMROOT` 不存在。
2. Winsock 目录（注册表 NameSpace_Catalog5）里的提供程序路径含
   `%SystemRoot%` 变量；无法展开 → `WSAStartup` 失败 →
   **任何 `socket()` 创建都报 WinError 10106**。
3. Python 的 `asyncio/__init__.py` 顶层 `import _overlapped` 会触发
   WSAStartup —— 所以在沙箱里 `import asyncio` 直接抛 OSError；
   stdio 子进程若在 initialize 前执行它（顶层导入或 tools/list 惰性导入）
   即崩/返回空工具。zeqi、ai-memory 之所以 initialize 能过，只是因为
   bootstrap 把 `asyncio` 推迟到了 tools/call 分支 —— 工具**调用**其实
   同样会挂（隐患）。
4. 命名管道不经 Winsock，实测可穿透沙箱边界；但只要修好 1，TCP/HTTP
   回环连接在沙箱内也正常（已验证 stub 后端 GET /api/agent/tools 成功）。

修复（一行）：`mcp_stdio_bootstrap.py` 模块顶部

```python
os.environ.setdefault("SYSTEMROOT", r"C:\Windows")
```

三份副本已同步：`E:\Workbenches\mcp-servers\`（zeqi/ai-memory 生效目录）、
`E:\Workbenches\creatorhub\app\agent\`、本仓库 `tools\mcp-servers\`。

creatorhub 侧配套改动（`app\agent\mcp_server.py`）：

- 去掉顶层 `import asyncio`（改到 `_Handlers.tools()` 内，此时 bootstrap
  已入环境）；`httpx` 本就是惰性导入。
- 走 raw stdio bootstrap（与 zeqi/ai-memory 同模式），bot-tools.json 的
  `-m app.agent.mcp_server` 定义不变。
- tools/list 的后端请求超时降到 5s（tools/call 保持 65s），后端未启动时
  连接拒绝即时返回，bootstrap 守卫回空工具表，connector 仍 READY，
  不再拖死 session/new。

实测（三服务器全量 e2e，stub 后端）：`session/new OK 1.2~1.3s`，
CLI 日志 `tool catalog built ready_connector_count=3`，creatorhub
`state=READY tool_count=2`。

排障用探针结论（勿在生产脚本里复现）：

- `socket.socket()` 沙箱内报 10106 ⇔ 环境缺 SYSTEMROOT；
- 未监听端口的 connect 表现为超时（非拒绝）属正常现象；
- `\\.\pipe\` 双向通信在沙箱内外均验证可用（备用传输路线，最终未需要）。

## 追加二：多开并发仍偶发 creatorhub HELPER_UNAVAILABLE

SYSTEMROOT 修复后单会话全绿，但同时打开多个豆包/kimi 会话时又偶发失败。
CLI 日志形态变了：`stage=MCP_INITIALIZE durationMs=657`（超时被掐），
不再是进程崩溃 —— 即 **helper 的每 connector ~800ms 预算在并发 spawn
下不够用**：每个会话 3 个 python 进程同时创建，Orca trace 里
spawn→ready 从 984ms 一路劣化到 27976ms，最慢的 connector 撞线。

`stdioInitializeTimeoutMs` 是 CLI 硬编码传给 helper 的，无配置开关。

修复：**三合一**。zeqi（`zeqi_*`）、ai-memory（`memory_*`）、creatorhub
（白名单工具名）的工具名天然互不重叠，合并为单进程
`mcp_trio_server.py`（`tools/mcp-servers/`，部署在
`E:\Workbenches\mcp-servers\`），每会话 spawn 数 3→1。工具名、调用
语义与三份单服务器完全一致；creatorhub 后端未启动时 trio 照常以
zeqi+memory 工具集 READY。

- `bot-tools.json` 三条 python 条目合并为一条 `creatorhub`（指向 trio
  脚本，env 合并 ZEQI_URL / ZEQI_DATA_DIR / AI_MEMORY_VAULT_PATH /
  CREATORHUB_URL），原文件备份 `bot-tools.json.bak-trio`。
- `mcp.json` 参考配置同步为 trio 形态。
- 实测：4 个 shim 会话并发 `session/new` 全 OK（1.2~1.6s），
  CLI 日志每会话 `ready_connector_count=1`。
- 裸进程直测：initialize 80ms，tools/list 26 项（18 zeqi + 6 memory
  + 2 stub creatorhub），memory/creatorhub tools/call 均通。


## 追加三：shim 自身 0xC0000374 堆损坏崩溃（RECOVER 竞态）

Orca 侧表现为 kimi 会话以退出码 3221226356 终止；
`%LOCALAPPDATA%\CrashDumps\doubao-acp-shim.exe.*.dmp` 均为
STATUS_HEAP_CORRUPTION（0xC0000374，ntdll 堆校验 fail-fast）。
shim.log 显示两次崩溃前最后事件都是
`RECOVER prompt sessionNotFound; reloading session`。

根因（shim/shim.c，四个线程共享 relay/downstream/writer/watchdog）：

1. **gLastPromptLine 跨线程 double-free（主因）**：prompt 捕获在
   relay 线程 `free(gLastPromptLine)` 换新，而 downstream 线程的
   RECOVER 路径无锁把同一指针抢走转成 gRecPrompt。两线程可各 free
   一次，或 relay free 时 downstream 正在用——堆元数据随即损坏，
   在之后任意 malloc/free 处 fail-fast。pending/queue/gChild 都有
   gStateLock，唯独这组 stash 字段裸奔。
2. recover_set_id 把 gRecPrompt（malloc(strlen+1)）里的短数字 id
   就地替换为 7 字符 REC_RETRY_ID，最长溢出 6 字节，恰好砸相邻
   chunk 头。
3./4. ensure_auto_available、rewrite_mode 就地扩行无 LINE_CAP 检查
   （防御性收口）。

修复：stash 交换与 RECOVER 抢取都改为 gStateLock 临界区；
recover_set_id 在 newId 变长时直接放弃；两个扩行函数加越界即返回。

验证：CI（.github/workflows/ci.yml，gcc -Wall -Wextra -Werror）
构建产物替换 `%LOCALAPPDATA%\doubao-acp\bin\doubao-acp-shim.exe`；
压力场景 = 多会话并发 + 子进程重启触发 RECOVER 重放。

## 追加四：会话“没有任何返回”——下游 id 缓冲区跨行残留吞掉流式通知

Orca 侧表现：kimi 回合正常结束（“工作了 21 分 27 秒”），但回复正文为
空；shim.log 里同会话出现成百上千条 `mode reply: {"method":
"session/update"...}`（v0.4.3 起即存在）。

根因（shim/shim.c handle_child_line）：`char id[64];` 未逐行初始化。
session/update 通知没有 `"id":`，request_id 失败后不触碰缓冲区，id 保留
上一处理行的残留值。Orca 每次提问前都会 set_mode，shim 代答合成请求
`id="shim-mode-N"`；该回复之后、下一条带 id 回复之前的所有通知全部命中
`strncmp(id,"shim-mode-")` 分支被 return 吞掉——正文、工具进度一概不
转发；真正的 prompt 回复（自带新 id）照常转发，于是回合“成功结束但零
输出”。同类的 `shim-m-` / `shim-e-` / RECOVER `strcmp(id,REC_LOAD_ID)`
分支同样暴露于残留值。

修复：`char id[64] = "";` 每行清空；其余 id 缓冲区均在 request_id 成功
分支内使用，无需改。生产路径（合成 mode 回复先于流式通知）为日志实锤；
本地最小重现因残留值取决于栈布局（UB）不一定命中。

验证：CI 产物替换 `%LOCALAPPDATA%\doubao-acp\bin\doubao-acp-shim.exe`
（sha256 39b37a77…），新建 kimi 会话长任务应正常流式输出且 shim.log
不再新增 mode reply 行。
