# Doubao ACP Bridge

Unofficial Orca plugin that lets Orca chat with the **Doubao CLI** (`@bytedance/doubao-cli`) over ACP. It does not use an API key: the CLI signs in with your normal Doubao account and spends that account's quota.

> Not affiliated with ByteDance. "Doubao" is used only to say what this plugin connects to.

## What it does

Orca has no plugin contribution point for a new chat agent yet, so this plugin wires the Doubao ACP server into Orca's built-in **Kimi** slot:

```
Orca chat (Kimi slot)  →  doubao-acp-shim[.exe]  →  doubao[.exe] acp serve
```

The shim is a tiny native wrapper that fixes three protocol mismatches between Orca's ACP client and the Doubao CLI:

1. Orca calls `session/set_config_option(configId: "mode")`; Doubao only understands the standard `session/set_mode`. The shim answers Orca with a valid response and forwards the mode to Doubao.
2. Orca restarts a child whose advertised permission mode differs from the launch mode. Doubao can only advertise `default` / `plan` / `bypass_permissions`, so the shim rewrites `currentModeId` to Orca's `auto`. Without this, Orca restarts the child and `session/load` fails with `Resource not found`.
3. A model switch resets Doubao's reasoning effort to that model's default. When Orca's native model picker sends `session/set_config_option(configId: "effort")`, the shim records that level in `doubao-acp-effort.txt`. Before every prompt it re-reads that level, clamps it to what the current model supports, and calls `session/set_config_option(configId: "effort")`; it waits for that reply before forwarding the prompt so Doubao does not answer `session busy`.

Everything else — `initialize`, `session/new`, `session/prompt`, streaming updates — passes through untouched.

## Requirements

- Orca **1.4.248** or newer (the main flow was validated on 1.4.280).
- The Doubao CLI installed and logged in (`doubao login --qr=png`):
  - Windows: `%LOCALAPPDATA%\doubao_cli\app\current\doubao.exe`
  - macOS: `~/Library/Application Support/doubao_cli/app/current/doubao`
- Windows x64, or macOS on Apple silicon.
- On Windows, network access to GitHub Releases on first install. Orca's catalog rejects executables inside the tagged commit, so the plugin downloads the pinned `doubao-acp-shim.exe` asset and checks its SHA-256. A locally built `assets/doubao-acp-shim.exe` is used when present.
- On macOS there is no prebuilt release asset yet: the plugin compiles `shim/shim.c` with `xcrun clang`, so the first install needs **Xcode Command Line Tools** (`xcode-select --install`). A `{url, sha256}` entry in `SHIM_RELEASES` in `src/worker.ts` would be used automatically once an asset is published.

## Install

From a catalog (once listed):

```
Settings → Plugins → Catalog sources… → add the catalog URL
```

From the repository:

```powershell
# Windows
$orca = "$env:LOCALAPPDATA\Programs\Orca\resources\bin\orca.exe"
& $orca plugin install maolouis/orca-plugin-doubao
```

```bash
# macOS
orca plugin install maolouis/orca-plugin-doubao
```

Then:

1. Open the **Doubao ACP** panel in the right sidebar.
2. Click **Install / repair bridge** — it downloads the pinned Windows shim release asset (SHA-256 checked), or uses `assets/doubao-acp-shim.exe` if you built it locally. On macOS it compiles `shim/shim.c` with the local clang (Xcode Command Line Tools) and installs the result as an executable. The panel then shows the override line to apply.
3. Paste that path into **Settings → Agent command overrides (`agentCmdOverrides`) → kimi**. The plugin deliberately does not write Orca's settings database (directory policy: plugins manage only their own files).
4. Restart Orca.
5. Start a chat with **Kimi**; it is answered by Doubao.

`Roll back` removes the kimi override entry for you to delete in Settings and deletes everything the plugin installed; `Logs` shows the shim's watchdog log.

## Settings

| Key | Default | Meaning |
| --- | --- | --- |
| `shimDir` | Windows `%LOCALAPPDATA%\doubao-acp\bin`, macOS `~/.doubao-acp/bin` | Where the shim (and its logs) is installed. A leading `~/` is expanded on macOS. |

## Reasoning effort

Use the native **model** button in Orca's composer. It shows the model and the current effort together; pick the effort there and the shim records it before each prompt, so the next turn uses the new level without restarting Orca.

