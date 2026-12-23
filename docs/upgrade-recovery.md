# Upgrade and recovery

## Which version has which behavior

| Version | Directory status | Account/model behavior |
| --- | --- | --- |
| 0.3.12 | Approved in the original review; some catalog mirrors still resolve here | Predates the 0.4 account-neutral startup and can leave an already-running, account-specific session alive after a CLI login change. |
| 0.4.0 / 0.4.1 | Superseded by 0.4.2 | Starts without an account-specific `--model`, retries one rejected explicit model once, and refreshes the official model list after guided login. |
| 0.4.2 | Published only after the pinned Windows x64 and macOS arm64 artifact bytes pass CI and checksum verification | Adds account-generation fencing, quota request generations/account binding, hard-link diagnosis, safe build paths, and source-pinned v0.4.2 asset digests. |
| 0.4.3 | Built from exact pinned Windows x64 and macOS arm64 CI artifacts and verified by `release.yml` | Fixes guided switch redundancy logout, transient-auth handling, lock/QR auto-retry and unique QR assets; reloads account model catalogs without `copilot` slot overrides; archives verified quota per user ID while strictly refusing cross-account reuse. |

The source tree and a released native shim are separate artifacts. A new native
shim behavior is not installed from a release until both platform assets are
built, tested, published, and their SHA-256 values are pinned in `src/worker.ts`.

## Upgrade from a stale catalog copy

If the catalog reports `0.3.12` as up-to-date, do not infer that it contains the
0.4 fixes. Remove that catalog-installed copy using Orca's plugin UI/CLI, install
the intended current Git release, then:

1. Open the Doubao ACP panel and run **Install / repair bridge**.
2. Copy the displayed shim path into Orca's Kimi agent command override.
3. Fully restart Orca and open a new chat.
4. Confirm the panel version and that `shim.log` shows a new child start without
   an account-specific default `--model`.

The plugin does not terminate old external processes. Guided switching updates
the generation marker; shims from the current source observe it and shut down
only their own CLI child. A 0.3.12 binary cannot observe that marker, which is
why a full Orca restart is required during that upgrade.

## Content hash mismatch / crash loop

Do not compile to `assets/` inside an installed plugin directory. Orca verifies
that directory against its content hash, so any locally written binary causes a
content-hash mismatch and a worker restart loop. Remove and reinstall the
modified plugin copy through Orca. Do not edit the hash or patch Orca's files.

Build a source checkout to a temporary path instead. If manually testing, copy
only the result into the plugin-owned shim directory displayed by the panel
(`%LOCALAPPDATA%\doubao-acp\bin` on Windows or `~/.doubao-acp/bin` on macOS).

## Official runtime says it is invalid

The panel reports extra hard links on the official `doubao` and `update`
programs. The plugin performs this check read-only and will not remove anything.

1. Close the session that uses a hard-link mirror.
2. Identify the mirror or temporary directory that *you* created and remove
   only that mirror; never delete the official runtime directory.
3. Retry the official CLI. If link counts remain above one or the mirror source
   is unknown, use the official installer/update repair path.

No account, Cookie, browser database, official CLI file, or Orca installation
file needs to be modified for this diagnosis.
