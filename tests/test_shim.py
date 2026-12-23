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
    def __init__(self, shim: Path, fake: Path, root: Path, extra_args: list[str] | None = None, **extra: str):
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
            [str(shim), "acp", *(extra_args or [])],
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

    def make(self, extra_args: list[str] | None = None, subdir: str = "", **env: str) -> ShimProcess:
        name = self.id().rsplit(".", 1)[-1] + (f"-{subdir}" if subdir else "")
        case = self.root / name
        case.mkdir(exist_ok=True)
        suffix = self.shim.suffix
        shim = case / f"doubao-acp-shim{suffix}"
        shutil.copy2(self.shim, shim)
        return ShimProcess(shim, self.fake, case, extra_args=extra_args, **env)

    def make_shared(
        self,
        name: str,
        subdir: str,
        extra_args: list[str] | None = None,
        **env: str,
    ) -> ShimProcess:
        """Launch a shim process from one shared exe directory (so effort.txt is shared,
        matching production's bin/doubao-acp-shim.exe layout across sessions/workers)."""
        shim = self.shared_shim(name)
        launch_dir = shim.parent / f"run-{subdir}"
        launch_dir.mkdir(exist_ok=True)
        return ShimProcess(shim, self.fake, launch_dir, extra_args=extra_args, **env)

    def shared_shim(self, name: str) -> Path:
        shared = self.root / name
        shared.mkdir(exist_ok=True)
        suffix = self.shim.suffix
        shim = shared / f"doubao-acp-shim{suffix}"
        if not shim.exists():
            shutil.copy2(self.shim, shim)
        return shim

    def make_with_models(
        self,
        selected: str = "b-auto",
        extra_args: list[str] | None = None,
        models: list[dict] | None = None,
        last_model: str | None = None,
        **env: str,
    ) -> ShimProcess:
        case = self.root / self.id().rsplit(".", 1)[-1]
        case.mkdir(exist_ok=True)
        suffix = self.shim.suffix
        shim = case / f"doubao-acp-shim{suffix}"
        shutil.copy2(self.shim, shim)
        if models is None:
            models = [
                {"id": "b-auto", "name": "Auto", "isDefault": True},
                {"id": "b-deepseek", "name": "DeepSeek V4.1 Flash", "isDefault": False},
            ]
        selected_name = next(item["name"] for item in models if item["id"] == selected)
        (case / "doubao-acp-account-models.json").write_text(
            json.dumps(
                {
                    "schemaVersion": 1,
                    "userId": "84",
                    "fingerprint": "b" * 64,
                    "selectedModelId": selected,
                    "selectedModelName": selected_name,
                    "models": models,
                    "acpModels": {
                        "currentModelId": selected,
                        "availableModels": [{"modelId": item["id"], "name": item["name"]} for item in models],
                    },
                },
                separators=(",", ":"),
            )
            + "\n",
            encoding="utf-8",
        )
        if last_model is not None:
            (case / "doubao-acp-last-model.txt").write_text(last_model + "\n", encoding="utf-8")
        return ShimProcess(shim, self.fake, case, extra_args=extra_args, **env)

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

    def test_account_snapshot_lists_models_without_pinning_or_rejecting_stale_id(self) -> None:
        stdin_log = self.root / self.id().rsplit(".", 1)[-1] / "stdin.log"
        proc = self.make_with_models(
            selected="b-deepseek",
            FAKE_ACP_CURRENT_MODEL="b-auto",
            FAKE_DOUBAO_STDIN_LOG=str(stdin_log),
        )
        try:
            self.assertIn("result", self.initialize(proc))
            launch = proc.launches()[0]
            # Snapshot default b-deepseek differs from CLI current model b-auto:
            # shim must not pin the snapshot default via --model.
            self.assertNotIn("--model", launch)
            session = proc.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}})
            self.assertEqual(session["result"]["models"]["currentModelId"], "b-auto")
            self.assertEqual(
                [item["modelId"] for item in session["result"]["models"]["availableModels"]],
                ["b-auto", "b-deepseek"],
            )
            # Stale account A model ID must be remapped to a current-account model,
            # NOT rejected with -32602.
            stale = proc.request(
                {"jsonrpc": "2.0", "id": 3, "method": "session/set_model", "params": {"sessionId": "fake-session", "modelId": "a-deepseek"}}
            )
            self.assertIn("result", stale)
            self.assertNotIn("error", stale)

            valid = proc.request(
                {"jsonrpc": "2.0", "id": 4, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "model", "value": "b-auto"}}
            )
            self.assertIn("result", valid)
            self.assertEqual(valid["result"]["configOptions"][0]["currentValue"], "b-auto")

            case_dir = Path(proc.process.args[0]).parent
            preference = case_dir / "doubao-acp-last-model.txt"
            deadline = time.monotonic() + 2
            while time.monotonic() < deadline:
                if preference.exists() and preference.read_text(encoding="utf-8").strip() == "b-auto\tAuto":
                    snapshot_file = case_dir / "doubao-acp-account-models.json"
                    if snapshot_file.exists() and json.loads(snapshot_file.read_text(encoding="utf-8")).get("selectedModelId") == "b-auto":
                        break
                time.sleep(0.02)
            self.assertEqual(preference.read_text(encoding="utf-8").strip(), "b-auto\tAuto")
            snap = json.loads((case_dir / "doubao-acp-account-models.json").read_text(encoding="utf-8"))
            self.assertEqual(snap["selectedModelId"], "b-auto")
            self.assertEqual(snap["acpModels"]["currentModelId"], "b-auto")
            self.assertEqual(snap["fingerprint"], "b" * 64)
            self.assertIn('"modelId":"b-auto"', stdin_log.read_text(encoding="utf-8"))
            version = subprocess.run([str(proc.process.args[0]), "--version"], text=True, encoding="utf-8", capture_output=True, check=True)
            self.assertIn("2.5.1+doubao.bbbbbbbbbbbb", version.stdout)
        finally:
            proc.close()

    def test_remembers_last_user_model_across_restart_and_syncs_before_prompt(self) -> None:
        case = self.root / (self.id().rsplit(".", 1)[-1] + "-seed")
        case.mkdir(exist_ok=True)
        shim = case / f"doubao-acp-shim{self.shim.suffix}"
        shutil.copy2(self.shim, shim)
        models = [
            {"id": "b-auto", "name": "Auto", "isDefault": True},
            {"id": "b-deepseek", "name": "DeepSeek V4.1 Flash", "isDefault": False},
        ]
        (case / "doubao-acp-account-models.json").write_text(
            json.dumps(
                {
                    "schemaVersion": 1,
                    "userId": "84",
                    "fingerprint": "c" * 64,
                    "selectedModelId": "b-deepseek",
                    "selectedModelName": "DeepSeek V4.1 Flash",
                    "models": models,
                    "acpModels": {
                        "currentModelId": "b-deepseek",
                        "availableModels": [{"modelId": m["id"], "name": m["name"]} for m in models],
                    },
                },
                separators=(",", ":"),
            ) + "\n",
            encoding="utf-8",
        )
        (case / "doubao-acp-last-model.txt").write_text("b-auto\tAuto\n", encoding="utf-8")
        stdin_log = case / "stdin.log"
        proc = ShimProcess(
            shim,
            self.fake,
            case,
            FAKE_ACP_CURRENT_MODEL="b-deepseek",
            FAKE_DOUBAO_STDIN_LOG=str(stdin_log),
        )
        try:
            self.assertIn("result", self.initialize(proc))
            self.assertNotIn("--model", proc.launches()[0])
            session = proc.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}})
            self.assertIn("result", session)
            prompt1 = proc.request({"jsonrpc": "2.0", "id": 3, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertEqual(prompt1["result"]["stopReason"], "end_turn")
            prompt2 = proc.request({"jsonrpc": "2.0", "id": 4, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertEqual(prompt2["result"]["stopReason"], "end_turn")

            lines = stdin_log.read_text(encoding="utf-8").splitlines()
            sync_indices = [i for i, line in enumerate(lines) if '"method":"session/set_config_option"' in line and '"configId":"model"' in line]
            prompt_indices = [i for i, line in enumerate(lines) if '"method":"session/prompt"' in line]
            self.assertEqual(len(prompt_indices), 2)
            self.assertTrue(sync_indices, f"expected a synthetic model sync before prompt; stdin={lines}")
            self.assertLess(sync_indices[0], prompt_indices[0], "model sync must happen before the first prompt")
            # Once the session already uses the remembered model, later prompts
            # must not re-send a model switch on every turn.
            self.assertEqual(len(sync_indices), 1, f"unexpected repeated model switches: {lines}")
        finally:
            proc.close()

    def test_invalid_manual_model_ignored_with_account_models(self) -> None:
        proc = self.make_with_models(selected="b-deepseek", DOUBAO_ACP_MODEL="a-retired")
        try:
            self.assertIn("result", self.initialize(proc))
            launch = proc.launches()[0]
            # Stale explicit override must not be passed to `acp serve --model`.
            self.assertNotIn("--model", launch)
            log = (Path(proc.process.args[0]).parent / "logs/shim.log").read_text(encoding="utf-8")
            self.assertIn("is unavailable for this account", log)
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

    def test_stale_last_model_falls_back_to_account_selected_model(self) -> None:
        # Regression for 11:37 worker: account A's remembered model ID is stale on
        # account B; must fall back to account B's selected model, NOT CLI default 5101.
        models = [
            {"id": "b-auto", "name": "Auto", "isDefault": False},
            {"id": "5101", "name": "DeepSeek V4.1 Flash", "isDefault": False},
            {"id": "12295726850", "name": "Kimi K3.2 Flash", "isDefault": True},
        ]
        prompt_state = self.root / "stale-prompt.jsonl"
        proc = self.make_with_models(
            selected="12295726850",
            models=models,
            last_model="a-retired-k3\tUnavailable Old Name",
            FAKE_ACP_CURRENT_MODEL="5101",
            FAKE_PROMPT_STATE_FILE=str(prompt_state),
            FAKE_DOUBAO_STDIN_LOG=str(self.root / "stale-stdin.log"),
        )
        # Redirect launch log into isolated case dir via make pattern: launches() reads case launch.log
        try:
            self.assertIn("result", self.initialize(proc))
            session = proc.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}})
            self.assertIn("result", session)
            prompt = proc.request({"jsonrpc": "2.0", "id": 3, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertEqual(prompt["result"]["stopReason"], "end_turn")
            states = [json.loads(line) for line in prompt_state.read_text(encoding="utf-8").splitlines()]
            self.assertEqual(states[-1]["model"], "12295726850", f"expected Kimi K3.2 Flash on account B, got {states}")
        finally:
            proc.close()

    def test_model_display_name_and_fragment_resolve_to_account_ids(self) -> None:
        models = [
            {"id": "b-auto", "name": "Auto", "isDefault": True},
            {"id": "5101", "name": "DeepSeek V4.1 Flash", "isDefault": False},
            {"id": "12295726850", "name": "Kimi K3.2 Flash", "isDefault": False},
        ]
        prompt_state = self.root / "frag-prompt.jsonl"
        proc = self.make_with_models(
            selected="b-auto",
            models=models,
            FAKE_ACP_CURRENT_MODEL="b-auto",
            FAKE_PROMPT_STATE_FILE=str(prompt_state),
        )
        try:
            self.assertIn("result", self.initialize(proc))
            self.assertIn("result", proc.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}}))
            # Fragment "k3.2 flash" uniquely matches Kimi K3.2 Flash -> ID 12295726850.
            r1 = proc.request(
                {"jsonrpc": "2.0", "id": 3, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "model", "value": "k3.2 flash"}}
            )
            self.assertIn("result", r1)
            model_opt = next(o for o in r1["result"]["configOptions"] if o["id"] == "model")
            self.assertEqual(model_opt["currentValue"], "12295726850")
            # Case-insensitive exact display name also resolves.
            r2 = proc.request(
                {"jsonrpc": "2.0", "id": 4, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "model", "value": "deepseek v4.1 flash"}}
            )
            model_opt2 = next(o for o in r2["result"]["configOptions"] if o["id"] == "model")
            self.assertEqual(model_opt2["currentValue"], "5101")
            # Switch back to Kimi and prompt: model stays 12295726850 at prompt time.
            proc.request(
                {"jsonrpc": "2.0", "id": 5, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "model", "value": "Kimi K3.2 Flash"}}
            )
            proc.request({"jsonrpc": "2.0", "id": 6, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            states = [json.loads(line) for line in prompt_state.read_text(encoding="utf-8").splitlines()]
            self.assertEqual(states[-1]["model"], "12295726850")
        finally:
            proc.close()

    def test_allow_all_and_mode_permission_options_echo_and_sync(self) -> None:
        stdin_log = self.root / "mode-stdin.log"
        proc = self.make(FAKE_DOUBAO_STDIN_LOG=str(stdin_log))
        try:
            self.assertIn("result", self.initialize(proc))
            session = proc.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}})
            ids = [o["id"] for o in session["result"]["configOptions"]]
            self.assertEqual(ids[0], "model")
            self.assertIn("mode", ids)
            self.assertIn("allow_all", ids)
            self.assertEqual(len(ids), len(set(ids)), f"duplicate config option ids: {ids}")
            perm_opt = next(o for o in session["result"]["configOptions"] if o["id"] == "allow_all")
            self.assertEqual(perm_opt.get("category"), "permissions")

            # Copilot-style permission values: on / off.
            r_on = proc.request(
                {"jsonrpc": "2.0", "id": 3, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "allow_all", "value": "on"}}
            )
            self.assertIn("result", r_on)
            on_opts = r_on["result"]["configOptions"]
            self.assertEqual(next(o for o in on_opts if o["id"] == "allow_all")["currentValue"], "on")

            r_off = proc.request(
                {"jsonrpc": "2.0", "id": 4, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "allow_all", "value": "off"}}
            )
            off_opts = r_off["result"]["configOptions"]
            self.assertEqual(next(o for o in off_opts if o["id"] == "allow_all")["currentValue"], "off")

            # Kimi-style mode values: auto (full-access) and default.
            r_mode = proc.request(
                {"jsonrpc": "2.0", "id": 5, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "mode", "value": "auto"}}
            )
            self.assertEqual(next(o for o in r_mode["result"]["configOptions"] if o["id"] == "mode")["currentValue"], "auto")
            self.assertEqual(next(o for o in r_mode["result"]["configOptions"] if o["id"] == "allow_all")["currentValue"], "off")

            sent = [json.loads(line) for line in stdin_log.read_text(encoding="utf-8").splitlines()]
            set_modes = [x["params"]["modeId"] for x in sent if x.get("method") == "session/set_mode"]
            self.assertIn("bypass_permissions", set_modes)  # for on / auto
            self.assertIn("default", set_modes)  # for off
        finally:
            proc.close()

    def test_orca_numeric_request_ids_97_and_99_are_not_swallowed(self) -> None:
        proc = self.make()
        try:
            self.assertIn("result", self.initialize(proc))
            session = proc.request({"jsonrpc": "2.0", "id": 97, "method": "session/new", "params": {"cwd": str(self.root)}}, timeout=5)
            self.assertEqual(session.get("id"), 97)
            self.assertEqual(session["result"]["sessionId"], "fake-session")
            prompt = proc.request({"jsonrpc": "2.0", "id": 99, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}}, timeout=5)
            self.assertEqual(prompt.get("id"), 99)
            self.assertEqual(prompt["result"]["stopReason"], "end_turn")
        finally:
            proc.close()

    def test_effort_session_target_isolation_and_backfill_when_cli_returns_empty(self) -> None:
        # Two workers on separate directories (separate shims) must not share effort.
        state_a = self.root / "eff-a.jsonl"
        state_b = self.root / "eff-b.jsonl"
        proc_a = self.make(FAKE_EFFORT_EMPTY_RESULT="1", FAKE_PROMPT_STATE_FILE=str(state_a))
        try:
            self.assertIn("result", self.initialize(proc_a))
            self.assertIn("result", proc_a.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}}))
            eff = proc_a.request(
                {"jsonrpc": "2.0", "id": 3, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "effort", "value": "high"}}
            )
            self.assertIn("result", eff)
            self.assertIn("configOptions", eff["result"])
            eff_opt = next(o for o in eff["result"]["configOptions"] if o["id"] == "effort")
            self.assertEqual(eff_opt["currentValue"], "high")
            proc_a.request({"jsonrpc": "2.0", "id": 4, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertEqual(json.loads(state_a.read_text(encoding="utf-8").splitlines()[-1])["effort"], "high")

            # Simulate panel effort selector writing effort.txt directly: file wins next turn.
            eff_file = Path(proc_a.process.args[0]).parent / "doubao-acp-effort.txt"
            eff_file.write_text("max\n", encoding="utf-8")
            proc_a.request({"jsonrpc": "2.0", "id": 5, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertEqual(json.loads(state_a.read_text(encoding="utf-8").splitlines()[-1])["effort"], "max")

            proc_b = self.make(subdir="b", FAKE_DEFAULT_EFFORT="low", FAKE_PROMPT_STATE_FILE=str(state_b))
            try:
                self.assertIn("result", self.initialize(proc_b))
                self.assertIn("result", proc_b.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}}))
                proc_b.request({"jsonrpc": "2.0", "id": 3, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
                # B never chose an explicit effort, so no effort switch is forced onto B.
                self.assertEqual(json.loads(state_b.read_text(encoding="utf-8").splitlines()[-1])["effort"], "low")
            finally:
                proc_b.close()
        finally:
            proc_a.close()

    def test_model_reply_without_config_options_is_backfilled(self) -> None:
        proc = self.make(FAKE_MODEL_EMPTY_RESULT="1")
        try:
            self.assertIn("result", self.initialize(proc))
            self.assertIn("result", proc.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}}))
            r = proc.request(
                {"jsonrpc": "2.0", "id": 3, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "model", "value": "model-1"}}
            )
            self.assertIn("result", r)
            self.assertIn("configOptions", r["result"])
            self.assertEqual(r["result"]["configOptions"][0]["currentValue"], "model-1")
        finally:
            proc.close()

    def test_argv_model_and_effort_flags_select_model_by_name_and_effort(self) -> None:
        models = [
            {"id": "b-auto", "name": "Auto", "isDefault": True},
            {"id": "12295726850", "name": "Kimi K3.2 Flash", "isDefault": False},
        ]
        prompt_state = self.root / "argv-prompt.jsonl"
        proc = self.make_with_models(
            selected="b-auto",
            models=models,
            extra_args=["--model", "Kimi K3.2 Flash", "--effort", "max"],
            FAKE_ACP_CURRENT_MODEL="b-auto",
            FAKE_PROMPT_STATE_FILE=str(prompt_state),
        )
        try:
            self.assertIn("result", self.initialize(proc))
            self.assertIn("result", proc.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}}))
            self.assertIn("result", proc.request({"jsonrpc": "2.0", "id": 3, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}}))
            state = json.loads(prompt_state.read_text(encoding="utf-8").splitlines()[-1])
            self.assertEqual(state["model"], "12295726850")
            self.assertEqual(state["effort"], "max")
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

    def test_account_model_refresh_follows_switch(self) -> None:
        subprocess.run(
            ["node", "--experimental-strip-types", str(ROOT / "tests/test_model_refresh.mjs"), str(self.fake)],
            cwd=ROOT,
            check=True,
            env={**os.environ, "NODE_NO_WARNINGS": "1"},
        )

    def test_bridge_target_model_without_copilot_slot(self) -> None:
        subprocess.run(
            ["node", "--experimental-strip-types", str(ROOT / "tests/test_bridge_model_target.mjs")],
            cwd=ROOT,
            check=True,
            env={**os.environ, "NODE_NO_WARNINGS": "1"},
        )

    def test_last_model_never_pins_without_catalog_snapshot(self) -> None:
        # Cross-account regression: last-model.txt holds account A's raw ID,
        # account-models.json is absent (cleared after switch). The shim must
        # NOT inject A's model ID via session/set_config_option.
        case = self.root / (self.id().rsplit(".", 1)[-1] + "-nocat")
        case.mkdir(exist_ok=True)
        stdin_log = case / "stdin.log"
        (case / "doubao-acp-last-model.txt").write_text("a-retired-42\tDeepSeek V4.1 Flash\n", encoding="utf-8")
        proc = self.make(
            subdir="nocat",
            FAKE_ACP_CURRENT_MODEL="model-1",
            FAKE_DOUBAO_STDIN_LOG=str(stdin_log),
        )
        try:
            self.assertIn("result", self.initialize(proc))
            session = proc.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(case)}})
            self.assertIn("result", session)
            self.assertEqual(session["result"]["models"]["currentModelId"], "model-1")
            prompt = proc.request({"jsonrpc": "2.0", "id": 3, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertIn("result", prompt)
            time.sleep(0.2)
        finally:
            proc.close()
        lines = stdin_log.read_text(encoding="utf-8", errors="replace").splitlines() if stdin_log.exists() else []
        model_sets = [l for l in lines if '"method":"session/set_config_option"' in l and '"configId":"model"' in l]
        self.assertEqual(model_sets, [], f"no catalog snapshot must not pin last-model ID, got {model_sets}")

    def test_rejected_synthetic_model_sync_not_retried(self) -> None:
        # When CLI rejects our prompt-time model sync (-32602), release the pin
        # instead of retrying a doomed set_config_option on every prompt.
        stdin_log = self.root / (self.id().rsplit(".", 1)[-1]) / "stdin.log"
        proc = self.make_with_models(
            selected="b-auto",
            last_model="b-deepseek\tDeepSeek V4.1 Flash",
            FAKE_DOUBAO_REJECT_MODEL="b-deepseek",
            FAKE_DOUBAO_STDIN_LOG=str(stdin_log),
        )
        try:
            self.assertIn("result", self.initialize(proc))
            session = proc.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}})
            self.assertIn("result", session)
            p1 = proc.request({"jsonrpc": "2.0", "id": 3, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertIn("result", p1)
            p2 = proc.request({"jsonrpc": "2.0", "id": 4, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertIn("result", p2)
            time.sleep(0.3)
        finally:
            proc.close()
        lines = stdin_log.read_text(encoding="utf-8", errors="replace").splitlines()
        model_sets = [l for l in lines if '"method":"session/set_config_option"' in l and '"configId":"model"' in l and '"b-deepseek"' in l]
        self.assertEqual(len(model_sets), 1, f"rejected model sync must not be retried on later prompts: {model_sets}")

    def test_stale_effort_from_earlier_session_does_not_override_new_session_default(self) -> None:
        # Reproduce worker-start with target effort equal to CLI session/new default:
        # Orca sends model selection only (no native effort call because session/new
        # already reports max). Leftover effort.txt=low from an earlier chat sharing
        # the same shim binary directory must NOT downgrade this session to low.
        tag = self.id().rsplit(".", 1)[-1]
        shared_name = f"{tag}-shared"
        shim = self.shared_shim(shared_name)
        eff_file = shim.parent / "doubao-acp-effort.txt"

        state_a = shim.parent / "a-prompts.jsonl"
        stdin_a = shim.parent / "a-stdin.jsonl"
        state_b = shim.parent / "b-prompts.jsonl"
        stdin_b = shim.parent / "b-stdin.jsonl"

        proc_a = self.make_shared(
            shared_name,
            "a",
            FAKE_DEFAULT_EFFORT="max",
            FAKE_PROMPT_STATE_FILE=str(state_a),
            FAKE_DOUBAO_STDIN_LOG=str(stdin_a),
        )
        proc_b = None
        try:
            self.assertIn("result", self.initialize(proc_a))
            self.assertIn("result", proc_a.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}}))
            proc_a.request(
                {"jsonrpc": "2.0", "id": 3, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "effort", "value": "low"}}
            )
            proc_a.request({"jsonrpc": "2.0", "id": 4, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertEqual(json.loads(state_a.read_text(encoding="utf-8").splitlines()[-1])["effort"], "low")
            self.assertEqual(eff_file.read_text(encoding="utf-8").strip(), "low")

            # New session from a fresh shim process sharing effort.txt, started AFTER low was written.
            proc_b = self.make_shared(
                shared_name,
                "b",
                FAKE_DEFAULT_EFFORT="max",
                FAKE_PROMPT_STATE_FILE=str(state_b),
                FAKE_DOUBAO_STDIN_LOG=str(stdin_b),
            )
            self.assertIn("result", self.initialize(proc_b))
            self.assertIn("result", proc_b.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}}))
            # Orca sets the model, and skips native effort because session/new currentValue is already max.
            proc_b.request(
                {"jsonrpc": "2.0", "id": 3, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "model", "value": "model-1"}}
            )
            proc_b.request({"jsonrpc": "2.0", "id": 4, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            state_b_last = json.loads(state_b.read_text(encoding="utf-8").splitlines()[-1])
            self.assertEqual(state_b_last["effort"], "max")

            sent_b = [json.loads(line) for line in stdin_b.read_text(encoding="utf-8").splitlines()]
            effort_calls_b = [x for x in sent_b if x.get("method") == "session/set_config_option" and x.get("params", {}).get("configId") == "effort"]
            self.assertEqual(effort_calls_b, [], f"shim must not override session B effort: {effort_calls_b}")

            # Session A still keeps its own chosen effort on subsequent turns.
            proc_a.request({"jsonrpc": "2.0", "id": 5, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertEqual(json.loads(state_a.read_text(encoding="utf-8").splitlines()[-1])["effort"], "low")
        finally:
            if proc_b is not None:
                proc_b.close()
            proc_a.close()

    def test_prestart_effort_baseline_live_panel_edit_and_no_flapping(self) -> None:
        tag = self.id().rsplit(".", 1)[-1]
        shared_name = f"{tag}-shared"
        shim = self.shared_shim(shared_name)
        eff_file = shim.parent / "doubao-acp-effort.txt"
        eff_file.write_text("low\n", encoding="utf-8")

        state = shim.parent / "prompts.jsonl"
        stdin_log = shim.parent / "stdin.jsonl"
        proc = self.make_shared(
            shared_name,
            "a",
            FAKE_DEFAULT_EFFORT="max",
            FAKE_PROMPT_STATE_FILE=str(state),
            FAKE_DOUBAO_STDIN_LOG=str(stdin_log),
        )
        try:
            self.assertIn("result", self.initialize(proc))
            self.assertIn("result", proc.request({"jsonrpc": "2.0", "id": 2, "method": "session/new", "params": {"cwd": str(self.root)}}))

            # 1. File existed before process start -> treated as baseline, session default (max) kept.
            proc.request({"jsonrpc": "2.0", "id": 3, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertEqual(json.loads(state.read_text(encoding="utf-8").splitlines()[-1])["effort"], "max")

            # 2. Panel live edit AFTER process start -> still wins on next prompt.
            eff_file.write_text("high\n", encoding="utf-8")
            proc.request({"jsonrpc": "2.0", "id": 4, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
            self.assertEqual(json.loads(state.read_text(encoding="utf-8").splitlines()[-1])["effort"], "high")

            # 3. Native picker picks medium -> subsequent turns must not flap back to high or low.
            proc.request(
                {"jsonrpc": "2.0", "id": 5, "method": "session/set_config_option",
                 "params": {"sessionId": "fake-session", "configId": "effort", "value": "medium"}}
            )
            for req_id in (6, 7):
                proc.request({"jsonrpc": "2.0", "id": req_id, "method": "session/prompt", "params": {"sessionId": "fake-session", "prompt": []}})
                self.assertEqual(json.loads(state.read_text(encoding="utf-8").splitlines()[-1])["effort"], "medium")

            sent = [json.loads(line) for line in stdin_log.read_text(encoding="utf-8").splitlines()]
            synthetic_effort = [
                x for x in sent
                if x.get("method") == "session/set_config_option" and str(x.get("id", "")).startswith("shim-e-")
            ]
            self.assertEqual(len(synthetic_effort), 1, f"only the live panel edit should need a synthetic effort switch: {synthetic_effort}")
        finally:
            proc.close()



if __name__ == "__main__":
    unittest.main()