- The native menu only appears when Orca's model catalog carries per-model `efforts` metadata. Doubao publishes that list through `doubao model list --json`; this plugin ships `tools/patch-orca-effort-catalog.py` to copy it into Orca's `agent-model-catalog.db` (the database is backed up first). Run once, then restart Orca:

```powershell
py -3 tools/patch-orca-effort-catalog.py
```

```bash
# macOS
python3 tools/patch-orca-effort-catalog.py
```

- `Low` / `Medium` / `High` / `Extra high` / `Maximum` are clamped to the levels the current model advertises. For example, `Maximum` becomes `High` on Doubao 2.1 Lite.
- Switching models in Orca resets Doubao's effort to that model's default; the shim reapplies the recorded level before the next prompt.
- The plugin panel no longer has a separate effort card. Its bridge card only reminds you where to change it.

The panel and status bar are Chinese. Orca's built-in Chinese locale still ships English `optionValue` strings (`Low / Medium / High / Extra high / Max`), and a plugin language pack is only loaded for marketplace installs, so a local development plugin cannot override that bundle. Run this once (and after each Orca update), then fully quit and reopen Orca:

```powershell
py -3 tools/patch-orca-locale-zh.py
```

```bash
# macOS
python3 tools/patch-orca-locale-zh.py
```

It edits the unpacked renderer locale in place and keeps a `.doubao-backup` next to it. On macOS it edits the signed bundle at `/Applications/Orca.app/Contents/Resources/app.asar.unpacked/out/renderer/assets/`; an Orca update replaces the file (run the script again) and the printed backup can be restored with `cp`.

## Quota and usage

The plugin adds a second status-bar item, **豆包**, next to the bridge status. It shows the remaining subscription points (`2.3k`) and opens the panel's **Quota & usage** card:

- Remaining points, split into package and gift quota.
- Package used / total and the next refresh time.
- Point spend in the last ~30 days, entry count, today's spend, spend by model, and a 30-day daily bar chart (one bar per local day, zero-use days included). The model pie legend shows each model's point total as well as its percentage.
- An expandable **用量明细** section under the charts: a 30-row daily table (date, points, share), a model table whose range follows the **每日 / 近 30 天** switch, and a newest-first table of up to 80 point-consuming entries.
- While the panel is visible it checks for fresh usage every minute; the worker caches the quota response for 5 minutes, so at most one upstream API refresh happens per cache window. Hidden panels pause, and **刷新额度** still forces an immediate refresh.
- A short note that Doubao does not expose raw token counts to ACP; its quota is the token-derived point pool.

The data comes from the same signed-in Doubao account as the CLI, through two desktop-web endpoints:

- `POST /alice/commerce/sale/subscription/overview/` for the quota pool.
- `POST /alice/commerce/usage/timeline/` for point-consuming entries (`category: 7`, 50 per page, followed with `cursor`).

The plugin does not read the user's Doubao password. It reads one Cookie header from:

- Windows: `%LOCALAPPDATA%\doubao-acp\doubao-cookie.txt`
- macOS: `~/.doubao-acp/doubao-cookie.txt`

To create or refresh that file once (the Doubao desktop app must be signed in):

```powershell
# Windows: elevated PowerShell (VSS + DPAPI)
powershell -ExecutionPolicy Bypass -File tools\refresh-doubao-cookie.ps1
```

```bash
# macOS (no third-party packages)
python3 tools/refresh-doubao-cookie.py
```

On Windows the script creates a temporary volume shadow copy of the drive that holds the Doubao profile, reads Chromium's cookie database from the snapshot, decrypts the `v10` values with the Windows DPAPI key in `Local State`, and writes the header. The snapshot is deleted afterwards.

On macOS the script copies `~/Library/Application Support/Doubao/Default/Cookies` (falling back to `Default/Network/Cookies`) into a private 0700 temp folder, reads a Doubao Safe Storage password from the Keychain (tries `Doubao Browser Safe Storage` first, then `Doubao Safe Storage`) (macOS may ask you to allow `/usr/bin/security`), derives the AES-128-CBC key with PBKDF2-SHA1 / 1003 rounds, decrypts each `v10` value through `/usr/bin/openssl`, strips the `sha256(host_key)` prefix used by cookie-DB version 24, and writes the header with mode 0600. It prints only the output path and the cookie/character counts. Exit code 2 means the Keychain entry is missing or access was denied.

The cookie is a bearer credential: treat the file as a secret and do not commit it.

