#!/usr/bin/env python3
"""Refresh the Doubao desktop session cookie used by the quota card (macOS).

The Doubao desktop app is Chromium-based: its cookies live in a SQLite database
and are encrypted with a key derived from a Doubao "Safe Storage" Keychain
entry, probed among candidates (PBKDF2-SHA1, 1003 rounds, 16-byte key,
AES-128-CBC, 16-space IV). This
script copies the database to a private temporary folder, decrypts the v10
values with /usr/bin/openssl, and writes one Cookie header line to:

    ~/.doubao-acp/doubao-cookie.txt   (mode 0600)

macOS shows a Keychain prompt the first time; choose "Allow" (or "Always Allow"
for /usr/bin/security). The cookie is a bearer credential: keep the file private
and never commit it.

Usage:
    python3 tools/refresh-doubao-cookie.py [--output PATH] [--cookies PATH]

Exit codes: 0 success, 1 general error, 2 Keychain entry missing/denied or no usable key.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Optional

KEYCHAIN_SERVICES = [
    "Doubao Browser Safe Storage",
    "Doubao Safe Storage",
]
SECURITY = "/usr/bin/security"
OPENSSL = "/usr/bin/openssl"
DEFAULT_COOKIES = Path.home() / "Library" / "Application Support" / "Doubao" / "Default" / "Cookies"
FALLBACK_COOKIES = Path.home() / "Library" / "Application Support" / "Doubao" / "Default" / "Network" / "Cookies"
DEFAULT_OUTPUT = Path.home() / ".doubao-acp" / "doubao-cookie.txt"
SALT = b"saltysalt"
IV = b" " * 16
ROUNDS = 1003


def keychain_password(service: str) -> Optional[bytes]:
    """Read one Chromium safe-storage password; None when missing or denied."""
    try:
        proc = subprocess.run(
            [SECURITY, "find-generic-password", "-s", service, "-w"],
            capture_output=True,
            timeout=60,
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    if proc.returncode != 0 or not proc.stdout.strip():
        return None
    return proc.stdout.rstrip(b"\r\n")


def aes_key(password: bytes) -> bytes:
    return hashlib.pbkdf2_hmac("sha1", password, SALT, ROUNDS, dklen=16)


def is_printable_ascii(data: bytes) -> bool:
    return bool(data) and all(0x20 <= b <= 0x7E for b in data)


def find_working_key(raw_rows: list[tuple[str, str, str, bytes]], version: int) -> bytes:
    """Probe candidate Keychain services; keep the key that decrypts a v10 sample."""
    print("提示：macOS 可能弹出钥匙串授权窗口，请选择“允许”（或对 security 选择“始终允许”）。", file=sys.stderr)
    sample: Optional[tuple[str, bytes]] = None
    for host, _name, _value, encrypted in raw_rows:
        if encrypted and encrypted.startswith(b"v10"):
            sample = (host or "", encrypted)
            break
    tried: list[str] = []
    for service in KEYCHAIN_SERVICES:
        tried.append(service)
        password = keychain_password(service)
        if password is None:
            continue
        key = aes_key(password)
        if sample is None:
            return key
        host, encrypted = sample
        plain = decrypt_v10(encrypted[3:], key)
        if not plain:
            continue
        if version >= 24 and len(plain) >= 32 and plain[:32] == hashlib.sha256(host.encode("utf-8")).digest():
            plain = plain[32:]
        if is_printable_ascii(plain):
            return key
    print(
        "无法解密 Cookie：已尝试钥匙串服务 "
        + "、".join(f"{name!r}" for name in tried)
        + "，均不可用或密钥不正确。",
        file=sys.stderr,
    )
    print("请确认豆包桌面端已登录，且钥匙串中存在 Doubao 相关 Safe Storage 条目。", file=sys.stderr)
    raise SystemExit(2)


def decrypt_v10(ciphertext: bytes, key: bytes) -> bytes:
    """AES-128-CBC decrypt through LibreSSL's openssl; b"" when it fails."""
    try:
        proc = subprocess.run(
            [OPENSSL, "enc", "-d", "-aes-128-cbc", "-K", key.hex(), "-iv", IV.hex()],
            input=ciphertext,
            capture_output=True,
            timeout=30,
        )
    except (OSError, subprocess.TimeoutExpired):
        return b""
    if proc.returncode != 0:
        return b""
    return proc.stdout


def meta_version(con: sqlite3.Connection) -> int:
    try:
        row = con.execute("select value from meta where key = 'version'").fetchone()
    except sqlite3.DatabaseError:
        return 0
    try:
        return int(row[0]) if row else 0
    except (TypeError, ValueError):
        return 0


