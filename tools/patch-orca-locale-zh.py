"""Translate Orca's built-in Chinese effort labels.

Orca ships an English ``optionValue`` block inside its zh locale, which makes
the native model picker read ``Low / Medium / High / Extra high / Max`` even
when the rest of the UI is Chinese. A plugin language pack is only loaded for
marketplace installs, so a local development plugin cannot override that
bundle. This script patches the unpacked renderer locale in place and keeps a
one-time backup next to the file.

On macOS this edits the signed Orca app bundle under /Applications: the change
is reverted by every Orca update (the app bundle is replaced), and future
updates may reject a modified signature. Keep the printed backup path so the
original file can be restored with ``cp``.

Run after every Orca update, then fully quit and reopen Orca:

    python3 tools/patch-orca-locale-zh.py
"""

from __future__ import annotations

import argparse
import json
import shutil
import sys
from pathlib import Path
from typing import Optional

IS_WIN = sys.platform == "win32"


def default_locale_dir() -> Path:
    if IS_WIN:
        return (
            Path.home()
            / "AppData"
            / "Local"
            / "Programs"
            / "orca"
            / "resources"
            / "app.asar.unpacked"
            / "out"
            / "renderer"
            / "assets"
        )
    return Path("/Applications/Orca.app/Contents/Resources/app.asar.unpacked/out/renderer/assets")


def find_locale(locale_dir: Path) -> Path:
    matches = [p for p in locale_dir.glob("zh-*.json") if not p.name.startswith("zh-Hant")]
    if not matches:
        raise SystemExit(f"Orca Chinese locale not found under: {locale_dir}")
    return max(matches, key=lambda p: p.stat().st_mtime)


VALUES = {
    "minimal": "最小",
    "low": "低",
    "medium": "中",
    "high": "高",
    "xhigh": "极高",
    "max": "最高",
    "ultra": "极致",
}
SHORT = {"minimal": "最小", "medium": "中", "xhigh": "极高"}


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Patch Orca's Chinese reasoning-effort labels.")
    parser.add_argument(
        "--locale-dir",
        default="",
        help=f"directory holding zh-*.json (default: {default_locale_dir()})",
    )
    args = parser.parse_args(argv)

    locale_dir = Path(args.locale_dir).expanduser() if args.locale_dir else default_locale_dir()
    locale = find_locale(locale_dir)

    if not IS_WIN:
        print("Warning: this modifies the signed Orca app bundle; an Orca update replaces it.")
        print("If needed, the one-time backup below restores the original file with cp.")

    backup = locale.with_suffix(locale.suffix + ".doubao-backup")
    if not backup.exists():
        shutil.copy2(locale, backup)

    data = json.loads(locale.read_text(encoding="utf-8"))
    composer = data["components"]["native-chat"]["composer"]
    composer["optionValue"].update(VALUES)
    composer.setdefault("optionValueShort", {}).update(SHORT)

    locale.write_text(
        json.dumps(data, ensure_ascii=False, separators=(",", ":")),
        encoding="utf-8",
    )
    print(f"Patched {locale}")
    print(f"Backup  {backup}")
    if not IS_WIN:
        print(f"Restore: cp '{backup}' '{locale}'")
    print("Now fully quit Orca and reopen it.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
