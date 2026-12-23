# Doubao ACP Bridge

Unofficial Orca plugin that connects Orca's built-in Kimi slot to the official
Doubao CLI over ACP. It is not affiliated with ByteDance.

```text
Orca (Kimi slot) -> doubao-acp-shim[.exe] -> doubao[.exe] acp serve
```

The native shim keeps Orca and Doubao's ACP dialects compatible, translates
permission-mode configuration, preserves reasoning effort, recovers dropped
sessions, and reports stalled or crashed CLI children. The same audited
`shim/shim.c` builds on Windows x64 and macOS Apple silicon.

## Requirements

- Orca 1.4.248 or newer.
- Official `@bytedance/doubao-cli` installed at its standard location.
- Windows x64 or macOS on Apple silicon.
- Windows needs access to GitHub Releases for the pinned shim asset. macOS can
  use the release asset, or build locally with Xcode Command Line Tools.

## Install

1. Install the plugin from Orca's community catalog or from
   `maolouis/orca-plugin-doubao`.
2. Open the **Doubao ACP** panel and choose **Install / repair bridge**.
3. Copy the shown shim path into Orca **Settings -> Agent command overrides ->
   kimi**. The plugin does not write Orca's private settings database.
4. Restart Orca and open a new Kimi chat.

Default locations:

| Item | Windows | macOS |
| --- | --- | --- |
| CLI | `%LOCALAPPDATA%\doubao_cli\app\current\doubao.exe` | `~/Library/Application Support/doubao_cli/app/current/doubao` |
| Shim | `%LOCALAPPDATA%\doubao-acp\bin\doubao-acp-shim.exe` | `~/.doubao-acp/bin/doubao-acp-shim` |
| Logs | `%LOCALAPPDATA%\doubao-acp\bin\logs` | `~/.doubao-acp/bin/logs` |

The plugin manages only its own shim directory, logs, temporary login QR image,
and settings. It reads Orca's `profile-state.db` read-only to report whether the
Kimi override is wired. It does not modify Orca files or databases, patch the
Doubao CLI, terminate unrelated processes, or extract credentials from other
applications.

## Login and guided account switching

The panel's **Login CLI** button runs the official command:

```text
doubao login --qr=png
```

It renders the temporary PNG produced for that exact local CLI login process
(parsing `QR_IMAGE=` or `QR code:` paths). The worker starts the flow in the
background and returns a `starting` state immediately, so the panel never hangs
a request for minutes; a 2-second in-memory `doubao.login.state` poll in the
panel guarantees the QR still renders if a push event is missed. Each QR is
saved under a brand-new local file name (Orca caches `<Image>` by path) and
deleted after success, cancellation, expiry, or worker shutdown. Before the
PNG exists on disk the worker retries reading it instead of killing the CLI.

The official `login` flow depends on the shared Doubao CLI service, which
`logout` tears down. Because official `login` has no QR during that restart
window and transiently exits with `conflict` / code 7, the worker retries
transient pre-QR failures automatically within a bounded budget (~3 minutes),
honours a scan window matching the official ~60-second QR lifetime, and keeps
identity (`auth status`) polling paused while login/QR is active so probes do
not trigger IPC `conflict`. Cancel works immediately even during retry backoff,
and **Refresh QR** always starts a clean login run.

If the CLI is already signed in, **Login CLI** never logs it out on its own;
official `login` preserves an existing session and reports it without
short-circuiting `switchAccount`. **Guided account switch** requires a second
explicit confirmation because the official CLI supports only one active
account and switching requires a fresh QR login. Its official `logout`
interrupts running Doubao CLI tasks; the plugin runs `logout` first, then
changes the non-secret account-generation marker (so Orca does not reconnect
ACP clients into the service while `logout` tears it down). Every running shim
watches that marker: on change it exits and stops only the CLI child it
created. After the new login succeeds, the plugin verifies the account online,
refreshes `model list`, and refreshes quota. Open a new chat after switching.
The plugin never reads, stores, or copies login credentials.

## Models and automatic refresh after account switch