> Exact token counts are not available: Doubao's ACP server does not forward `context_window_usage`, and the quota API has no `input_tokens` / `output_tokens` fields. The plugin reports **points**, which Doubao itself describes as the token-derived quota unit. If you need exact tokens, the CLI/ACP has to expose `ext.context_window_usage` first.

## Where things live

| What | Windows | macOS |
| --- | --- | --- |
| Shim | `%LOCALAPPDATA%\doubao-acp\bin\doubao-acp-shim.exe` | `~/.doubao-acp/bin/doubao-acp-shim` (mode 0755) |
| Reasoning effort | `%LOCALAPPDATA%\doubao-acp\bin\doubao-acp-effort.txt` | `~/.doubao-acp/bin/doubao-acp-effort.txt` |
| Quota cookie | `%LOCALAPPDATA%\doubao-acp\doubao-cookie.txt` | `~/.doubao-acp/doubao-cookie.txt` |
| Shim log | `%LOCALAPPDATA%\doubao-acp\bin\logs\shim.log` (8 MiB cap + `<file>.1` rotation) | `~/.doubao-acp/bin/logs/shim.log` |
| Full ACP traffic (opt-in) | Same `logs\` folder: `acp-in.log` / `acp-out.log`, only when `DOUBAO_ACP_LOG_FULL=1` | Same `logs/` folder |
| Orca settings DB | `%APPDATA%\orca\profiles\local-default\profile-state.db` — **read-only** for status display | `~/Library/Application Support/orca/profiles/local-default/profile-state.db` |
| Orca plugin root | `%APPDATA%\orca\plugins` | `~/Library/Application Support/orca/plugins` |

Replacing an already-installed copy (the panel supports reinstall) differs by platform. On macOS/POSIX the new binary is written to `doubao-acp-shim.tmp-<pid>-<ts>`, made executable (`chmod 0755`), and atomically renamed into place; replacing a running binary normally succeeds because the running process keeps the old inode, so no `.old-*` appears. Only if that rename fails with `ETXTBSY`/`EBUSY`/`EPERM`/`EACCES` is the old file renamed to `.old-<timestamp>` and the rename retried. On Windows the new binary is written directly to the destination (`writeFileSync`); if the running old file is locked (`EBUSY`/`EPERM`/`EACCES`), the old file is first renamed to `.old-<timestamp>` and the new file is written in its place. **Roll back** and **Deactivate** delete the shim, `.tmp-*`, `.old-*`, `.running-*` and `.before-*` siblings.

The plugin never writes `profile-state.db`: no `UPDATE`, no revision bump, no database backup copies. It opens the `settings` row read-only solely to report whether the kimi slot points at the shim.

## Build the shim yourself

The built file is git-ignored; the local plugin uses it automatically instead of downloading the release asset.

```powershell
# Windows (MinGW-w64)
cd shim
gcc -O2 -o ..\assets\doubao-acp-shim.exe shim.c -lntdll
```

```bash
# macOS
cd shim
xcrun clang -O2 -pthread -o ../assets/doubao-acp-shim shim.c
```

`shim.c` is the entire wrapper. One file holds a small platform layer (`#if defined(_WIN32)` for Win32, `pthread`/POSIX for macOS); the ACP relay logic is shared. It spawns `doubao acp serve`, relays both directions, rewrites `session/set_config_option` into `session/set_mode`, and keeps both sides' JSON-RPC ids straight. It ignores extra argv (`acp`, `--dangerously-skip-permissions`) that Orca passes to agents. It also strips Orca's per-session caller-identity env (`ORCA_AGENT_SESSION_ID`, `ORCA_TERMINAL_HANDLE`, `ORCA_BOT_TOOLS_TOKEN`, `ORCA_MCP_TOKEN`, …) from **its own child** before spawning the CLI. It never patches the vendor CLI bundle and never terminates another Doubao process.

## Optional: real `session/delete`

The Doubao CLI's ACP server does not register `session/delete` (it answers `-32601`), so the shim degrades gracefully with `{}` and Orca's model-catalog probe still works. Deleting cloud history requires an **explicit, reversible** patch of the installed CLI, run by you:

```powershell
# Windows
node tools\patch-doubao-cli-session-delete.js "$env:LOCALAPPDATA\doubao_cli\app\current\resources\js_app\entry-cli-router\main.js"
node tools\restore-doubao-cli.js "$env:LOCALAPPDATA\doubao_cli\app\current\resources\js_app\entry-cli-router\main.js"   # revert
```

