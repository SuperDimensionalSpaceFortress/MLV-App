"""Unit tests for Gemini (agy) lane integration in tools/coordination/Invoke-Lane.ps1."""

import json
import os
import subprocess
import sys
import time
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
INVOKE_LANE = REPO_ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"


def _make_fake_agy(tmp_path: Path, init_model: str, status: str, response: str, finished_reason: str = "", result_before_init: bool = False) -> Path:
    script = tmp_path / "fake_agy.py"
    init_line = f"print(json.dumps({{'event': 'init', 'init': {{'model': {init_model!r}}}}}))\n"
    result_lines = (
        f"res = {{'status': {status!r}, 'response': {response!r}, 'num_turns': 1, 'usage': {{'output_tokens': 42, 'cache_read_tokens': 0}}}}\n"
        f"if {finished_reason!r}:\n"
        f"    res['finished_reason'] = {finished_reason!r}\n"
        "print(json.dumps({'event': 'result', 'result': res}))\n"
    )
    body = (result_lines + init_line) if result_before_init else (init_line + result_lines)
    script.write_text(
        "import json, sys\n"
        "raw = sys.stdin.read()\n"
        "msg = json.loads(raw)\n"
        "assert msg.get('event') == 'user'\n"
        "assert msg.get('message', {}).get('role') == 'user'\n"
        + body,
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    return cmd


def _prepare_invoke_lane(tmp_path: Path, fake_agy: Path) -> Path:
    root = tmp_path / "coord"
    root.mkdir(parents=True, exist_ok=True)
    needle = "$AGY_EXE    = Join-Path $env:LOCALAPPDATA 'agy\\bin\\agy.exe'"
    text = INVOKE_LANE.read_text(encoding="utf-8")
    assert needle in text, "expected $AGY_EXE definition in Invoke-Lane.ps1"
    escaped = str(fake_agy).replace("'", "''")
    script = root / "Invoke-Lane.ps1"
    script.write_text(text.replace(needle, f"$AGY_EXE = '{escaped}'", 1), encoding="utf-8")
    coord_dir = REPO_ROOT / "tools" / "coordination"
    for name in ("lane-provider-refusal.ps1", "lane-no-background.py", "resolve-codex-tier.py"):
        (root / name).write_bytes((coord_dir / name).read_bytes())
    lint_text = (coord_dir / "lane-local-playback-lint.ps1").read_text(encoding="utf-8")
    hosts_needle = "(Join-Path $PSScriptRoot '..\\profiling\\dual-venue\\hub-hosts.json')"
    assert hosts_needle in lint_text
    (root / "lane-local-playback-lint.ps1").write_text(
        lint_text.replace(hosts_needle, "(Join-Path $PSScriptRoot 'hub-hosts.json')"),
        encoding="utf-8",
    )
    (root / "hub-hosts.json").write_bytes((REPO_ROOT / "tools" / "profiling" / "dual-venue" / "hub-hosts.json").read_bytes())
    return script


def _run_lane(tmp_path: Path, fake_agy: Path, lane: str = "helium", prompt: str = "Reply OK") -> dict:
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, fake_agy)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", lane,
            "-Prompt", prompt,
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    receipts = list(run_dir.glob("*.receipt.json"))
    assert len(receipts) == 1, f"expected 1 receipt, found {receipts}"
    return json.loads(receipts[0].read_text(encoding="utf-8"))


def test_agy_lane_success_verifies_model_and_response(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "HELIUM_OK")
    rcpt = _run_lane(tmp_path, fake, lane="helium")
    assert rcpt["state"] == "complete"
    assert rcpt["complete"] is True
    assert rcpt["exitCode"] == 0
    assert rcpt["requestedModel"] == "gemini-helium-high"
    assert rcpt["resolvedModel"] == "gemini-helium-high"


