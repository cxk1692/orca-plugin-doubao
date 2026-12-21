# doubao-acp-shim

A small native wrapper (C, one source file) between Orca's ACP client and `doubao acp serve`. Windows builds with MinGW-w64 gcc against Win32; macOS builds with clang against pthread/POSIX.

## Why it exists

The Doubao CLI speaks ACP v1, but two details disagree with what Orca's structured-agent client expects:

| Orca sends | Doubao expects |
| --- | --- |
| `session/set_config_option { configId: "mode", value: "auto" }` | `session/set_mode { modeId: ... }` (ACP only defines `set_mode`) |
| checks the child's advertised mode against the launch mode and restarts it when they differ | only advertises `default`, `plan`, `bypass_permissions`; its ACP mode `auto` is easy to miss |

The shim:

- spawns `doubao acp serve` with inherited stdin/stdout closed, and creates its own pipes for Orca;
- when Orca asks for `configId: "mode"`, replies itself with a valid `set_config_option` result and separately sends `session/set_mode` to Doubao under an internal id whose reply it swallows;
- injects a `mode` entry into `configOptions` on `session/new` and on updates, adds `auto` to `availableModes`, and rewrites `currentModeId` / `current_mode_update` to `auto`;
  Orca's Kimi adapter maps `full-access` to ACP `auto`, so this keeps the advertised mode and the launch mode aligned;
- drops the stale config-option update after a synthetic mode reply, so the mode entry is not erased;
- ignores the extra argv Orca passes (`acp`, `--dangerously-skip-permissions`) because Doubao rejects unknown arguments;
- answers Orca's pre-launch `--version` probes with `kimi, version 2.5.1` (Orca's Kimi chat requires >= 2.5.0);
- writes watchdog and CLI stderr logs next to itself; full `acp-in.log` / `acp-out.log` traffic is opt-in with `DOUBAO_ACP_LOG_FULL=1`.

## Build

```powershell
# Windows (MinGW-w64), from this directory
$shimOut = Join-Path $env:TEMP 'doubao-acp-shim.exe'
gcc -O2 -o $shimOut shim.c -lntdll
```

```bash
# macOS, from this directory
shim_out="${TMPDIR:-/tmp}/doubao-acp-shim"
xcrun clang -O2 -pthread -o "$shim_out" shim.c
```

Never build into an installed plugin's `assets/` directory: that changes its
content hash and Orca correctly refuses to load it. `shim.c` is committed so
the binary can be audited and rebuilt. The plugin uses a local asset in a source
checkout when present, otherwise it downloads a source-pinned release asset or
compiles the source on macOS.

## Notes

- `shim.c` has one `#if defined(_WIN32) ... #else ... #endif` platform layer: Win32 `CreateProcessW` / named pipes / `CRITICAL_SECTION` / `Interlocked*` on Windows, `posix_spawn` / `pipe` / recursive `pthread_mutex` / `__atomic_*` on macOS. The relay logic is shared.
- `argv[0]` is the shim itself. It resolves the CLI from `%LOCALAPPDATA%\doubao_cli\app\current\doubao.exe` on Windows, or `~/Library/Application Support/doubao_cli/app/current/doubao` on macOS; `DOUBAO_ACP_CLI_EXE` overrides both for tests.
- On macOS the shim ignores `SIGPIPE`, so Orca closing its end of the pipe becomes a normal shutdown instead of a signal.
- The shim watches `doubao-acp-account-generation.txt` beside itself. Guided
  account switching and profile switches change the marker; an older session
  then exits and stops only the CLI child it created, forcing a new chat instead
  of crossing accounts.
- On Windows the shim reads `doubao-acp-active-account.txt` beside itself once
  at startup. When non-empty, that plugin-managed root replaces `LOCALAPPDATA`
  only in the environment of the shim's own CLI child. The shim lookup and all
  other processes keep their original environment.

## Watchdog: a stall becomes a warning, then an error

The shim never lets a request hang silently. It watches the CLI's output and:

- after `warn` ms with no output, injects a `session/update` message into the chat:
  `⚠️ 桥接告警：豆包 CLI 已 N 秒没有输出，可能已卡死；到 M 秒会自动中止本回合。`
- at `abort` ms, answers that request with a JSON-RPC error
  (`豆包 CLI 无响应（超时），本回合已中止；请重试，或重新打开该对话。`);
- if the CLI process dies, fails every pending request at once
  (`豆包 CLI 进程已退出…`), restarts it, and re-runs `initialize` itself so the
  next `session/new` still works;
- if the CLI dies again within 20 s three times in a row, it stops restarting
  (goodbye restart storm), answers new requests with the reason plus the CLI's
  own last stderr line (e.g. `auth_unavailable` → run `doubao login`), and retries
  one spawn a minute later;
- events are written to `logs/shim.log` as `WATCHDOG ...` lines, which the panel
  turns into the 桥接健康 card (卡顿告警 / 超时中止 / CLI 重启).

Thresholds (ms, defaults `warn=180000`, `abort=0`, `request=30000`) come from,
in order: `doubao-acp-watchdog.txt` next to the shim (`warn=120000` style), then
the env vars `DOUBAO_ACP_WARN_MS`, `DOUBAO_ACP_ABORT_MS`, `DOUBAO_ACP_REQUEST_MS`.
Values below 5000 are ignored; if `abort < warn`, `abort` becomes `warn * 2`.

### Warn-only by default, and an account-neutral model default

- `abort` now defaults to **0 (off)**: the shim only posts a hint into the chat and never kills a turn. Set `abort=240000` in `doubao-acp-watchdog.txt` (or `DOUBAO_ACP_ABORT_MS`) to turn the kill back on. `warn` defaults to 180 s, and doubles to 360 s while a tool call is still running, because a build or a long command is silent on stdout too.
- By default the shim does not pass `--model`; the signed-in account chooses its own CLI default. Override with `doubao-acp-model.txt` next to the executable (one model id/name, or `-` for the CLI default) or `DOUBAO_ACP_MODEL`. If an explicit model is rejected after an account or plan change, the shim retries once without `--model` and records the fallback in `shim.log`.

### Model list in Orca ("聊天默认" / bot model picker)

Orca only lists an ACP agent's models through a throwaway session it deletes afterwards; if `initialize` does not advertise `sessionCapabilities.delete`, it logs "kimi cannot delete a session, so it lists its models only in chats" and the picker falls back to the single configured model id. Doubao has no `session/delete`, so the shim advertises `delete: {}` in the initialize reply and forwards `session/delete` to the CLI; when the unpatched CLI answers `-32601`, the shim replies `{}` itself (a listing session never ran a prompt, so there is nothing to clean up on the CLI side).