```bash
# macOS
node tools/patch-doubao-cli-session-delete.js "$HOME/Library/Application Support/doubao_cli/app/current/resources/js_app/entry-cli-router/main.js"
node tools/restore-doubao-cli.js "$HOME/Library/Application Support/doubao_cli/app/current/resources/js_app/entry-cli-router/main.js"   # revert
```

The patch keeps `<main.js>.before-session-delete`; a CLI self-update simply overwrites it (re-run the patch if you want deletion back). `Deactivate` and `Roll back` restore that backup if it exists.

## Known limits

- On Orca **1.4.283**, a newly created Kimi chat can be evicted (`closeCause: evict`) right after the ACP handshake, before the first prompt is delivered. The bridge starts and the handshake completes; this is an Orca session-lifecycle change rather than a shim failure. If you hit it, use an older 1.4.28x build or the Orca CLI's terminal surface until Orca fixes the regression.
- The chat tab still says **Kimi**; Orca's manifest has no agent contribution yet, so a plugin cannot add a "Doubao" agent.
- Doubao ACP sessions live in memory in the CLI, so Orca is the only place that keeps the transcript. Do not expect `session/load` to work after restarting the CLI.
- Updates of the Doubao CLI replace `%LOCALAPPDATA%\doubao_cli\app\current` (Windows) or `~/Library/Application Support/doubao_cli/app/current` (macOS); the path stays stable, so the shim keeps working.
- On macOS the installed shim is built locally, so the first install and every reinstall needs Xcode Command Line Tools. A published `darwin-arm64` release asset (url + SHA-256 in `src/worker.ts`) will remove that requirement.
- macOS has no `chattr` equivalent and the plugin does not need one; the shim is a normal 0755 file under `~/.doubao-acp/bin`.

## 中文说明

这是把豆包 CLI 的 ACP 服务接进 Orca 的非官方插件。Orca 的插件清单目前没有“注册新 agent”这类贡献点，所以它把豆包挂到 Orca 内置的 **Kimi** 槽位：在 Orca 里点 Kimi 聊天，实际由豆包回答，消耗豆包账号额度，不需要 API key。0.4.0 起同一份 `shim.c` 同时支持 Windows 与 macOS。

安装：装上插件后，右侧栏打开 **豆包 ACP**，点 **安装 / 修复桥接**，把面板给出的路径填进 **设置 → Agent 命令覆盖（agentCmdOverrides）→ kimi**，重启 Orca，即可在 Kimi 里和豆包对话（插件不代写 Orca 设置）。Windows 会下载固定版本的 shim 资产并校验 SHA-256；macOS 会用本机 `xcrun clang` 编译 `shim/shim.c`，首次安装前需要 `xcode-select --install`。**回滚**会清掉插件装的所有文件，并提示你在设置里删掉 kimi 槽位，恢复 Orca 原来的 Kimi。

思考强度直接用输入框里的 **模型** 按钮选：按钮会同时显示模型和当前档位（低 / 中 / 高 / 极高 / 最高），选完下一轮对话生效，不用重启 Orca；当前模型不支持的档位会自动退到最高可用档。插件面板不再单独放思考强度卡片。Orca 原生模型选择器只有在 `agent-model-catalog.db` 里带有每个模型的 `efforts` 时才会显示思考强度；运行 `py -3 tools/patch-orca-effort-catalog.py`（macOS 用 `python3 tools/patch-orca-effort-catalog.py`）会把 `doubao model list --json` 的 19 个模型档位写进 catalog（先备份），重启 Orca 后即可在原生选择器里选。原生菜单的档位文案来自 Orca 自带中文语言包，而插件语言包只对市场安装生效；本地开发插件要再跑一次 `py -3 tools/patch-orca-locale-zh.py`（macOS 用 `python3`，会备份原文件），然后完全退出并重开 Orca，原生菜单才会显示“低 / 中 / 高 / 极高 / 最高”。macOS 修改的是 `/Applications/Orca.app` 内解包后的 locale，Orca 更新会覆盖，需重跑；脚本会打印备份路径与 `cp` 还原命令。