After a verified login or an account change, the plugin runs
`doubao model list --json` for the signed-in account and writes a non-secret,
account-bound snapshot `doubao-acp-account-models.json` beside the shim. The
snapshot supplies the ACP `availableModels` catalog Orca displays and maps
preferences across accounts; it does **not** force its `selectedModelId` into
`acp serve --model` on every launch (official `session/new` otherwise reverts to
the account default on each new session anyway).

The shim distinguishes an explicit override from the user's remembered choice:
an explicit override in `doubao-acp-model.txt` or `DOUBAO_ACP_MODEL` (`-` disables
it) is passed as `--model` (and retried once without `--model` if the CLI rejects
it at startup). Otherwise the shim resolves `doubao-acp-last-model.txt` (written
only when a model selection succeeds) against the current account's catalog by
ID then display name, and before a prompt sends a synthetic
`session/set_config_option` only when the session's `currentModelId` differs.
Successful `session/set_config_option` / `session/set_model` calls also update
`last-model.txt` and the local snapshot's `selectedModelId` atomically (leaving
its fingerprint/version unchanged so model picks do not restart agents), so
restarts and other chats inherit the user's real last choice rather than the
account default.

Model requests from Orca that still carry a model ID from another account (or a
retired ID) are remapped to a valid current-account model and forwarded to the
CLI instead of being rejected locally with `-32602`; CLI `Unknown model` /
`Invalid model` errors on a switch fall back gracefully to the current model.
`session/new` responses keep the CLI's real `currentModelId` and replace only
`availableModels`, so the picker never lies about what the session is running.

If the identity cannot be verified, the account is switching, `userId` on the
snapshot differs from the newly verified CLI account, or `model list` fails,
the snapshot is cleared before reuse instead of serving another account's
models. Shims never apply a remembered model ID when no verified catalog
snapshot exists.

Reasoning effort explicitly selected for a session by Orca (or passed via
`--effort` / `--reasoning-effort`) is remembered for that session and written to
`doubao-acp-effort.txt` beside the shim. Panel edits to `doubao-acp-effort.txt`
made while a shim process is running take precedence on that session's next
prompt; the value already in the file when a shim process starts is only a
baseline and never overrides a new session's own effort (including when Orca
skips an effort RPC because the session already reports the target effort).
### Model selection and `--model` limits

Orca's `kimi` launch catalog rejects launch-time `--model` itself
(`Agent kimi does not support launch-time model selection`), before the shim
runs. The bridge therefore does **not** take over any other agent slot (such as
`copilot`): within the bridged `kimi` slot, new ACP sessions keep the user's last
explicit model selection when it resolves in the current account's catalog, map
by display name across accounts, and otherwise follow the current account's
default/current model. Pick a model or effort inside an Orca chat's model menu.
Model IDs must be real IDs from the current account's catalog, not display names.

The plugin does not patch Orca's model catalog or locale files.

## Quota and usage

Detailed quota and timeline display uses the plugin-owned `doubao-cookie.txt`.
The plugin never extracts, decrypts, or copies browser cookies or official CLI
session credentials. Because official `overview` and `timeline` responses do
not include a `user_id`, the worker verifies the cookie's owner through the
official account-info endpoint (`accounts.doubao.com/passport/account/info/v2/`),
reading only `data.user_id` / `user_id_str` and discarding all other fields. A
quota request runs only when that verified cookie user ID equals the verified
CLI user ID (and the stored SHA-256 + `cliUserId` binding, when present, matches).

While the worker is active, it checks local CLI identity every five seconds
(skipping while login/QR is active and treating transient `conflict`/timeout as
`unknown` rather than an account switch). A confirmed identity change or
logout clears the quota cache and withdraws the old values from the panel and
status bar. Every cache lookup checks the CLI identity and authorization
fingerprint. Every fresh authorization re-verifies cookie ownership via the
official passport endpoint and matches the overview account ID whenever
overview includes one. A late response superseded by a newer generation or
identity change cannot restore discarded values.

