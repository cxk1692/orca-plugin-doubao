#!/usr/bin/env python3
from __future__ import annotations

import json
import os
import queue
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def compiler() -> str:
    candidates = ["gcc"] if sys.platform == "win32" else ["xcrun", "clang", "cc"]
    for name in candidates:
        if shutil.which(name):
            return name
    raise unittest.SkipTest("no supported C compiler found")


class ShimProcess:
    def __init__(self, shim: Path, fake: Path, root: Path, **extra: str):
        self.launch_log = root / "launch.log"
        env = os.environ.copy()
        env.update(
            {
                "DOUBAO_ACP_CLI_EXE": str(fake),
                "FAKE_DOUBAO_LAUNCH_LOG": str(self.launch_log),
                "DOUBAO_ACP_WARN_MS": "5000",
                "DOUBAO_ACP_REQUEST_MS": "5000",
            }
        )
        env.update(extra)
        self.process = subprocess.Popen(
            [str(shim), "acp"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
            bufsize=1,
        )
        self.lines: queue.Queue[str] = queue.Queue()
        assert self.process.stdout is not None
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self) -> None:
        assert self.process.stdout is not None
        for line in self.process.stdout:
            self.lines.put(line)

    def request(self, payload: dict, timeout: float = 10.0) -> dict:
        assert self.process.stdin is not None
        self.process.stdin.write(json.dumps(payload, separators=(",", ":")) + "\n")
        self.process.stdin.flush()
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                line = self.lines.get(timeout=max(0.05, deadline - time.monotonic()))
            except queue.Empty:
                break
            message = json.loads(line)
            if message.get("id") == payload.get("id"):
                return message
        stderr = ""
        if self.process.poll() is not None and self.process.stderr is not None:
            stderr = self.process.stderr.read()
        raise AssertionError(f"timed out waiting for id={payload.get('id')}; rc={self.process.poll()} stderr={stderr}")

    def launches(self) -> list[list[str]]:
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline and not self.launch_log.exists():
            time.sleep(0.05)
        return [line.split("|") for line in self.launch_log.read_text(encoding="utf-8").splitlines()]

    def close(self) -> None:
        if self.process.stdin is not None and not self.process.stdin.closed:
            self.process.stdin.close()
        try:
            self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.terminate()
            self.process.wait(timeout=5)
        if self.process.stdout is not None:
            self.process.stdout.close()
        if self.process.stderr is not None:
            self.process.stderr.close()


class ShimStartupTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.temp = tempfile.TemporaryDirectory(prefix="doubao-shim-test-")
        cls.root = Path(cls.temp.name)
        cc = compiler()
        suffix = ".exe" if sys.platform == "win32" else ""
        cls.shim = cls.root / f"doubao-acp-shim{suffix}"
        cls.fake = cls.root / f"fake-doubao{suffix}"
        if sys.platform == "win32":
            subprocess.run([cc, "-O2", "-Wall", "-Wextra", "-Werror", "-o", str(cls.shim), str(ROOT / "shim/shim.c"), "-lntdll"], check=True)
            subprocess.run([cc, "-O2", "-Wall", "-Wextra", "-Werror", "-o", str(cls.fake), str(ROOT / "tests/fake_doubao.c")], check=True)
        else:
            prefix = [cc, "clang"] if cc == "xcrun" else [cc]
            subprocess.run([*prefix, "-O2", "-pthread", "-Wall", "-Wextra", "-Werror", "-o", str(cls.shim), str(ROOT / "shim/shim.c")], check=True)
            subprocess.run([*prefix, "-O2", "-Wall", "-Wextra", "-Werror", "-o", str(cls.fake), str(ROOT / "tests/fake_doubao.c")], check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.temp.cleanup()

    def make(self, **env: str) -> ShimProcess:
        case = self.root / self.id().rsplit(".", 1)[-1]
        case.mkdir(exist_ok=True)
        suffix = self.shim.suffix
        shim = case / f"doubao-acp-shim{suffix}"
        shutil.copy2(self.shim, shim)
        return ShimProcess(shim, self.fake, case, **env)

    @staticmethod
    def initialize(proc: ShimProcess) -> dict:
        return proc.request({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})

    def test_normal_start_uses_cli_default_and_serves_a_prompt(self) -> None:
        proc = self.make()
        try:
            self.assertIn("result", self.initialize(proc))
            session = proc.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}})
            self.assertEqual(session["result"]["sessionId"], "fake-session")
            prompt = proc.request({"jsonrpc": "2.0", "id": 3, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertEqual(prompt["result"]["stopReason"], "end_turn")
            self.assertNotIn("--model", proc.launches()[0])
        finally:
            proc.close()

    def test_explicit_valid_model_is_preserved(self) -> None:
        proc = self.make(DOUBAO_ACP_MODEL="5101")
        try:
            self.assertIn("result", self.initialize(proc))
            launch = proc.launches()[0]
            self.assertEqual(launch[launch.index("--model") + 1], "5101")
        finally:
            proc.close()

    def test_rejected_explicit_model_retries_once_without_model(self) -> None:
        proc = self.make(DOUBAO_ACP_MODEL="retired-model", FAKE_DOUBAO_REJECT_MODEL="retired-model")
        try:
            self.assertIn("result", self.initialize(proc))
            launches = proc.launches()
            self.assertGreaterEqual(len(launches), 2)
            self.assertIn("--model", launches[0])
            self.assertNotIn("--model", launches[1])
            log = (Path(proc.process.args[0]).parent / "logs/shim.log").read_text(encoding="utf-8")
            self.assertIn("retrying once without --model", log)
        finally:
            proc.close()

    def test_account_generation_change_isolates_old_session(self) -> None:
        proc = self.make()
        try:
            self.assertIn("result", self.initialize(proc))
            marker = Path(proc.process.args[0]).parent / "doubao-acp-account-generation.txt"
            marker.write_text("new-account-generation\n", encoding="utf-8")
            proc.process.wait(timeout=5)
            log = (Path(proc.process.args[0]).parent / "logs/shim.log").read_text(encoding="utf-8")
            self.assertIn("account generation changed; isolating old session", log)
        finally:
            proc.close()

    def test_official_qr_login_flow_isolated_with_fake_cli(self) -> None:
        subprocess.run(
            ["node", "--experimental-strip-types", str(ROOT / "tests/test_login_flow.mjs"), str(self.fake)],
            cwd=ROOT,
            check=True,
            env={**os.environ, "NODE_NO_WARNINGS": "1"},
        )

    def test_usage_account_binding_and_concurrent_switch(self) -> None:
        subprocess.run(
            ["node", "--experimental-strip-types", str(ROOT / "tests/test_usage_state.mjs"), str(self.fake)],
            cwd=ROOT,
            check=True,
            env={**os.environ, "NODE_NO_WARNINGS": "1"},
        )

    def test_multi_account_fast_switch_uses_isolated_profiles(self) -> None:
        subprocess.run(
            ["node", "--experimental-strip-types", str(ROOT / "tests/test_account_profiles.mjs"), str(self.fake)],
            cwd=ROOT,
            check=True,
            env={**os.environ, "NODE_NO_WARNINGS": "1"},
        )

    def test_active_account_marker_overrides_child_localappdata(self) -> None:
        if sys.platform != "win32":
            self.skipTest("isolated LOCALAPPDATA profiles are Windows-only")
        case = self.root / self.id().rsplit(".", 1)[-1]
        case.mkdir(exist_ok=True)
        shim = case / f"doubao-acp-shim{self.shim.suffix}"
        shutil.copy2(self.shim, shim)
        profile_root = case / "isolated-profile-root"
        profile_root.mkdir()
        (case / "doubao-acp-active-account.txt").write_text(str(profile_root) + "\n", encoding="utf-8")
        proc = ShimProcess(shim, self.fake, case, FAKE_DOUBAO_LOG_ENV="1")
        try:
            self.assertIn("result", self.initialize(proc))
            launch = proc.launches()[0]
            self.assertIn(f"env:LOCALAPPDATA={profile_root}", launch)
        finally:
            proc.close()


if __name__ == "__main__":
    unittest.main()
