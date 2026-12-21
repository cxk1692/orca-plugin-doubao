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
Windows account profile directories and settings. It reads Orca's
`profile-state.db` read-only to report whether the Kimi override is wired. It
does not modify Orca files or databases, patch the Doubao CLI, terminate
unrelated processes, or extract credentials from other applications.

## Login, multi-account profiles and switching

The panel's **Login CLI** button runs the official command:

```text
doubao login --qr=png
```

It renders the temporary PNG produced for that exact local CLI login process.
The QR is never uploaded or logged, and the plugin deletes its local display
copy after success, cancellation, failure, timeout, or worker shutdown. A
second click cannot start a duplicate login; expired QRs can be refreshed.

If the CLI is already signed in, **Login CLI** never logs it out.

On Windows, the **Account quick switch** card adds accounts without logging out
the current one. **Add account** runs the official login into a staging
directory, verifies the resulting account, and moves that directory to
`%LOCALAPPDATA%\doubao-acp\accounts\profiles\<profile-id>`. Each account gets
its own CLI data root; the default account keeps the normal `%LOCALAPPDATA%`
directory. Switching verifies the target with official `auth status`, changes
the non-secret account-generation marker, and updates a marker beside the shim
so its next CLI child receives that root as `LOCALAPPDATA`. Later switches need
no QR scan. The plugin does not read, copy, export or decrypt session files;
the official CLI creates them inside the selected profile directory. A missing
or expired target rolls back to the previous account. Switching interrupts
running tasks and isolates old sessions, so open a new chat afterwards. macOS
keeps logout-and-relogin because changing a CLI child's `HOME` would also affect
its tools and configuration.

**Guided logout and relogin** requires a second explicit confirmation and a
fresh QR scan. Its official `logout` interrupts running tasks. After the login,
the plugin verifies the account, refreshes `model list`, and clears the old
in-memory quota cache. Every running shim watches the account-generation marker
and exits with only its own child on change, so an old conversation cannot cross
accounts. The plugin never reads or copies login credentials.

## Models and invalid-model recovery

The shim no longer pins an account-specific model id. With no explicit setting
it starts `doubao acp serve` without `--model`, letting the signed-in account
choose its own default.

An explicit model can still be set in `doubao-acp-model.txt` beside the shim or
with `DOUBAO_ACP_MODEL`. If that model is no longer available after an account
or plan change, the shim records one diagnostic and retries exactly once
without `--model`. It never loops on the rejected id.

Reasoning effort selected by Orca is written to
`doubao-acp-effort.txt` beside the shim and reapplied before the next prompt.
The plugin does not patch Orca's model catalog or locale files.

## Quota and usage

Existing installations with a previously authorized plugin-owned
`doubao-cookie.txt` keep the detailed quota and timeline display. Version 0.4.0
does not add, run, or document any Cookie extraction, decryption, copy/paste, or
replay mechanism.

Only when the quota response includes an account ID equal to the verified CLI
user does the plugin store that CLI user ID and a SHA-256 fingerprint of the
plugin-owned authorization. A same-account CLI re-login can then resume quota
reads only while that authorization and its fingerprint remain unchanged. The
plugin does not extract, refresh, or automatically renew a Cookie. A different
CLI account cannot reuse the old authorization, and a request that was already
in flight when the account changed is discarded instead of entering the new
account's cache. The official CLI currently provides no documented
machine-readable quota authorization, so an unbound, changed, unidentifiable,
or mismatched authorization is reported with a retry button and the official
page rather than guessed or replayed.

When no supported machine-readable authorization is available, the panel now
falls back clearly instead of sending users to an administrator/Python/profile-
specific refresh script. It points to the official route:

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
- The official Doubao CLI exposes one active account per CLI data directory.
  Windows quick switching uses separate plugin-managed `LOCALAPPDATA` roots and
  relies on the CLI honoring that standard environment variable; it is not a
  documented vendor multi-account API. macOS still uses logout plus a fresh QR.
- Detailed automatic quota reading has no documented official CLI/API
  authorization source. Use the official subscription and quota page when the
  panel reports that authorization is unavailable.

## License

MIT