Only when the plugin-owned authorization's `user_id` (verified via official
passport `user_id`, and matched against overview `user_id` when present) equals
the verified CLI user does the plugin store that CLI user ID and a SHA-256
fingerprint of the plugin-owned authorization. A same-account CLI re-login can
then resume quota reads while that authorization and its fingerprint remain
unchanged, and returning to a previously verified account A after B automatically
restores A's own archived slot from plugin-owned `usage-accounts/<userId>.json`
without overwriting another account's primary cookie file. The plugin does not
extract, decrypt, refresh, or automatically renew a Cookie. A different CLI
account can never see the old account's numbers: cross-account reuse is refused
and any in-flight response from before a switch is discarded.

After switching to a different CLI account, the old web authorization naturally
belongs to the previous account and is refused rather than replayed across
accounts. To bind web quota for the current account, open **更新额度授权 Cookie**
in the panel, sign in to `doubao.com` in a browser under the same user ID as the
CLI, paste the cookie (a `Cookie: ...` header line is accepted), and click save.
The plugin checks `user_id` with the official endpoint first and writes the
plugin-owned file only on a match.

Verified cookies that you explicitly saved are also archived per `user_id`
under plugin-owned `usage-accounts/<userId>.json` (mode 0600, removed by cleanup).
When switching A -> B -> A, a previously verified cookie for A's `user_id` is
restored automatically; every fresh overview still re-verifies passport
`user_id` against the live CLI `user_id` before showing numbers. A cookie file
whose contents were externally changed or replaced is never silently inherited
from the archive. Alternatively the official page remains authoritative:

```text
Doubao web or desktop -> Settings -> Subscribe to Doubao Pro
                       -> Subscription and quota management
```

The card distinguishes CLI not signed in, web authorization expired, request
failure, and a successful response with empty quota data. Empty data is not
called “no subscription”; only the official page is authoritative. A guided
account switch clears cached usage before rendering the next account. This is a
partial mitigation for issue #8 because the official CLI currently exposes no
documented usage command.