def test_agy_lane_rejects_model_mismatch(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-4-flash", "SUCCESS", "WRONG_MODEL")
    rcpt = _run_lane(tmp_path, fake, lane="neon")
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["resolvedModel"] == "unknown"
    assert rcpt["exitCode"] != 0
    assert "agy-model-mismatch" in (rcpt.get("failure") or "")


def test_agy_lane_rejects_blank_response_even_with_success(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-4-carbon-high", "SUCCESS", "   ")
    rcpt = _run_lane(tmp_path, fake, lane="carbon")
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["resolvedModel"] == "unknown"
    assert rcpt["exitCode"] != 0
    assert rcpt.get("failure") == "agy-empty-response"


def test_agy_lane_rejects_timeout_reason_even_with_success(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "partial", finished_reason="timeout")
    rcpt = _run_lane(tmp_path, fake, lane="helium")
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["resolvedModel"] == "unknown"
    assert rcpt["exitCode"] != 0
    assert rcpt.get("failure") == "agy-timeout"


def test_agy_lane_rejects_non_string_response(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", {"text": "payload"})
    rcpt = _run_lane(tmp_path, fake, lane="helium")
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["resolvedModel"] == "unknown"
    assert rcpt["exitCode"] != 0
    assert rcpt.get("failure") == "agy-empty-response"


def test_agy_lane_rejects_result_before_init(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "OK", result_before_init=True)
    rcpt = _run_lane(tmp_path, fake, lane="helium")
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["resolvedModel"] == "unknown"
    assert rcpt["exitCode"] != 0
    assert rcpt.get("failure") == "agy-event-order"


def test_agy_lane_handles_overflow_telemetry(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import json, sys\n"
        "sys.stdin.read()\n"
        "print(json.dumps({'event': 'init', 'init': {'model': 'gemini-helium-high'}}))\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"OK\",\"num_turns\":1e100,\"usage\":{\"output_tokens\":1e100,\"cache_read_tokens\":1e100}}}')\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    rcpt = _run_lane(tmp_path, cmd, lane="helium")
    assert rcpt["state"] == "complete"
    assert rcpt["complete"] is True
    assert rcpt["exitCode"] == 0
    assert rcpt["resolvedModel"] == "gemini-helium-high"


def test_agy_lane_rejects_duplicate_null_result(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import json, sys\n"
        "sys.stdin.read()\n"
        "print(json.dumps({'event': 'init', 'init': {'model': 'gemini-helium-high'}}))\n"
        "print(json.dumps({'event': 'result', 'result': None}))\n"
        "print(json.dumps({'event': 'result', 'result': {'status': 'SUCCESS', 'response': 'OK'}}))\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    rcpt = _run_lane(tmp_path, cmd, lane="helium")
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["resolvedModel"] == "unknown"
    assert rcpt["exitCode"] != 0
    assert rcpt.get("failure") == "agy-event-order"


def test_agy_lane_rejects_malformed_pre_init_result(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import json, sys\n"
        "sys.stdin.read()\n"
        "print(json.dumps({'event': 'result'}))\n"
        "print(json.dumps({'event': 'init', 'init': {'model': 'gemini-helium-high'}}))\n"
        "print(json.dumps({'event': 'result', 'result': {'status': 'SUCCESS', 'response': 'OK'}}))\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    rcpt = _run_lane(tmp_path, cmd, lane="helium")
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["resolvedModel"] == "unknown"
    assert rcpt["exitCode"] != 0
    assert rcpt.get("failure") == "agy-event-order"


def test_agy_lane_accepts_iso_timestamp_response(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "2026-12-20T12:34:56Z")
    rcpt = _run_lane(tmp_path, fake, lane="helium")
    assert rcpt["state"] == "complete"
    assert rcpt["complete"] is True
    assert rcpt["exitCode"] == 0
    assert rcpt["resolvedModel"] == "gemini-helium-high"


def test_agy_lane_rejects_malformed_finished_reason(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "partial", finished_reason=["timeout"])
    rcpt = _run_lane(tmp_path, fake, lane="helium")
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["resolvedModel"] == "unknown"
    assert rcpt["exitCode"] != 0
    assert rcpt.get("failure") == "agy-malformed-reason"


def test_agy_lane_rejects_error_reason(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "partial", finished_reason="error")
    rcpt = _run_lane(tmp_path, fake, lane="helium")
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["resolvedModel"] == "unknown"
    assert rcpt["exitCode"] != 0
    assert rcpt.get("failure") == "agy-error"


def test_agy_lane_rejects_nul_model_and_duplicate_json_key(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-helium\u0000-high", "SUCCESS", "OK")
    rcpt = _run_lane(tmp_path, fake, lane="helium")
    assert rcpt["state"] != "complete"
    assert rcpt["resolvedModel"] == "unknown"
    assert "agy-model-mismatch" in (rcpt.get("failure") or "")

    sub = tmp_path / "dup"
    sub.mkdir()
    script = sub / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('{\"event\":\"init\",\"init\":{\"model\":\"gemini-4-flash\",\"model\":\"gemini-helium-high\"}}')\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"OK\"}}')\n",
        encoding="utf-8",
    )
    cmd = sub / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    rcpt2 = _run_lane(sub, cmd, lane="helium")
    assert rcpt2["state"] != "complete"
    assert rcpt2["resolvedModel"] == "unknown"
    assert rcpt2.get("failure") == "agy-duplicate-json-key"


def test_agy_lane_preserves_valid_usage_when_preceding_counter_malformed(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import json, sys\n"
        "sys.stdin.read()\n"
        "print(json.dumps({'event': 'init', 'init': {'model': 'gemini-helium-high'}}))\n"
        "print(json.dumps({'event': 'result', 'result': {'status': 'SUCCESS', 'response': 'OK', 'num_turns': '1', 'usage': {'cache_read_tokens': None, 'output_tokens': 420}}}))\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    rcpt = _run_lane(tmp_path, cmd, lane="helium")
    assert rcpt["state"] == "complete"
    assert rcpt["exitCode"] == 0
    assert rcpt["spend"]["outputTokens"] == 420


def test_agy_lane_rejects_uppercase_timeout_and_zero_width_response(tmp_path: Path):
    fake1 = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "partial", finished_reason="TIMEOUT")
    rcpt1 = _run_lane(tmp_path, fake1, lane="helium")
    assert rcpt1["state"] != "complete"
    assert rcpt1.get("failure") == "agy-timeout"

    sub_pad = tmp_path / "pad"
    sub_pad.mkdir()
    fake_pad = _make_fake_agy(sub_pad, "gemini-helium-high", "SUCCESS", "partial", finished_reason=" timeout ")
    rcpt_pad = _run_lane(sub_pad, fake_pad, lane="helium")
    assert rcpt_pad["state"] != "complete"
    assert rcpt_pad.get("failure") == "agy-timeout"

    sub = tmp_path / "zw"
    sub.mkdir()
    fake2 = _make_fake_agy(sub, "gemini-helium-high", "SUCCESS", "\u200b")
    rcpt2 = _run_lane(sub, fake2, lane="helium")
    assert rcpt2["state"] != "complete"
    assert rcpt2.get("failure") == "agy-empty-response"


def test_agy_lane_rejects_negative_telemetry_and_conflicting_event_or_status(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import json, sys\n"
        "sys.stdin.read()\n"
        "print(json.dumps({'event': 'init', 'init': {'model': 'gemini-helium-high'}}))\n"
        "print(json.dumps({'event': 'result', 'result': {'status': 'SUCCESS', 'response': 'OK', 'num_turns': -1, 'usage': {'cache_read_tokens': -5, 'output_tokens': -420}}}))\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    rcpt = _run_lane(tmp_path, cmd, lane="helium")
    assert rcpt["state"] == "complete"
    assert rcpt["spend"]["numTurns"] is None
    assert rcpt["spend"]["cacheReadTokens"] is None
    assert rcpt["spend"]["outputTokens"] is None

    sub2 = tmp_path / "err_status"
    sub2.mkdir()
    fake2 = _make_fake_agy(sub2, "gemini-helium-high", "ERROR", "partial")
    rcpt2 = _run_lane(sub2, fake2, lane="helium")
    assert rcpt2["state"] != "complete"
    assert rcpt2.get("failure") == "agy-status-ERROR"

    sub3 = tmp_path / "upper_ev"
    sub3.mkdir()
    s3 = sub3 / "fake_agy.py"
    s3.write_text(
        "import json, sys\n"
        "sys.stdin.read()\n"
        "print(json.dumps({'event': 'init', 'init': {'model': 'gemini-helium-high'}}))\n"
        "print(json.dumps({'event': 'RESULT', 'result': {'status': 'SUCCESS', 'response': 'OK'}}))\n",
        encoding="utf-8",
    )
    c3 = sub3 / "fake_agy.cmd"
    c3.write_text(f'@echo off\r\n"{sys.executable}" "{s3}" %*\r\n', encoding="utf-8")
    rcpt3 = _run_lane(sub3, c3, lane="helium")
    assert rcpt3["state"] != "complete"
    assert rcpt3.get("failure") == "agy-status-"


def test_agy_lane_kills_lingering_descendant_after_parent_exit(tmp_path: Path):
    import ctypes
    pid_file = tmp_path / "child_pid.txt"
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import json, subprocess, sys\n"
        "sys.stdin.read()\n"
        "child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])\n"
        f"open({str(pid_file)!r}, 'w', encoding='utf-8').write(str(child.pid))\n"
        "print(json.dumps({'event': 'init', 'init': {'model': 'gemini-helium-high'}}), flush=True)\n"
        "print(json.dumps({'event': 'result', 'result': {'status': 'SUCCESS', 'response': 'OK'}}), flush=True)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    rcpt = _run_lane(tmp_path, cmd, lane="helium")
    assert rcpt["state"] == "complete"
    assert rcpt["outputDrainTimedOut"] is False
    child_pid = int(pid_file.read_text(encoding="utf-8").strip())
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    handle = k32.OpenProcess(0x1000, False, child_pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if handle:
        exit_code = ctypes.c_ulong()
        ok = k32.GetExitCodeProcess(handle, ctypes.byref(exit_code))
        k32.CloseHandle(handle)
        assert ok, "GetExitCodeProcess failed"
        assert exit_code.value != 259  # STILL_ACTIVE
    else:
        assert ctypes.get_last_error() == 87  # ERROR_INVALID_PARAMETER (process exited)


def test_agy_lane_long_prompt_short_nonblank_response_completes(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "OK")
    rcpt = _run_lane(tmp_path, fake, lane="helium", prompt="P" * 450)
    assert rcpt["state"] == "complete"
    assert rcpt["complete"] is True


def test_agy_lane_timeout_without_init_does_not_report_model_mismatch(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys, time\n"
        "sys.stdin.read()\n"
        "time.sleep(5)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "1",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 124
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["timedOut"] is True
    assert "agy-model-mismatch" not in str(rcpt.get("failure") or "")


def test_agy_lane_rejects_allow_edits_without_ledger_row(tmp_path: Path):
    import hashlib
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "OK")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    receipt_dir = board_dir / ".claude-state" / "coordination" / "dual-lane" / "receipts"
    receipt_dir.mkdir(parents=True, exist_ok=True)
    hook_sha = hashlib.sha256((REPO_ROOT / "tools" / "hooks" / "mlv-never-authorized.py").read_bytes()).hexdigest()
    (receipt_dir / "0.05-hook-enforced.json").write_text(json.dumps({"hookSha256": hook_sha}), encoding="utf-8")
    invoke_copy = _prepare_invoke_lane(tmp_path, fake)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
            "-AllowEdits",
            "-AllowedTools", "Read",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode != 0
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] != "complete"
    assert "agy-edits-unsupported" in str(rcpt.get("failure", ""))
    assert rcpt["dispatchLedger"]["state"] is None
    assert rcpt["dispatchLedger"]["reservationId"] is None
    assert not list(board_dir.rglob("*.jsonl"))


def test_agy_lane_clears_stale_marker_and_preserves_child_exit_127(tmp_path: Path):
    run_dir = tmp_path / "run"
    run_dir.mkdir(parents=True, exist_ok=True)
    stale_marker = run_dir / "helium-001.agy-host-failure.txt"
    stale_marker.write_text("agy-timeout-before-start: prior budget exhausted", encoding="utf-8")
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('agy-start-failed: simulated child diagnostic', file=sys.stderr, flush=True)\n"
        "sys.exit(127)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 127
    assert not stale_marker.exists()
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["timedOut"] is False
    assert rcpt["exitCode"] == 127
    assert rcpt["processEnded"] is True


def test_agy_lane_prelaunch_timeout_records_process_ended_false(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "OK")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, fake)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "0",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 124
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["timedOut"] is True
    assert rcpt["processEnded"] is False


def _run_agy_rate_limit_empty_stdout(tmp_path: Path, prompt: str) -> tuple[int, dict]:
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('ERROR: HTTP 429', file=sys.stderr, flush=True)\n"
        "sys.exit(1)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", prompt,
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    return proc.returncode, rcpt


def test_agy_lane_rate_limit_empty_stdout_records_refused_without_model_mismatch(tmp_path: Path):
    returncode, rcpt = _run_agy_rate_limit_empty_stdout(tmp_path, "Reply OK")
    assert returncode == 125
    assert rcpt["state"] == "refused"
    assert rcpt["failure"] is None
    assert rcpt["providerRefusal"]["kind"] == "provider-rate-limit"


def test_agy_lane_rate_limit_stderr_matching_prompt_not_stripped(tmp_path: Path):
    returncode, rcpt = _run_agy_rate_limit_empty_stdout(tmp_path, "ERROR: HTTP 429")
    assert returncode == 125
    assert rcpt["state"] == "refused"
    assert rcpt["failure"] is None
    assert rcpt["providerRefusal"]["kind"] == "provider-rate-limit"


def test_agy_lane_nul_event_result_does_not_suppress_refusal(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('{\"event\":\"res\\u0000ult\",\"result\":{\"response\":\"partial\"}}', flush=True)\n"
        "print('ERROR: HTTP 429', file=sys.stderr, flush=True)\n"
        "sys.exit(1)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 125
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "refused"
    assert rcpt["failure"] is None
    assert rcpt["providerRefusal"]["kind"] == "provider-rate-limit"


def test_agy_lane_ledger_mutex_contention_respects_deadline_without_late_append(tmp_path: Path):
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "OK")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, fake)
    ready_file = tmp_path / "mutex_held.txt"
    holder_ps = (
        "$m = [Threading.Mutex]::new($false, 'Global\\MLV-App-DispatchLedger'); "
        "$held = $false; "
        "try { "
        "try { $held = $m.WaitOne(10000) } catch [Threading.AbandonedMutexException] { $held = $true }; "
        f"[IO.File]::WriteAllText('{str(ready_file).replace(chr(39), chr(39)*2)}', 'held'); "
        "Start-Sleep -Milliseconds 8000 "
        "} finally { if ($held) { $m.ReleaseMutex() }; $m.Dispose() }"
    )
    holder = subprocess.Popen(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", holder_ps])
    try:
        deadline = time.monotonic() + 10.0
        while not ready_file.exists():
            assert time.monotonic() < deadline
            time.sleep(0.05)
        env = os.environ.copy()
        env["MLV_BOARD_ROOT"] = str(board_dir)
        proc = subprocess.run(
            [
                "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                "-File", str(invoke_copy),
                "-Lane", "helium",
                "-Prompt", "Reply OK",
                "-WorkDir", str(REPO_ROOT),
                "-RunDir", str(run_dir),
                "-Card", "GEMINI-LANE-TEST-1",
                "-TimeoutSec", "1",
            ],
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
    finally:
        holder.wait(timeout=15)
    assert proc.returncode == 124
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["timedOut"] is True
    assert rcpt["processEnded"] is False
    assert rcpt["dispatchLedger"]["state"] is None
    assert rcpt["dispatchLedger"]["reservationId"] is None
    assert not list(board_dir.rglob("*.jsonl"))


def test_agy_lane_result_before_init_does_not_suppress_refusal(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"partial\"}}', flush=True)\n"
        "print('ERROR: HTTP 429', file=sys.stderr, flush=True)\n"
        "sys.exit(1)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 125
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "refused"
    assert rcpt["failure"] is None
    assert rcpt["providerRefusal"]["kind"] == "provider-rate-limit"


def test_agy_lane_duplicate_key_result_reports_failure_not_refusal(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('{\"event\":\"init\",\"init\":{\"model\":\"gemini-helium-high\"}}', flush=True)\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"ERROR: rate limit exceeded\",\"response\":\"ERROR: rate limit exceeded\"}}', flush=True)\n"
        "print('ERROR: HTTP 429', file=sys.stderr, flush=True)\n"
        "sys.exit(0)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 3
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "failed"
    assert rcpt["failure"] == "agy-duplicate-json-key"
    assert rcpt["providerRefusal"] is None


def test_agy_lane_nested_duplicate_key_rejected(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('{\"event\":\"init\",\"init\":{\"model\":\"gemini-helium-high\",\"extension\":{\"x\":1,\"x\":2}}}', flush=True)\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"OK\"}}', flush=True)\n"
        "sys.exit(0)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 3
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "failed"
    assert rcpt["failure"] == "agy-duplicate-json-key"


def test_agy_lane_deep_nested_duplicate_key_rejected(tmp_path: Path):
    deep_line = '{"event":"assistant","payload":{"x":' + ('[' * 70) + '{"dup":1,"dup":2}' + (']' * 70) + '}}'
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        f"print({deep_line!r}, flush=True)\n"
        "print('{\"event\":\"init\",\"init\":{\"model\":\"gemini-helium-high\"}}', flush=True)\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"OK\"}}', flush=True)\n"
        "sys.exit(0)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 3
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "failed"
    assert rcpt["failure"] == "agy-duplicate-json-key"


def test_agy_lane_top_level_array_duplicate_key_rejected(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('[{\"event\":\"assistant\",\"x\":1,\"x\":2}]', flush=True)\n"
        "print('{\"event\":\"init\",\"init\":{\"model\":\"gemini-helium-high\"}}', flush=True)\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"OK\"}}', flush=True)\n"
        "sys.exit(0)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 3
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "failed"
    assert rcpt["failure"] == "agy-duplicate-json-key"


def test_agy_lane_error_status_result_does_not_suppress_refusal(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('{\"event\":\"init\",\"init\":{\"model\":\"gemini-helium-high\"}}', flush=True)\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"ERROR\",\"response\":\"partial\"}}', flush=True)\n"
        "print('ERROR: HTTP 429', file=sys.stderr, flush=True)\n"
        "sys.exit(1)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 125
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "refused"
    assert rcpt["failure"] is None
    assert rcpt["providerRefusal"]["kind"] == "provider-rate-limit"


def test_agy_lane_nonzero_exit_success_envelope_does_not_suppress_refusal(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('{\"event\":\"init\",\"init\":{\"model\":\"gemini-helium-high\"}}', flush=True)\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"partial\"}}', flush=True)\n"
        "print('ERROR: HTTP 429', file=sys.stderr, flush=True)\n"
        "sys.exit(1)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 125
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "refused"
    assert rcpt["failure"] is None
    assert rcpt["providerRefusal"]["kind"] == "provider-rate-limit"



def test_agy_lane_rejects_malformed_json_lines_with_valid_prefix(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('{\"event\":\"init\",\"init\":{\"model\":\"gemini-helium-high\"},\"x\":}', flush=True)\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"OK\"},\"x\":}', flush=True)\n"
        "sys.exit(0)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode != 0
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["resolvedModel"] == "unknown"



def test_agy_lane_rejects_oversized_stdout_over_16mib(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('{\"event\":\"init\",\"init\":{\"model\":\"gemini-helium-high\"}}', flush=True)\n"
        "big = 'A' * (17 * 1024 * 1024)\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"' + big + '\"}}', flush=True)\n"
        "sys.exit(0)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode != 0
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["failure"] == "agy-output-truncated"



def test_agy_lane_rejects_trailing_malformed_json_after_valid_pair(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "print('{\"event\":\"init\",\"init\":{\"model\":\"gemini-helium-high\"}}', flush=True)\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"OK\"}}', flush=True)\n"
        "print('{\"event\":\"result\",\"result\":{\"status\":\"ERROR\",\"response\":\"late\"},\"bad\":}', flush=True)\n"
        "sys.exit(0)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode != 0
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["failure"] == "agy-malformed-json"



def test_agy_lane_rejects_invalid_utf8_bytes_in_stdout(tmp_path: Path):
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import sys\n"
        "sys.stdin.read()\n"
        "sys.stdout.buffer.write(b'{\"event\":\"init\",\"init\":{\"model\":\"gemini-helium-high\"}}\\n')\n"
        "sys.stdout.buffer.write(b'{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"\\xff\"}}\\n')\n"
        "sys.stdout.buffer.flush()\n"
        "sys.exit(0)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir(parents=True, exist_ok=True)
    invoke_copy = _prepare_invoke_lane(tmp_path, cmd)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode != 0
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["failure"] == "agy-malformed-json"


def test_agy_lane_decodes_raw_4byte_utf8_split_across_4096_byte_chunk_boundary(tmp_path: Path):
    expected = ("A" * 4093) + "\U0001F600" + ("B" * 5000)
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import json, sys\n"
        "sys.stdin.read()\n"
        "sys.stdout.buffer.write((json.dumps({'event': 'init', 'init': {'model': 'gemini-helium-high'}}) + '\\n').encode('utf-8'))\n"
        "payload = ('{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"' + ('A' * 4093) + '\\U0001F600' + ('B' * 5000) + '\"}}\\n').encode('utf-8')\n"
        "sys.stdout.buffer.write(payload)\n"
        "sys.stdout.buffer.flush()\n"
        "sys.exit(0)\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    rcpt = _run_lane(tmp_path, cmd, lane="helium")
    assert rcpt["state"] == "complete"
    assert rcpt["complete"] is True
    assert rcpt["exitCode"] == 0
    assert rcpt["failure"] is None
    assert (tmp_path / "run" / "helium-001.last.txt").read_text(encoding="utf-8") == expected


def test_r27_sol_b1_b2_b3_invariants():
    src = (REPO_ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    # B1: final AGY deadline re-check before $workCompleted / receipt assembly
    b1_idx = src.find("if ($cfg.engine -eq 'agy' -and -not $timedOut -and (Get-AgyRemainingMs $deadlineQpc) -le 0)")
    wc_idx = src.find("$workCompleted = ($null -eq $failure")
    assert b1_idx != -1 and wc_idx != -1 and b1_idx < wc_idx
    b1_block = src[b1_idx:wc_idx]
    assert "$timedOut = $true" in b1_block
    assert "$exitCode = -1" in b1_block
    assert "$ResolvedModel = 'unknown'" in b1_block
    assert "$workEvidence.workCompleted = $false" in b1_block

    # B2: shared output-truncation branch forces nonzero exit code for codex/claude
    b2_idx = src.find("if ($cfg.engine -ne 'agy' -and ($stdoutTruncated -or $stderrTruncated))")
    assert b2_idx != -1
    b2_block = src[b2_idx:b2_idx + 220]
    assert "$failure = 'lane-output-truncated'" in b2_block
    assert "if ($exitCode -eq 0) { $exitCode = 3 }" in b2_block

    # B3: synchronous ledger append sets writeUncertain when Flush($true) throws after Write
    b3_idx = src.find("$stream.Flush($true)")
    assert b3_idx != -1
    b3_block = src[b3_idx - 220:b3_idx + 320]
    assert "$WriteState['rowWritten'] = $true" in b3_block
    assert "$WriteState['rowWritten'] = $false" in b3_block
    assert "$WriteState['writeUncertain'] = $true" in b3_block

    # r28 (luna r81 A1): async AppendBounded marks WriteUncertain unless flushTask also RanToCompletion
    r81_idx = src.find("if (writeTask != null && writeTask.Status == TaskStatus.RanToCompletion &&")
    assert r81_idx != -1
    r81_block = src[r81_idx:r81_idx + 420]
    assert "flushTask != null && flushTask.Status == TaskStatus.RanToCompletion" in r81_block
    assert "res.RowWritten = false;" in r81_block
    assert "res.WriteUncertain = true;" in r81_block


def test_r30_sol_and_fable_invariants():
    """sol r29 B1-B3 + fable-p1 B1: absolute QPC deadline in AppendBounded, captureFault on
    non-RanToCompletion drain tasks, nonzero exit when AGY review lacks required verdict, and
    AGY deadline stamped before exit housekeeping (never re-read after slow worktreeSweep)."""
    src = Path(INVOKE_LANE).read_text(encoding="utf-8")
    assert "public static MlvLedgerAppendResult AppendBounded(string path, byte[] bytes, long deadlineQpc)" in src
    assert "[MlvLedgerIo]::AppendBounded($Path, $bytes, $DeadlineQpc)" in src
    assert "$outFaulted = (-not $outOpen) -and ($OutTask.Status -ne [System.Threading.Tasks.TaskStatus]::RanToCompletion)" in src
    assert "$errFaulted = (-not $errOpen) -and ($ErrTask.Status -ne [System.Threading.Tasks.TaskStatus]::RanToCompletion)" in src
    assert "captureFault = $captureFault" in src
    assert "elseif ($captureFault) { $failure = 'agy-output-capture-fault'; $providerRefusal = $null }" in src
    assert "$agyDeadlineExpired = $timedOut" in src
    agy_write_idx = src.index("if ($agyCleanSuccess) {")
    agy_stamp_idx = src.index("$agyDeadlineExpired = $timedOut")
    agy_section = src[agy_write_idx:agy_stamp_idx + len("$agyDeadlineExpired = $timedOut")]
    assert agy_section.index("Write-Utf8NoBom $lastPath $final") < agy_section.index("$agyDeadlineExpired = $timedOut")
    assert "if ($cfg.engine -eq 'agy' -and -not $timedOut -and $agyDeadlineExpired)" in src
    assert "if ($cfg.engine -eq 'agy' -and -not $workCompleted -and $null -eq $providerRefusal -and $exitCode -eq 0)" in src


def test_r31_luna_r84_a1_nul_only_response_has_no_substance(tmp_path):
    """luna r84 A1: U+0000 NUL (and Cc control chars) must not count as answer substance."""
    refusal_ps1 = Path(INVOKE_LANE).parent / "lane-provider-refusal.ps1"
    probe = (
        f". '{refusal_ps1}'; "
        "$nul = [string][char]0; "
        "$bel = [string][char]7; "
        "if (Test-LaneAnswerHasSubstance -Answer $nul) { throw 'NUL counted as substance' }; "
        "if (Test-LaneAnswerHasSubstance -Answer ($nul + ' ' + $bel)) { throw 'Cc+ws counted as substance' }; "
        "if (-not (Test-LaneAnswerHasSubstance -Answer 'OK')) { throw 'OK rejected' }; "
        "'SUBSTANCE_OK'"
    )
    proc = subprocess.run(
        ["pwsh", "-NoProfile", "-NonInteractive", "-Command", probe],
        capture_output=True, text=True, timeout=30,
    )
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert "SUBSTANCE_OK" in proc.stdout


def test_r33_sol_r32_unpaired_surrogates_and_deadline_catch(tmp_path):
    """sol r32 #1/#2 + fable r32 B1/B2: reject unpaired UTF-16 surrogates in AGY JSON escapes
    (while accepting valid pairs), classify post-deadline AGY write exceptions as timeout/124
    with ResolvedModel=unknown, and exercise verdict-demanding AGY refusal."""
    src = Path(INVOKE_LANE).read_text(encoding="utf-8")
    # 1. Verify no-child/write catch covers AGY deadline expiry cleanly.
    assert "($cfg.engine -eq 'agy' -and (Get-AgyRemainingMs $deadlineQpc) -le 0)" in src
    assert "unpaired high UTF-16 surrogate in JSON escape" in src
    assert "unpaired low UTF-16 surrogate in JSON escape" in src
    # 2. Run MlvAgyParser directly against unpaired high, unpaired low, and valid surrogate pair.
    cls_idx = src.index("public sealed class MlvAgyParseResult")
    cs_start = src.rindex("@'\n", 0, cls_idx) + 3
    cs_end = src.index("\n'@\n", cls_idx)
    cs_code = src[cs_start:cs_end]
    probe_ps = tmp_path / "surrogate_probe.ps1"
    probe_ps.write_text(
        "$ErrorActionPreference = 'Stop'\n"
        "$src = @'\n" + cs_code + "\n'@\n"
        "Add-Type -TypeDefinition $src\n"
        "$dl = [System.Diagnostics.Stopwatch]::GetTimestamp() + [long](30 * [System.Diagnostics.Stopwatch]::Frequency)\n"
        "function Test-Json([string]$j) { $b = [System.Text.UTF8Encoding]::new($false).GetBytes($j); return [MlvAgyParser]::ParseStdoutBytesBounded($b, $dl) }\n"
        "$hi = Test-Json \"{\"\"event\"\":\"\"init\"\",\"\"model\"\":\"\"gemini-helium-high\"\"}`n{\"\"event\"\":\"\"result\"\",\"\"result\"\":{\"\"status\"\":\"\"SUCCESS\"\",\"\"response\"\":\"\"\\uD800\"\"}}\"\n"
        "$lo = Test-Json \"{\"\"event\"\":\"\"init\"\",\"\"model\"\":\"\"gemini-helium-high\"\"}`n{\"\"event\"\":\"\"result\"\",\"\"result\"\":{\"\"status\"\":\"\"SUCCESS\"\",\"\"response\"\":\"\"\\uDC00\"\"}}\"\n"
        "$ok = Test-Json \"{\"\"event\"\":\"\"init\"\",\"\"model\"\":\"\"gemini-helium-high\"\"}`n{\"\"event\"\":\"\"result\"\",\"\"result\"\":{\"\"status\"\":\"\"SUCCESS\"\",\"\"response\"\":\"\"\\uD83D\\uDE00\"\"}}\"\n"
        "$exHi = Test-Json \"{\"\"event\"\":\"\"init\"\",\"\"model\"\":\"\"gemini-helium-high\"\"}`n{\"\"event\"\":\"\"result\"\",\"\"result\"\":{\"\"status\"\":\"\"SUCCESS\"\",\"\"response\"\":\"\"OK\"\",\"\"extra\"\":\"\"\\uD800\"\"}}\"\n"
        "$exLo = Test-Json \"{\"\"event\"\":\"\"init\"\",\"\"model\"\":\"\"gemini-helium-high\"\"}`n{\"\"event\"\":\"\"result\"\",\"\"result\"\":{\"\"status\"\":\"\"SUCCESS\"\",\"\"response\"\":\"\"OK\"\",\"\"extra\"\":\"\"\\uDC00\"\"}}\"\n"
        "\"HI_MAL=$($hi.MalformedJson) LO_MAL=$($lo.MalformedJson) OK_MAL=$($ok.MalformedJson) OK_LEN=$($ok.Response.Length) EX_HI=$($exHi.MalformedJson) EX_LO=$($exLo.MalformedJson)\"\n",
        encoding="utf-8",
    )
    proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(probe_ps)], capture_output=True, text=True, timeout=30)
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert "HI_MAL=True LO_MAL=True OK_MAL=False OK_LEN=2 EX_HI=True EX_LO=True" in proc.stdout, proc.stdout + proc.stderr
    # 3. Verify verdict-demanding AGY result without verdict fails closed via Get-LaneWorkEvidence.
    refusal_ps1 = Path(INVOKE_LANE).parent / "lane-provider-refusal.ps1"
    v_probe = (
        f". '{refusal_ps1}'; "
        "$ev1 = Get-LaneWorkEvidence -Engine 'agy' -Answer 'OK' -ExitCode 0 -PromptChars 40 -RequireVerdict; "
        "$ev2 = Get-LaneWorkEvidence -Engine 'agy' -Answer '{\"verdict\":false}' -ExitCode 0 -PromptChars 40 -RequireVerdict; "
        "$ev3 = Get-LaneWorkEvidence -Engine 'agy' -Answer '{\"verdict\":\"APPROVE\"}' -ExitCode 0 -PromptChars 40 -RequireVerdict; "
        "\"OK=$($ev1.workCompleted) FALSE=$($ev2.workCompleted) GOOD=$($ev3.workCompleted)\""
    )
    proc2 = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-Command", v_probe], capture_output=True, text=True, timeout=30)
    assert proc2.returncode == 0, proc2.stdout + proc2.stderr
    assert "OK=False FALSE=False GOOD=True" in proc2.stdout, proc2.stdout + proc2.stderr