状态栏的 **豆包 2.3k** 是订阅额度剩余点数；点开面板的 **额度与用量** 可以看到套餐/赠送余额、已用比例、刷新时间，以及近 30 天按本地日期聚合的每日彩色柱状图（柱高表示点数，颜色表示相对峰值；没有消耗的日期也会保留）和按模型拆分的饼图。模型饼图可在 **每日** 与 **近 30 天** 两种口径间切换。额度不是原始 token：豆包 ACP 不透出 `context_window_usage`，接口也只返回“按 token 折算”的点数。

Cookie 失效时：Windows 用管理员 PowerShell 运行 `tools\refresh-doubao-cookie.ps1`，它会用 VSS 快照读取豆包桌面端的登录 Cookie，解密后写到 `%LOCALAPPDATA%\doubao-acp\doubao-cookie.txt`；macOS 运行 `python3 tools/refresh-doubao-cookie.py`，它会从钥匙串依次尝试 `Doubao Browser Safe Storage`、`Doubao Safe Storage` 并选用能解密样本的密码、解密 `~/Library/Application Support/Doubao/Default/Cookies`，写到 `~/.doubao-acp/doubao-cookie.txt`（0600），不需要第三方 Python 包。这个文件等同登录凭证，不要提交到 Git。

## License

MIT

## 卡死不再静默

桥接（`doubao-acp-shim`，Windows 为 `.exe`）内置看门狗：对话里长时间没有输出只会插一条“⚠️ 桥接提示”（默认不中止回合，有工具在跑时阈值翻倍）；CLI 进程中途退出会立刻把所有挂起请求判错、自动重启并在重启后自己补 `initialize`，所以下一条消息还能正常用。反复秒退时不再无限重启，而是返回原因（含 CLI 自己的 stderr 末行，例如 `auth_unavailable` → 先 `doubao login`）。

面板里的「桥接健康」卡片汇总近 24 小时的卡顿提示、超时中止、CLI 重启次数，异常时红/黄徽标。阈值默认 `warn=180s`、`abort=0`（关闭）、非 prompt 请求 `30s`，改 `doubao-acp-watchdog.txt`（与 shim 同目录，`warn=120000` 这种毫秒写法）或环境变量 `DOUBAO_ACP_WARN_MS` / `DOUBAO_ACP_ABORT_MS` / `DOUBAO_ACP_REQUEST_MS` 即可。

## 0.4.0

- **跨平台**：`shim.c` 改为单文件平台兼容层——Windows 继续用 `CRITICAL_SECTION` / `Interlocked*` / `CreateProcessW`，macOS 用递归 `pthread_mutex`、`__atomic_*`、`posix_spawn`，ACP 协议逻辑单源。macOS 首次安装用 `xcrun clang -O2 -pthread` 本机编译（需要 Xcode CLT）；`SHIM_RELEASES` 已留 `darwin-arm64` 位置，填入 `{url, sha256}` 后自动改为下载。
- **路径**：豆包 CLI、shim、日志、effort、Cookie、备份、Orca 数据全部按平台映射；`shimDir` 支持 macOS 前导 `~/`；`pluginDir()` 改为读 `orca-plugin.json` 的 `id === 'doubao-acp'`，可识别 `plugins/<key>/current` 文本指针或符号链接指向的内容哈希目录。
- **安装/更新**：POSIX 先写 `*.tmp-<pid>-<ts>`、`chmod 0755`，再原子 `rename`；旧二进制被占用时改名 `.old-<ts>` 后重试，失败清理临时文件。Windows 安装流程与常量（v0.3.12 资产 URL + SHA-256）保持不变。
- **工具**：新增 macOS 的 `tools/refresh-doubao-cookie.py`（Keychain + PBKDF2-SHA1/1003 + AES-128-CBC，零第三方依赖，0600 原子写盘，退出码 2 表示钥匙串缺失/拒绝）；`patch-orca-effort-catalog.py` 与 `patch-orca-locale-zh.py` 按 `sys.platform` 取路径，后者新增 `--locale-dir` 并提示 macOS 会修改签名 bundle、更新后需重跑。
- **修复**：`cap_full_logs()` 删除重复加锁；看门狗熔断后把子进程句柄/pid 置无效，使 60 秒 `bridge-down retry` 真正可达；POSIX 重启时先发布新 pipe 再关旧写端、下游在 gen 变化后关闭旧读端，避免 fd 复用与泄漏；macOS 启动日志改为拼接 `argv`；`main` 忽略 `SIGPIPE`。
- 面板「ACP 桥接」卡片新增一行运行平台；Windows 行为与 v0.3.12 等价，未做额外调整。