def host_priority(host: str) -> int:
    host = (host or "").lower().lstrip(".")
    if host == "www.doubao.com":
        return 3
    if host == "doubao.com":
        return 2
    if host.endswith("doubao.com"):
        return 1
    return 0


def cookie_value(host: str, value: str, encrypted: bytes, key: bytes, version: int) -> Optional[str]:
    """Plain value wins; v10 values are decrypted. None means "skip this row"."""
    if value:
        return value
    if not encrypted or not encrypted.startswith(b"v10"):
        return None
    plain = decrypt_v10(encrypted[3:], key)
    if not plain:
        return None
    if version >= 24 and len(plain) >= 32:
        if plain[:32] == hashlib.sha256(host.encode("utf-8")).digest():
            plain = plain[32:]
    try:
        return plain.decode("utf-8")
    except UnicodeDecodeError:
        return None


def valid_header_value(value: str) -> bool:
    return not any(ch in value for ch in "\r\n\0")


def resolve_cookies(argument: str) -> Path:
    if argument:
        path = Path(argument).expanduser()
        if not path.exists():
            raise SystemExit(f"Cookie database not found: {path}")
        return path
    if DEFAULT_COOKIES.exists():
        return DEFAULT_COOKIES
    if FALLBACK_COOKIES.exists():
        return FALLBACK_COOKIES
    raise SystemExit(f"Doubao cookie database not found under: {DEFAULT_COOKIES.parent}")


def load_raw_rows(cookie_db: Path, workdir: Path) -> tuple[int, list[tuple[str, str, str, bytes]]]:
    """Copy the db (+ wal/shm) into the private workdir and return its raw rows read-only."""
    copied = workdir / "Cookies"
    shutil.copy2(cookie_db, copied)
    for suffix in ("-wal", "-shm"):
        side = Path(str(cookie_db) + suffix)
        if side.exists():
            shutil.copy2(side, Path(str(copied) + suffix))
    con = sqlite3.connect(f"{copied.as_uri()}?mode=ro", uri=True)
    try:
        version = meta_version(con)
        rows = con.execute(
            "select host_key, name, value, encrypted_value from cookies "
            "where host_key like '%doubao%' order by host_key, name"
        ).fetchall()
    finally:
        con.close()
    return version, rows


def decrypt_rows(version: int, raw_rows: list[tuple[str, str, str, bytes]], key: bytes) -> list[tuple[str, str, str]]:
    """Decrypt raw cookie rows with key; skip values that won't make a valid header."""
    results: list[tuple[str, str, str]] = []
    for host, name, value, encrypted in raw_rows:
        name = name or ""
        if not name:
            continue
        plain = cookie_value(host or "", value or "", encrypted or b"", key, version)
        if plain is None or not valid_header_value(plain):
            continue
        results.append((host or "", name, plain))
    return results


def write_private(path: Path, text: str) -> None:
    parent = path.parent
    parent_existed = parent.exists()
    parent.mkdir(parents=True, exist_ok=True)
    # Only tighten a directory this run created (or our own default folder):
    # chmod on a user-supplied parent such as /tmp fails or changes its mode.
    if not parent_existed or parent.resolve() == DEFAULT_OUTPUT.parent.resolve():
        os.chmod(parent, 0o700)
    tmp = path.with_name(f"{path.name}.tmp-{os.getpid()}")
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="") as handle:
            handle.write(text)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(tmp, path)
    except Exception:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Refresh the Doubao desktop cookie (macOS).")
    parser.add_argument("--output", default=str(DEFAULT_OUTPUT), help=f"cookie header file (default: {DEFAULT_OUTPUT})")
    parser.add_argument("--cookies", default="", help="Chromium Cookies database (default: auto-detect)")
    args = parser.parse_args(argv)

    cookie_db = resolve_cookies(args.cookies)

    workdir = Path(tempfile.mkdtemp(prefix="doubao-cookie-"))
    try:
        os.chmod(workdir, 0o700)
        version, raw_rows = load_raw_rows(cookie_db, workdir)
        key = find_working_key(raw_rows, version)
        rows = decrypt_rows(version, raw_rows, key)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    best: dict[str, tuple[int, str]] = {}
    for host, name, value in rows:
        score = host_priority(host)
        previous = best.get(name)
        if previous is None or score > previous[0]:
            best[name] = (score, value)
    pairs = [f"{name}={value}" for name, (_, value) in sorted(best.items())]
    if not pairs:
        print("No Doubao cookies could be decrypted.", file=sys.stderr)
        return 1

    header = "; ".join(pairs)
    output = Path(args.output).expanduser()
    write_private(output, header)
    print(f"Wrote {output} ({len(pairs)} cookies, {len(header)} chars).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