Some personal subscriptions leave `quota_balance_overview` empty and report
quota as `package_entitlement_groups[].entitlements[]`. Version 0.4.1 derives
package/gift buckets and remaining points from that shape instead of showing
zero, and a successful response with no quota entries no longer renders a
misleading 0/0 card (issue #9).

## Runtime diagnosis and upgrades

The panel checks the top-level official runtime files' link counts read-only,
including `doubao[.exe]` and `update[.exe]`. An extra hard link can make the
official launcher report "runtime missing or invalid" even though the files
exist. The plugin reports the exact affected paths but never deletes the
mirror, edits the runtime, or kills a process. Remove only a hard-link mirror
you created, then retry the official CLI; when
the source is unknown, repair with the official installer.

Version `0.3.12` passed the original directory review but predates
account-neutral model startup, one-shot invalid-model fallback, guided switching
and old-session fencing. Marketplace mirrors may still say `0.3.12` is
up-to-date. In that case remove the catalog-installed copy and install the
current Git source/release, run **Install / repair bridge**, update the Kimi
override to the displayed shim path, fully restart Orca, and open a new chat.
See [upgrade and recovery](docs/upgrade-recovery.md) for the version and
integrity-error matrix.

## Watchdog and privacy

`shim.log` contains operational watchdog metadata. Full ACP traffic logging is
off by default and is enabled only with `DOUBAO_ACP_LOG_FULL=1`; traffic logs
are capped and rotated. The shim strips Orca per-chat identity variables from
its own Doubao child so a shared Doubao service cannot pin one chat's identity.

The shim terminates only the child process it created. The panel cancels only
the official login process it created. No unrelated Doubao or Orca process is
terminated.

## Build and test

```powershell
# Windows (MinGW-w64). Build outside the immutable plugin content directory.
$shimOut = Join-Path $env:TEMP 'doubao-acp-shim.exe'
gcc -O2 -Wall -Wextra -Werror -o $shimOut shim\shim.c -lntdll
python tests\test_shim.py -v
```

```bash
# macOS Apple silicon
shim_out="${TMPDIR:-/tmp}/doubao-acp-shim"
xcrun clang -O2 -pthread -Wall -Wextra -Werror \
  -o "$shim_out" shim/shim.c
python3 tests/test_shim.py -v
```

These commands are for a source checkout. Never compile in an installed
`.../plugins/<id>/<contentHash>` directory: writing `assets/` there breaks
Orca's integrity check. For a local manual test, copy the temporary output to
the plugin-owned shim directory shown by the panel, not to plugin content.

The tagged plugin source contains no binary or archive. CI builds and tests the
Windows and macOS shims separately; the manual release workflow publishes both
assets only after both jobs and their SHA-256 checks pass.

## v0.4.3

- Fix guided account switch and QR login against real Doubao CLI 2.38.x behavior:
  recognize real login-lock and shared-service recovery messages (`登录会话正被其他
  CLI 进程使用`, online re-verification failures, service warm-up timeouts) as
  transient and retry within budget; never retry explicit phone rejection.
- Auto-refresh expired or dropped QR codes instead of leaving the panel stuck on
  a dead/expired code; verify full PNG (`IHDR` + `IEND`) before publishing so
  half-written files are never shown; give login verification a bounded
  shared-service warm-up window and never leave `switchInProgress` stuck.
- Skip redundant `logout` when the CLI is already logged out and refuse to
  restart an in-progress guided switch that already has a live QR on screen.
- Stop pinning previous-account models after switching: clear another
  account's snapshot immediately, rebase `last-model.txt` to the resolved
  current-account model ID, never apply `last-model` without a verified catalog,
  reload changed snapshots in long-running shims, and stop retrying a model sync
  that the CLI rejects. Never pin another account's model on sessions.
- Archive explicitly verified web quota cookies per verified `user_id` so
  returning to an account restores its own quota automatically while keeping
  strict anti-cross-account binding and live passport checks.

## v0.4.2

- Fence already-running current shims before a guided account logout, stopping
  only each shim's own CLI child so an old conversation cannot cross accounts.
- Bind an existing plugin-owned quota authorization to the verified CLI user
  and its SHA-256 fingerprint; reject mismatches and discard stale in-flight
  responses. Cookie extraction and automatic renewal remain out of scope.
- Diagnose extra hard links in the official runtime read-only, show stale
  plugin versions, and document safe upgrade/content-hash recovery (#12).
- Pin both new native shim digests in source. The release publishes the exact
  Windows x64 and macOS arm64 artifacts that passed the pre-release CI run.

## v0.4.1

- Read quota from `package_entitlement_groups[].entitlements[]` when
  `quota_balance_overview.top_items`/`summaries` are empty, including
  thousands-separated amounts and gift entitlements (issue #9).
- Fall back to package + gift remaining when `total_remaining_amount` is absent.
- A successful quota response with no entries shows guidance and the official
  page instead of a misleading 0/0 quota card.

## v0.4.0

- macOS Apple-silicon paths, POSIX process/pipes, atomic executable install,
  and the same protocol behavior as Windows.
- Windows and macOS strict compile plus fake-CLI ACP regression tests in CI.
- Account-neutral startup default and one-shot invalid explicit-model fallback
  (issue #7).
- Official in-panel CLI login QR, cancellation/expiry/refresh handling, current
  user display, and explicitly confirmed guided account switching.
- Cross-account cache clearing and new-chat guidance after a successful switch.
- Clear quota error states and official-page fallback; partial mitigation for
  issue #8 without adding credential extraction.
- Manual two-platform release gate: no tag or push publishes early, and the
  GitHub release is created only after both assets and checksums exist.
- Removed legacy tools that modified Orca files/databases, patched the vendor
  CLI, or extracted protected browser/desktop credentials.

## Known limits

- Orca currently has no plugin contribution for a new chat provider, so the tab
  still says **Kimi**.
- `worker-start --agent kimi --model ...` is rejected by Orca's own model
  catalog regardless of the plugin shim. Select the model inside a chat's model
  menu, or let the bridge restore/map your previous model choice on the current
  account automatically.
- The official Doubao CLI supports one active account. Account switching still
  requires logout and a new QR scan; saved multi-account profiles are not
  available through its documented interface.
- Detailed automatic quota reading has no documented official CLI/API
  authorization source. Use the official subscription and quota page when the
  panel reports that authorization is unavailable.

## License

MIT