## 0.3.12

- 修 0.3.11 的回归：`deactivate` 原本无条件删除 shim、`.old-*`、日志、cookie 等，而 **dev 插件每次重载也会走 `deactivate`**，于是重载一次就把正在用的 `doubao-acp-shim.exe` 连同 `logs/` 删掉（Kimi 槽位仍指向该路径 → 桥接直接不可用，且日志丢失无法排查）。
- 现在 `deactivate` 先**只读**检查 Orca 的 `agentCmdOverrides.kimi` 是否仍指向本 shim：仍指向（插件在用，含普通重载）→ 只释放定时器、不动文件；已解除（真的卸载/回滚）→ 才执行完整清理。`回滚`/`卸载` 仍是一次性清干净（shim、`.old-*`/`.running-*`/`.before-*`、`logs/`、cookie、effort、备份目录，并还原被显式补丁的 `main.js`）。
- 更正 effort 路径：`doubao-acp-effort.txt` 实际与 exe 同目录（`bin\`），清理原先指向了上一级目录，会漏删。

## 0.3.11

- 按 Orca 目录审核（issue #3）五项整改，插件只管理自有文件：
  1. **不再写 Orca 私有库**：删除全部 `profile-state.db` 写入与 `backupDb()` 全量副本；状态检测改只读打开；`agentCmdOverrides.kimi` 改由你在 Orca 设置里手动粘贴（worker 只有 `settings:own`，没有写全局设置的受支持接口）。
  2. **不再自动改 CLI**：移除启动时对 `entry-cli-router/main.js` 的自动补丁；`session/delete` 仍转发，未补丁时回 `{}` 优雅降级；真删改为显式、带备份、可还原的 `tools/patch-doubao-cli-session-delete.js` + `tools/restore-doubao-cli.js`。
  3. **不再杀无关进程**：删除共享 `doubao.exe --type=service` 的检测与 `TerminateProcess`；仍只剥离**自己子进程**的单会话身份变量。
  4. **补 `deactivate` 与彻底清理**：卸载/禁用时清掉 shim、`.old-*`/`.running-*`、日志、cookie、effort、备份目录，并从备份还原被显式补丁的 `main.js`；回滚走同一套清理。
  5. **聊天日志默认关**：`acp-in/out.log` 只在 `DOUBAO_ACP_LOG_FULL=1` 时开启，8 MiB 上限并轮转为 `.1`；`shim.log` 同样限容。
- 验证：`gcc -Wall -Wextra` 零警告；`esbuild` 转译通过；`deactivate` 沙箱清理 9 项全过；实测默认不产生全量日志、opt-in 才产生、vendor `main.js` 哈希运行前后不变。详见 `docs/directory-review-fix.md`。

## 0.3.10

- 修「Resource not found」（`-32002 sessionNotFound`）：豆包共享服务偶发断开重启会丢掉内存里的活跃会话，bot 接着发 `session/prompt` 就报错（本地记录其实还在）。桥接现在记下最近一条 prompt 与会话 cwd，撞上该错误时自动补 `session/load` 重建会话、再用内部 id 重试原 prompt，最终回包改回 Orca 原始 id 转发，流式更新照常透传——**对 Orca 透明，bot 不再看到 Resource not found**；load 失败才透传原错误。
- 复现验证：建会话→prompt 成功→杀共享服务→再 prompt，修复后返回 `end_turn`（修复前为 -32002）。详见 `docs/prompt-session-recover.md`。

## 0.3.9

- 根治「Orca 清除聊天，豆包侧不清理」：豆包 CLI 的 ACP 服务端原本没注册 `session/delete`（回 `-32601`），旧桥接只代答 `{}`、丢本地 id，云端会话与本地 `acp:*` 存储都留着。当时桥接启动时幂等地给 CLI 的 `entry-cli-router` 打补丁，注册真正的 `session/delete`（调 `deleteConversation` 真删云端会话＋对本地键写 null 墓碑），并声明 `delete:{}` 能力；补丁生效时重启共享服务加载新 JS。**（0.3.11 起自动补丁与重启共享服务已移除，改为你显式运行补丁脚本。）**
- `session/delete` 改为转发给 CLI；仅当未补丁 CLI 回 `-32601` 时才回退 `{}`（保住 Orca 模型目录探针）。
- 已端到端验证：删除返回 `{}`、云端会话不可见、`session/load` 回 `-32002`、重复打补丁幂等拒绝。详见 `docs/session-delete-root-fix.md`。

## 0.3.8

- 修「Kimi isn't signed in.」误报：桥接自己生成的错误原来统一用 JSON-RPC `-32000`，而 ACP 把 `-32000` 定义为「需要认证」，Orca 据此渲染成未登录文案和 Sign in 按钮（超时/中止后紧跟两处未登录提示即此）。现在改用 `-32603`（内部错误）。
- 修回合结束后看门狗仍在计时：`session/set_config_option(mode)` 的合成回包用只认字符串的解析读 `id`，而 Orca 的 id 是数字（`"id":3`），挂起记录没清、30 秒后仍报 `aborted stalled request id=3`。改用 `request_id()` 后数字 id 也能正确清账。
- 模型兜底再加固：桥接转发的模型设置请求若仍被 CLI 回 `Unknown model`（清单内但本账号不可用等），就地改写成成功并保留当前模型，不再丢整回合。
- 修共享后台串会话身份（`ORCA_AGENT_SESSION_ID` / `ORCA_TERMINAL_HANDLE` / `ORCA_BOT_TOOLS_TOKEN` / `ORCA_MCP_TOKEN` 等）：工具执行跑在按用户单例、跨会话常驻的 `doubao.exe --type=service` 里，它会继承首个拉起者的环境，导致后续所有会话的命令都以第一个 chat/bot 的身份执行。桥接现在①拉起 CLI 前剥离这些单会话变量；②启动时检测已被污染的共享服务并替换它，让它从干净的子进程重新拉起（宿主级 `ORCA_USER_DATA_PATH` 等保留）。带 `DOUBAO_ACP_SVC_DRYRUN` 可只检测不替换。**（0.3.11 起第②步已移除：只剥离自己子进程的环境，不再检测/终止共享服务。）**
- 编译需要 `-lntdll`（已在两处 README 同步）。

## 0.3.7

- 修「Kimi didn't accept this message: Invalid params: Unknown model」：bot 里可能带着别的 agent 的模型 id（例如 Codex 的 `gpt-5.6-sol`），豆包 CLI 不认就整回合报错。桥接现在记住 CLI 自己声明的模型清单，遇到清单外的 id（`session/set_config_option` 的 `configId=model` 或 `session/set_model`）直接回成功并保留当前模型，日志记一行 `model '<id>' is not a Doubao model, kept the current one`；合法 id 仍照常下发。

## 0.3.6

- 修看门狗的误报：桥接自己代答的请求（`session/delete`、`session/set_config_option` 的 mode 回包、桥接熔断时直接返回的错误）没有清掉挂起表，回合结束后看门狗仍在给这些 id 计时，30 秒后插提示、60 秒后再报一次超时。现在代答即清账，空闲时不再产出任何卡死告警。

## 0.3.5

- 修 0.3.4 的启动失败：注入的 `sessionCapabilities.delete` 从布尔 `true` 改为空对象 `{}`。Orca 的 ACP schema 要求能力标记是对象，布尔值会让整个 `initialize` 回包被判为 `Invalid ACP response: initialize`，表现为「Kimi couldn't start」。

## 0.3.4

- 看门狗只提示不中止：`abort` 默认关闭，CLI 长时间无新输出只插一条提示；有工具在跑时阈值自动翻倍，不再把长命令误判成卡死。
- CLI 进程中途退出立刻给出明确错误（不再静默），自动重启、重启后自己补 `initialize`，握手完成前不放行请求；连续秒退时退避并熔断，把 CLI 自己的 stderr 原因带回对话。
- Kimi 槽位的 `auto` 正确下发为 CLI 的 `bypass_permissions`，并兜底代答 `session/request_permission`，不再每条命令都弹权限。
- 启动 CLI 时固定 `--model`（默认 DeepSeek V4.1 Flash），避免全部会话落到豆包默认的 GLM 5.4；可用 `doubao-acp-model.txt` 覆盖。
- 声明并代答 `session/delete`，Orca 的模型目录探测不再因 `cannot delete a session` 失败，模型下拉可列出全部模型。
- 面板新增「桥接健康」卡片（卡顿告警 / 超时中止 / CLI 重启）；额度接口登录失效时给出可操作的提示，失败缓存缩短到 1 分钟。
