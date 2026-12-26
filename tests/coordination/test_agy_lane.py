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
    assert agy_section.index("Write-Utf8NoBomAtomic $lastPath $final -DeadlineQpc $deadlineQpc") < agy_section.index("$agyDeadlineExpired = $timedOut")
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


def _extract_cs_block(src: str, marker: str) -> str:
    cls_idx = src.index(marker)
    cs_start = src.rindex("@'\n", 0, cls_idx) + 3
    cs_end = src.index("\n'@\n", cls_idx)
    return src[cs_start:cs_end]


def test_r35_append_bounded_held_file_deadline_sweep(tmp_path: Path):
    """fable r34 TB-01: direct AppendBounded probe at -1, +1, +50 ms against an exclusively held file."""
    src = Path(INVOKE_LANE).read_text(encoding="utf-8")
    cs_code = _extract_cs_block(src, "public static class MlvLedgerIo")
    target = tmp_path / "held.jsonl"
    probe_ps = tmp_path / "append_sweep.ps1"
    target_esc = str(target).replace("'", "''")
    probe_ps.write_text(
        "$ErrorActionPreference = 'Stop'\n"
        "$src = @'\n" + cs_code + "\n'@\n"
        "Add-Type -TypeDefinition $src\n"
        "$bytes = [Text.UTF8Encoding]::new($false).GetBytes('{\"k\":1}' + \"`n\")\n"
        f"$fs = [IO.File]::Open('{target_esc}', [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)\n"
        "try {\n"
        "  foreach ($offMs in @(-1, 1, 50)) {\n"
        "    $dl = [Diagnostics.Stopwatch]::GetTimestamp() + [long](($offMs / 1000.0) * [Diagnostics.Stopwatch]::Frequency)\n"
        "    $sw = [Diagnostics.Stopwatch]::StartNew()\n"
        f"    $r = [MlvLedgerIo]::AppendBounded('{target_esc}', $bytes, $dl)\n"
        "    $sw.Stop()\n"
        "    $errType = if ($null -ne $r.Error) { $r.Error.GetType().Name } else { 'NONE' }\n"
        "    Write-Output \"OFF=$offMs WRITTEN=$($r.RowWritten) IOCOMP=$($r.IoCompleted) ERR=$errType MS=$($sw.ElapsedMilliseconds)\"\n"
        "  }\n"
        "} finally { $fs.Dispose() }\n",
        encoding="utf-8",
    )
    proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(probe_ps)], capture_output=True, text=True, timeout=30)
    assert proc.returncode == 0, proc.stdout + proc.stderr
    rows = {}
    for line in proc.stdout.splitlines():
        if line.startswith("OFF="):
            parts = dict(tok.split("=", 1) for tok in line.split())
            rows[int(parts["OFF"])] = parts
    assert set(rows.keys()) == {-1, 1, 50}, proc.stdout
    for off_ms, row in rows.items():
        assert row["WRITTEN"] == "False", row
        assert row["IOCOMP"] == "True", row
        assert row["ERR"] != "NONE", row
        elapsed = int(row["MS"])
        assert elapsed <= max(0, off_ms) + 400, f"off={off_ms} elapsed={elapsed}ms"
    assert rows[-1]["ERR"] == "TimeoutException", rows[-1]


def test_r35_wait_job_empty_sweep(tmp_path: Path):
    """fable r34 TB-01: direct WaitJobEmpty probe at 0, 1, 25, 26, 50 ms against an empty and a live job."""
    src = Path(INVOKE_LANE).read_text(encoding="utf-8")
    cs_code = _extract_cs_block(src, "public static class MlvLaneJob")
    probe_ps = tmp_path / "job_sweep.ps1"
    py_exe = sys.executable.replace("'", "''")
    probe_ps.write_text(
        "$ErrorActionPreference = 'Stop'\n"
        "$src = @'\n" + cs_code + "\n'@\n"
        "Add-Type -TypeDefinition $src\n"
        "$emptyJob = [MlvLaneJob]::CreateKillOnClose()\n"
        "try {\n"
        "  foreach ($t in @(0, 1, 25, 26, 50)) {\n"
        "    $sw = [Diagnostics.Stopwatch]::StartNew()\n"
        "    $ok = [MlvLaneJob]::WaitJobEmpty($emptyJob, $t)\n"
        "    $sw.Stop()\n"
        "    Write-Output \"KIND=empty T=$t OK=$ok MS=$($sw.ElapsedMilliseconds)\"\n"
        "  }\n"
        "} finally { [void][MlvLaneJob]::CloseHandle($emptyJob) }\n"
        "$liveJob = [MlvLaneJob]::CreateKillOnClose()\n"
        "$psi = [Diagnostics.ProcessStartInfo]::new()\n"
        f"$psi.FileName = '{py_exe}'\n"
        "$psi.ArgumentList.Add('-c'); $psi.ArgumentList.Add('import time; time.sleep(15)')\n"
        "$psi.UseShellExecute = $false\n"
        "$child = [Diagnostics.Process]::Start($psi)\n"
        "try {\n"
        "  [MlvLaneJob]::AssignOrThrow($liveJob, $child.Handle)\n"
        "  foreach ($t in @(0, 1, 25, 26, 50)) {\n"
        "    $sw = [Diagnostics.Stopwatch]::StartNew()\n"
        "    $ok = [MlvLaneJob]::WaitJobEmpty($liveJob, $t)\n"
        "    $sw.Stop()\n"
        "    Write-Output \"KIND=live T=$t OK=$ok MS=$($sw.ElapsedMilliseconds)\"\n"
        "  }\n"
        "} finally {\n"
        "  try { [MlvLaneJob]::TerminateOrThrow($liveJob) } catch {}\n"
        "  [void][MlvLaneJob]::WaitJobEmpty($liveJob, 5000)\n"
        "  [void][MlvLaneJob]::CloseHandle($liveJob)\n"
        "  try { if (-not $child.HasExited) { $child.Kill() } } catch {}\n"
        "  $child.Dispose()\n"
        "}\n",
        encoding="utf-8",
    )
    proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(probe_ps)], capture_output=True, text=True, timeout=30)
    assert proc.returncode == 0, proc.stdout + proc.stderr
    rows = {}
    for line in proc.stdout.splitlines():
        if line.startswith("KIND="):
            parts = dict(tok.split("=", 1) for tok in line.split())
            rows[(parts["KIND"], int(parts["T"]))] = parts
    for t in (0, 1, 25, 26, 50):
        e = rows[("empty", t)]
        assert e["OK"] == "True", e
        assert int(e["MS"]) <= 250, e
        lv = rows[("live", t)]
        assert lv["OK"] == "False", lv
        assert int(lv["MS"]) <= t + 350, lv
        if t >= 25:
            assert int(lv["MS"]) >= t - 15, lv


def test_r35_agy_deadline_sleep_sweep(tmp_path: Path):
    """fable r34 TB-01: fake agy below-boundary completion plus T-0.6..T+0.6 s sweep at -TimeoutSec T (never complete/exit 0 at or after deadline)."""
    def _run_step(sub: Path, sleep_s: float, timeout_sec: int):
        sub.mkdir()
        script = sub / "fake_agy.py"
        script.write_text(
            "import json, sys, time\n"
            "sys.stdin.read()\n"
            f"time.sleep({sleep_s})\n"
            "print(json.dumps({'event': 'init', 'init': {'model': 'gemini-helium-high'}}), flush=True)\n"
            "print(json.dumps({'event': 'result', 'result': {'status': 'SUCCESS', 'response': 'OK'}}), flush=True)\n",
            encoding="utf-8",
        )
        cmd = sub / "fake_agy.cmd"
        cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
        run_dir = sub / "run"
        board_dir = sub / "board"
        board_dir.mkdir()
        invoke_copy = _prepare_invoke_lane(sub, cmd)
        env = os.environ.copy()
        env["MLV_BOARD_ROOT"] = str(board_dir)
        p = subprocess.Popen(
            [
                "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                "-File", str(invoke_copy),
                "-Lane", "helium",
                "-Prompt", "Reply OK",
                "-WorkDir", str(REPO_ROOT),
                "-RunDir", str(run_dir),
                "-Card", "GEMINI-LANE-TEST-1",
                "-TimeoutSec", str(timeout_sec),
                "-NoWorktreeSweep",
            ],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        return run_dir, p

    # Run a generous below-boundary case alone first so Windows CI CPU contention during
    # parallel pwsh/Add-Type startup cannot starve the completion proof.
    ok_run_dir, ok_p = _run_step(tmp_path / "step_ok", 1.0, 12)
    ok_out, ok_err = ok_p.communicate(timeout=45)
    ok_rcpt = json.loads((ok_run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert ok_p.returncode == 0 and ok_rcpt["timedOut"] is False and ok_rcpt["state"] == "complete" and ok_rcpt["resolvedModel"] == "gemini-helium-high", f"rc={ok_p.returncode} rcpt={ok_rcpt} out={ok_out} err={ok_err}"

    timeout_sec = 4
    offsets = [-0.6, -0.4, -0.2, 0.0, 0.2, 0.4, 0.6]
    procs = []
    for i, off in enumerate(offsets):
        sleep_s = round(timeout_sec + off, 2)
        run_dir, p = _run_step(tmp_path / f"step_{i}", sleep_s, timeout_sec)
        procs.append((off, sleep_s, run_dir, p))
    for off, sleep_s, run_dir, p in procs:
        out, err = p.communicate(timeout=45)
        rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
        if off >= 0.0:
            assert p.returncode == 124, f"off={off} sleep={sleep_s} rc={p.returncode} rcpt={rcpt} err={err}"
            assert rcpt["timedOut"] is True, f"off={off} rcpt={rcpt}"
            assert rcpt["state"] != "complete", f"off={off} rcpt={rcpt}"
            assert rcpt["exitCode"] != 0, f"off={off} rcpt={rcpt}"
        else:
            if rcpt["state"] == "complete":
                assert p.returncode == 0 and rcpt["timedOut"] is False and rcpt["resolvedModel"] == "gemini-helium-high"
            else:
                assert p.returncode == 124 and rcpt["timedOut"] is True, f"off={off} rc={p.returncode} rcpt={rcpt} out={out} err={err}"


def test_r35_sol_r34_ledger_mutex_deadline_loop_and_wait_cap(tmp_path: Path):
    """sol r34 #1 + fable AGY-LEDGER-MUTEX-WAIT-CAP-1: Add-DispatchLedgerRow recomputes DeadlineQpc
    inside the mutex wait loop (never starting WaitOne after expiry) and caps total wait by WaitTimeoutMs."""
    src = Path(INVOKE_LANE).read_text(encoding="utf-8")
    fn_start = src.index("function Add-DispatchLedgerRow(")
    fn_end = src.index("\n# ----", fn_start) if "\n# ----" in src[fn_start:] else src.index("\nfunction ", fn_start + 10)
    fn_text = src[fn_start:fn_end]
    cs_code = _extract_cs_block(src, "public static class MlvLedgerIo")
    unique_mutex = f"Local\\MLV-Test-R35-{os.getpid()}-{int(time.time() * 1000)}"
    fn_text = fn_text.replace("Global\\MLV-App-DispatchLedger", unique_mutex)
    ledger_path = tmp_path / "ledger.jsonl"
    ready_file = tmp_path / "ready.txt"
    probe_ps = tmp_path / "mutex_loop_probe.ps1"
    probe_ps.write_text(
        "$ErrorActionPreference = 'Stop'\n"
        "$cs = @'\n" + cs_code + "\n'@\n"
        "Add-Type -TypeDefinition $cs\n"
        "function Get-AgyRemainingMs { param([long]$Deadline) (([double]($Deadline - [Diagnostics.Stopwatch]::GetTimestamp())) * 1000.0) / [double][Diagnostics.Stopwatch]::Frequency }\n"
        + fn_text + "\n"
        f"$path = '{str(ledger_path).replace(chr(39), chr(39)*2)}'\n"
        f"$ready = '{str(ready_file).replace(chr(39), chr(39)*2)}'\n"
        "$holder = Start-Process -FilePath pwsh -PassThru -WindowStyle Hidden -ArgumentList @('-NoProfile','-NonInteractive','-Command', @\"\n"
        f"`$m = [Threading.Mutex]::new(`$false, '{unique_mutex}'); `$h = `$false\n"
        "try { `$h = `$m.WaitOne(5000); [IO.File]::WriteAllText('$ready', '1'); Start-Sleep -Milliseconds 1800 }\n"
        "finally { if (`$h) { `$m.ReleaseMutex() }; `$m.Dispose() }\n"
        "\"@)\n"
        "try {\n"
        "  $w = [Diagnostics.Stopwatch]::StartNew()\n"
        "  while (-not (Test-Path -LiteralPath $ready) -and $w.ElapsedMilliseconds -lt 5000) { Start-Sleep -Milliseconds 20 }\n"
        "  if (-not (Test-Path -LiteralPath $ready)) { throw 'holder did not acquire mutex' }\n"
        "  # 1. Expired deadline (-50 ms) throws immediately without starting WaitOne\n"
        "  $dlExp = [Diagnostics.Stopwatch]::GetTimestamp() - [long](0.05 * [Diagnostics.Stopwatch]::Frequency)\n"
        "  $sw1 = [Diagnostics.Stopwatch]::StartNew()\n"
        "  try { Add-DispatchLedgerRow -Path $path -Row @{a=1} -WaitTimeoutMs 5000 -DeadlineQpc $dlExp -UseDeadline:$true; throw 'exp did not throw' }\n"
        "  catch [System.TimeoutException] { Write-Output \"EXP_MSG=$($_.Exception.Message) EXP_MS=$($sw1.ElapsedMilliseconds)\" }\n"
        "  # 2. WaitTimeoutMs=150 caps wait even when DeadlineQpc=+5000 ms\n"
        "  $dlLong = [Diagnostics.Stopwatch]::GetTimestamp() + [long](5.0 * [Diagnostics.Stopwatch]::Frequency)\n"
        "  $sw2 = [Diagnostics.Stopwatch]::StartNew()\n"
        "  try { Add-DispatchLedgerRow -Path $path -Row @{a=2} -WaitTimeoutMs 150 -DeadlineQpc $dlLong -UseDeadline:$true; throw 'cap did not throw' }\n"
        "  catch [System.TimeoutException] { Write-Output \"CAP_MSG=$($_.Exception.Message) CAP_MS=$($sw2.ElapsedMilliseconds)\" }\n"
        "  # 3. DeadlineQpc=+250 ms stops wait even when WaitTimeoutMs=5000 ms\n"
        "  $dlShort = [Diagnostics.Stopwatch]::GetTimestamp() + [long](0.25 * [Diagnostics.Stopwatch]::Frequency)\n"
        "  $sw3 = [Diagnostics.Stopwatch]::StartNew()\n"
        "  try { Add-DispatchLedgerRow -Path $path -Row @{a=3} -WaitTimeoutMs 5000 -DeadlineQpc $dlShort -UseDeadline:$true; throw 'dl did not throw' }\n"
        "  catch [System.TimeoutException] { Write-Output \"DL_MSG=$($_.Exception.Message) DL_MS=$($sw3.ElapsedMilliseconds)\" }\n"
        "} finally {\n"
        "  [void]$holder.WaitForExit(5000)\n"
        "}\n",
        encoding="utf-8",
    )
    proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(probe_ps)], capture_output=True, text=True, timeout=30)
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert "EXP_MSG=dispatch-ledger-budget-exhausted" in proc.stdout, proc.stdout
    assert "CAP_MSG=dispatch ledger lock timeout" in proc.stdout, proc.stdout
    assert "DL_MSG=dispatch-ledger-budget-exhausted" in proc.stdout, proc.stdout
    exp_ms = int([tok.split("=")[1] for tok in proc.stdout.split() if tok.startswith("EXP_MS=")][0])
    cap_ms = int([tok.split("=")[1] for tok in proc.stdout.split() if tok.startswith("CAP_MS=")][0])
    dl_ms = int([tok.split("=")[1] for tok in proc.stdout.split() if tok.startswith("DL_MS=")][0])
    assert exp_ms <= 150, proc.stdout
    assert cap_ms <= 550, proc.stdout
    assert dl_ms <= 650, proc.stdout
    assert not ledger_path.exists()


def test_r35_sol_r34_pre_stamp_verdict_validation(tmp_path: Path):
    """sol r34 #2 + sol r35 #2: AGY checks deadline before validation (skipping expired work)
    and re-checks after validation completes so late verdict validation yields timedOut=true and exit 124."""
    src = Path(INVOKE_LANE).read_text(encoding="utf-8")
    pre_check_idx = src.index("if ($agyDeadlineExpired) {")
    ev_idx = src.index("$preAgyWorkEvidence = Get-LaneWorkEvidence -Engine 'agy'")
    post_check_idx = src.index("if ((Get-AgyRemainingMs $deadlineQpc) -le 0) {", ev_idx)
    assert pre_check_idx < ev_idx < post_check_idx
    assert "if ($cfg.engine -eq 'agy' -and $null -ne $preAgyWorkEvidence)" in src
    assert "if ($cfg.engine -eq 'agy' -and (Get-AgyRemainingMs $deadlineQpc) -le 0) { throw }" in src

    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", '{"verdict":"APPROVE"}')
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir()
    invoke_copy = _prepare_invoke_lane(tmp_path, fake)
    # Inject deterministic deadline remaining = 40 ms right before AGY pre-stamp validation,
    # and make Get-LaneWorkEvidence sleep 120 ms so validation finishes after the deadline.
    patched = invoke_copy.read_text(encoding="utf-8")
    write_needle = "    if (-not $timedOut) {\n        try {\n            Write-Utf8NoBomAtomic $lastPath $final -DeadlineQpc $deadlineQpc\n            $stdout = $final\n        } catch {\n            $lastPath = Clear-FailedLastPath $lastPath\n            $final = ''\n            $stdout = ''\n            $ResolvedModel = 'unknown'\n            throw\n        }\n    } else {\n        $final = ''\n    }\n    # PR1145 r36 (sol r35 #2):"
    assert write_needle in patched
    patched = patched.replace(
        write_needle,
        "    if (-not $timedOut) {\n"
        "        try {\n"
        "            Write-Utf8NoBomAtomic $lastPath $final -DeadlineQpc $deadlineQpc\n"
        "            $stdout = $final\n"
        "        } catch {\n"
        "            $lastPath = Clear-FailedLastPath $lastPath\n"
        "            $final = ''\n"
        "            $stdout = ''\n"
        "            $ResolvedModel = 'unknown'\n"
        "            throw\n"
        "        }\n"
        "    } else {\n"
        "        $final = ''\n"
        "    }\n"
        "    $deadlineQpc = [System.Diagnostics.Stopwatch]::GetTimestamp() + [long](0.04 * [System.Diagnostics.Stopwatch]::Frequency)\n"
        "    # PR1145 r36 (sol r35 #2):",
        1,
    )
    ev_needle = "$preAgyWorkEvidence = Get-LaneWorkEvidence -Engine 'agy'"
    assert ev_needle in patched
    patched = patched.replace(
        ev_needle,
        "Start-Sleep -Milliseconds 120; $preAgyWorkEvidence = Get-LaneWorkEvidence -Engine 'agy'",
        1,
    )
    invoke_copy.write_text(patched, encoding="utf-8")
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", 'Return a JSON verdict object: {"verdict":"APPROVE"}',
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
            "-NoWorktreeSweep",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 124, proc.stdout + proc.stderr
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["timedOut"] is True, rcpt
    assert rcpt["state"] != "complete", rcpt
    assert rcpt["complete"] is False, rcpt
    assert rcpt["exitCode"] != 0, rcpt


def test_r36_sol_r35_ledger_mutex_post_acq_cap_expiry(tmp_path: Path):
    """sol r35 #1: if WaitOne acquires the mutex after WaitTimeoutMs elapsed (even with lane deadline remaining),
    Add-DispatchLedgerRow must release the mutex without appending and throw lock timeout."""
    src = Path(INVOKE_LANE).read_text(encoding="utf-8")
    fn_start = src.index("function Add-DispatchLedgerRow(")
    fn_end = src.index("\n# ----", fn_start) if "\n# ----" in src[fn_start:] else src.index("\nfunction ", fn_start + 10)
    fn_text = src[fn_start:fn_end]
    cs_code = _extract_cs_block(src, "public static class MlvLedgerIo")
    unique_mutex = f"Local\\MLV-Test-R36-{os.getpid()}-{int(time.time() * 1000)}"
    fn_text = fn_text.replace("Global\\MLV-App-DispatchLedger", unique_mutex)
    # Inject a deterministic pause right before WaitOne so the last clock sample is <150 ms
    # while WaitOne executes after WaitTimeoutMs=150 has elapsed and the holder has released.
    wait_needle = "try { $held = $mutex.WaitOne($sliceMs) }"
    assert wait_needle in fn_text
    fn_text = fn_text.replace(wait_needle, "Start-Sleep -Milliseconds 280; " + wait_needle, 1)
    ledger_path = tmp_path / "ledger.jsonl"
    ready_file = tmp_path / "ready.txt"
    probe_ps = tmp_path / "post_acq_probe.ps1"
    probe_ps.write_text(
        "$ErrorActionPreference = 'Stop'\n"
        "$cs = @'\n" + cs_code + "\n'@\n"
        "Add-Type -TypeDefinition $cs\n"
        "function Get-AgyRemainingMs { param([long]$Deadline) (([double]($Deadline - [Diagnostics.Stopwatch]::GetTimestamp())) * 1000.0) / [double][Diagnostics.Stopwatch]::Frequency }\n"
        + fn_text + "\n"
        f"$path = '{str(ledger_path).replace(chr(39), chr(39)*2)}'\n"
        f"$ready = '{str(ready_file).replace(chr(39), chr(39)*2)}'\n"
        "$holder = Start-Process -FilePath pwsh -PassThru -WindowStyle Hidden -ArgumentList @('-NoProfile','-NonInteractive','-Command', @\"\n"
        f"`$m = [Threading.Mutex]::new(`$false, '{unique_mutex}'); `$h = `$false\n"
        "try { `$h = `$m.WaitOne(5000); [IO.File]::WriteAllText('$ready', '1'); Start-Sleep -Milliseconds 220 }\n"
        "finally { if (`$h) { `$m.ReleaseMutex() }; `$m.Dispose() }\n"
        "\"@)\n"
        "try {\n"
        "  $w = [Diagnostics.Stopwatch]::StartNew()\n"
        "  while (-not (Test-Path -LiteralPath $ready) -and $w.ElapsedMilliseconds -lt 5000) { Start-Sleep -Milliseconds 10 }\n"
        "  if (-not (Test-Path -LiteralPath $ready)) { throw 'holder did not acquire mutex' }\n"
        "  $dlLong = [Diagnostics.Stopwatch]::GetTimestamp() + [long](5.0 * [Diagnostics.Stopwatch]::Frequency)\n"
        "  try {\n"
        "    Add-DispatchLedgerRow -Path $path -Row @{a=1} -WaitTimeoutMs 150 -DeadlineQpc $dlLong -UseDeadline:$true\n"
        "    throw 'post-cap acquire did not throw'\n"
        "  } catch [System.TimeoutException] {\n"
        "    Write-Output \"POST_CAP_MSG=$($_.Exception.Message)\"\n"
        "  }\n"
        "  $check = [Threading.Mutex]::new($false, '" + unique_mutex + "')\n"
        "  try {\n"
        "    $reacquired = $check.WaitOne(500)\n"
        "    Write-Output \"REACQUIRED=$reacquired\"\n"
        "    if ($reacquired) { $check.ReleaseMutex() }\n"
        "  } finally { $check.Dispose() }\n"
        "} finally {\n"
        "  [void]$holder.WaitForExit(5000)\n"
        "}\n",
        encoding="utf-8",
    )
    proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(probe_ps)], capture_output=True, text=True, timeout=30)
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert "POST_CAP_MSG=dispatch ledger lock timeout" in proc.stdout, proc.stdout
    assert "REACQUIRED=True" in proc.stdout, proc.stdout
    assert not ledger_path.exists()


def test_r36_sol_r35_skip_verdict_work_after_deadline(tmp_path: Path):
    """sol r35 #2: when deadline expires before AGY validation (normal or fallback), skip prompt scan and verdict validation and exit 124."""
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", '{"verdict":"APPROVE"}')
    sentinel = tmp_path / "validator_called.txt"
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir()
    invoke_copy = _prepare_invoke_lane(tmp_path, fake)
    patched = invoke_copy.read_text(encoding="utf-8")
    write_needle = "    if (-not $timedOut) {\n        try {\n            Write-Utf8NoBomAtomic $lastPath $final -DeadlineQpc $deadlineQpc\n            $stdout = $final\n        } catch {\n            $lastPath = Clear-FailedLastPath $lastPath\n            $final = ''\n            $stdout = ''\n            $ResolvedModel = 'unknown'\n            throw\n        }\n    } else {\n        $final = ''\n    }\n    # PR1145 r36 (sol r35 #2):"
    assert write_needle in patched
    sentinel_ps = str(sentinel).replace("'", "''")
    patched = patched.replace(
        write_needle,
        "    if (-not $timedOut) {\n"
        "        try {\n"
        "            Write-Utf8NoBomAtomic $lastPath $final -DeadlineQpc $deadlineQpc\n"
        "            $stdout = $final\n"
        "        } catch {\n"
        "            $lastPath = Clear-FailedLastPath $lastPath\n"
        "            $final = ''\n"
        "            $stdout = ''\n"
        "            $ResolvedModel = 'unknown'\n"
        "            throw\n"
        "        }\n"
        "    } else {\n"
        "        $final = ''\n"
        "    }\n"
        "    $deadlineQpc = [System.Diagnostics.Stopwatch]::GetTimestamp() - [long](0.05 * [System.Diagnostics.Stopwatch]::Frequency)\n"
        "    # PR1145 r36 (sol r35 #2):",
        1,
    )
    patched = patched.replace(
        "$preAgyWorkEvidence = Get-LaneWorkEvidence -Engine 'agy'",
        f"[IO.File]::WriteAllText('{sentinel_ps}', 'ev'); $preAgyWorkEvidence = Get-LaneWorkEvidence -Engine 'agy'",
        1,
    )
    patched = patched.replace(
        "Test-PromptDemandsVerdict -Prompt $Prompt",
        f"$([IO.File]::WriteAllText('{sentinel_ps}', 'scan'); Test-PromptDemandsVerdict -Prompt $Prompt)",
    )
    assert "elseif ($cfg.engine -eq 'agy' -and ($timedOut -or $agyDeadlineExpired))" in patched
    invoke_copy.write_text(patched, encoding="utf-8")
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", 'Return a JSON verdict object: {"verdict":"APPROVE"}',
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
            "-NoWorktreeSweep",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 124, proc.stdout + proc.stderr
    assert not sentinel.exists(), f"validator/scan ran after deadline: {sentinel.read_text(encoding='utf-8')}"
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["timedOut"] is True, rcpt
    assert rcpt["state"] != "complete", rcpt
    assert rcpt["complete"] is False, rcpt


def test_r36_sol_r35_generic_prelaunch_failure_after_deadline(tmp_path: Path):
    """sol r35 #3: a generic AGY prelaunch exception (e.g. missing launcher) observed after deadline
    must exit 124 with timedOut=true and processEnded=false."""
    missing = tmp_path / "does_not_exist_agy.cmd"
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir()
    invoke_copy = _prepare_invoke_lane(tmp_path, missing)
    patched = invoke_copy.read_text(encoding="utf-8")
    lookup_needle = "    if (-not (Test-Path -LiteralPath $exe)) { throw \"launcher missing: $exe\" }"
    assert lookup_needle in patched
    patched = patched.replace(
        lookup_needle,
        "    $deadlineQpc = [System.Diagnostics.Stopwatch]::GetTimestamp() - [long](0.05 * [System.Diagnostics.Stopwatch]::Frequency)\n"
        + lookup_needle,
        1,
    )
    invoke_copy.write_text(patched, encoding="utf-8")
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
            "-NoWorktreeSweep",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 124, proc.stdout + proc.stderr
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["timedOut"] is True, rcpt
    assert rcpt["processEnded"] is False, rcpt
    assert rcpt["state"] != "complete", rcpt
    assert rcpt["complete"] is False, rcpt


def test_r38_sol_r37_prompt_count_expiry_skips_verdict_and_scan(tmp_path: Path):
    """sol r37 #1: if Get-LaneCodePointCount consumes remaining budget, Test-PromptDemandsVerdict and
    Get-LaneWorkEvidence must never start, and the run must exit 124 with timedOut=true."""
    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", '{"verdict":"APPROVE"}')
    sentinel = tmp_path / "post_count_called.txt"
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir()
    invoke_copy = _prepare_invoke_lane(tmp_path, fake)
    patched = invoke_copy.read_text(encoding="utf-8")
    sentinel_ps = str(sentinel).replace("'", "''")
    needle = "$promptChars = Get-LaneCodePointCount -Text ([string]$Prompt)"
    assert needle in patched
    patched = patched.replace(
        needle,
        "$deadlineQpc = [System.Diagnostics.Stopwatch]::GetTimestamp() + [long](0.04 * [System.Diagnostics.Stopwatch]::Frequency); "
        + needle + "; Start-Sleep -Milliseconds 120",
        1,
    )
    patched = patched.replace(
        "$requireVerdict = Test-PromptDemandsVerdict -Prompt $Prompt",
        f"[IO.File]::WriteAllText('{sentinel_ps}', 'scan'); $requireVerdict = Test-PromptDemandsVerdict -Prompt $Prompt",
        1,
    )
    patched = patched.replace(
        "$preAgyWorkEvidence = Get-LaneWorkEvidence -Engine 'agy'",
        f"[IO.File]::WriteAllText('{sentinel_ps}', 'ev'); $preAgyWorkEvidence = Get-LaneWorkEvidence -Engine 'agy'",
        1,
    )
    invoke_copy.write_text(patched, encoding="utf-8")
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(invoke_copy),
            "-Lane", "helium",
            "-Prompt", 'Return {"verdict":"APPROVE"}',
            "-WorkDir", str(REPO_ROOT),
            "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1",
            "-TimeoutSec", "30",
            "-NoWorktreeSweep",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 124, proc.stdout + proc.stderr
    assert not sentinel.exists(), f"verdict scan/validation ran after char-count expiry: {sentinel.read_text(encoding='utf-8')}"
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["timedOut"] is True and rcpt["state"] != "complete" and rcpt["complete"] is False, rcpt


def test_r38_sol_r37_stdin_write_resamples_deadline_after_send(tmp_path: Path):
    """sol r37 #2 (plus WriteAsync/FlushAsync class sweep): re-sample remaining time after async send returns
    before calling Task.Wait so an expired send throws timeout immediately without granting a stale allowance."""
    src = Path(INVOKE_LANE).read_text(encoding="utf-8")
    assert "$writeWaitMs = [math]::Floor((Get-AgyRemainingMs $deadlineQpc))" in src
    assert "writeTask = openedStream.WriteAsync(bytes, 0, bytes.Length, token);\n                remWriteMs = RemainingMs(deadlineQpc);" in src
    assert "flushTask = openedStream.FlushAsync(token);\n                remFlushMs = RemainingMs(deadlineQpc);" in src

    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "OK")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir()
    invoke_copy = _prepare_invoke_lane(tmp_path, fake)
    patched = invoke_copy.read_text(encoding="utf-8")
    send_needle = "    $writeTask = $proc.StandardInput.WriteLineAsync($frameLine)\n"
    assert send_needle in patched
    patched = patched.replace(
        send_needle,
        "    $deadlineQpc = [System.Diagnostics.Stopwatch]::GetTimestamp() + [long](0.08 * [System.Diagnostics.Stopwatch]::Frequency)\n"
        + send_needle
        + "    Start-Sleep -Milliseconds 140\n",
        1,
    )
    invoke_copy.write_text(patched, encoding="utf-8")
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
            "-NoWorktreeSweep",
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 124, proc.stdout + proc.stderr
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["timedOut"] is True and rcpt["state"] != "complete" and rcpt["complete"] is False, rcpt


def test_r39_sol_r38_refusal_and_response_stages_skip_after_deadline(tmp_path: Path):
    """sol r38 #1: re-check deadline after reason normalization before refusal classification,
    and between substance scan, reason normalization, and final answer write."""
    # Case A: expiry during pre-refusal reason normalization skips Get-ProviderRefusal.
    case_a = tmp_path / "case_a"
    case_a.mkdir()
    fake_a = _make_fake_agy(case_a, "gemini-helium-high", "SUCCESS", "OK")
    run_a = case_a / "run"
    board_a = case_a / "board"
    board_a.mkdir()
    inv_a = _prepare_invoke_lane(case_a, fake_a)
    sentinel_a = case_a / "refusal_called.txt"
    sentinel_a_ps = str(sentinel_a).replace("'", "''")
    src_a = inv_a.read_text(encoding="utf-8")
    norm_a = "$agyPreReasonNorm = Get-LaneBlankTrimmed -Text $agyParsed.Reason"
    assert norm_a in src_a
    src_a = src_a.replace(
        norm_a,
        "$deadlineQpc = [System.Diagnostics.Stopwatch]::GetTimestamp() + [long](0.02 * [System.Diagnostics.Stopwatch]::Frequency); "
        + norm_a + "; Start-Sleep -Milliseconds 80",
        1,
    )
    ref_call = "Get-ProviderRefusal -Text $stderrText -Answer $refusalAnswer -Engine $cfg.engine -Prompt $Prompt"
    assert ref_call in src_a
    src_a = src_a.replace(
        ref_call,
        f"$([IO.File]::WriteAllText('{sentinel_a_ps}', 'called'); {ref_call})",
        1,
    )
    inv_a.write_text(src_a, encoding="utf-8")
    env_a = os.environ.copy()
    env_a["MLV_BOARD_ROOT"] = str(board_a)
    proc_a = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(inv_a),
            "-Lane", "helium", "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_a),
            "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
        ],
        env=env_a, capture_output=True, text=True, timeout=30,
    )
    assert proc_a.returncode == 124, proc_a.stdout + proc_a.stderr
    assert not sentinel_a.exists(), "Get-ProviderRefusal ran after deadline expired during reason normalization"
    rcpt_a = json.loads((run_a / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt_a["timedOut"] is True and rcpt_a["complete"] is False, rcpt_a

    # Case B: expiry during substance scan skips response-stage reason normalization.
    case_b = tmp_path / "case_b"
    case_b.mkdir()
    fake_b = _make_fake_agy(case_b, "gemini-helium-high", "SUCCESS", "OK")
    run_b = case_b / "run"
    board_b = case_b / "board"
    board_b.mkdir()
    inv_b = _prepare_invoke_lane(case_b, fake_b)
    sentinel_b = case_b / "reason_norm_called.txt"
    sentinel_b_ps = str(sentinel_b).replace("'", "''")
    src_b = inv_b.read_text(encoding="utf-8")
    sub_b = "$agyResponseBlank = (-not (Test-LaneAnswerHasSubstance -Answer $agyResponse))"
    assert sub_b in src_b
    src_b = src_b.replace(
        sub_b,
        "$deadlineQpc = [System.Diagnostics.Stopwatch]::GetTimestamp() + [long](0.02 * [System.Diagnostics.Stopwatch]::Frequency); "
        + sub_b + "; Start-Sleep -Milliseconds 80",
        1,
    )
    norm_b = "$agyReasonNorm = Get-LaneBlankTrimmed -Text $agyReason"
    assert norm_b in src_b
    src_b = src_b.replace(
        norm_b,
        f"[IO.File]::WriteAllText('{sentinel_b_ps}', 'called'); {norm_b}",
        1,
    )
    inv_b.write_text(src_b, encoding="utf-8")
    env_b = os.environ.copy()
    env_b["MLV_BOARD_ROOT"] = str(board_b)
    proc_b = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(inv_b),
            "-Lane", "helium", "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_b),
            "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
        ],
        env=env_b, capture_output=True, text=True, timeout=30,
    )
    assert proc_b.returncode == 124, proc_b.stdout + proc_b.stderr
    assert not sentinel_b.exists(), "response-stage Get-LaneBlankTrimmed ran after substance-scan expiry"
    assert not (run_b / "helium-001.last.txt").exists(), "final-answer write ran after substance-scan timeout"
    rcpt_b = json.loads((run_b / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt_b["timedOut"] is True and rcpt_b["complete"] is False and rcpt_b["outputBytes"] == 0, rcpt_b

    # Case C: 0 ms remaining right before final-answer write skips Write-Utf8NoBom completely.
    case_c = tmp_path / "case_c"
    case_c.mkdir()
    fake_c = _make_fake_agy(case_c, "gemini-helium-high", "SUCCESS", "OK")
    run_c = case_c / "run"
    board_c = case_c / "board"
    board_c.mkdir()
    inv_c = _prepare_invoke_lane(case_c, fake_c)
    src_c = inv_c.read_text(encoding="utf-8")
    final_guard = "    if (-not $timedOut -and (Get-AgyRemainingMs $deadlineQpc) -le 0) {\n        $timedOut = $true; $exitCode = -1; $providerRefusal = $null; $ResolvedModel = 'unknown'\n    }\n    # PR1145 r40 (sol r39 #1):"
    assert final_guard in src_c
    src_c = src_c.replace(
        final_guard,
        "    $deadlineQpc = [System.Diagnostics.Stopwatch]::GetTimestamp()\n" + final_guard,
        1,
    )
    inv_c.write_text(src_c, encoding="utf-8")
    env_c = os.environ.copy()
    env_c["MLV_BOARD_ROOT"] = str(board_c)
    proc_c = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(inv_c),
            "-Lane", "helium", "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_c),
            "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
        ],
        env=env_c, capture_output=True, text=True, timeout=30,
    )
    assert proc_c.returncode == 124, proc_c.stdout + proc_c.stderr
    assert not (run_c / "helium-001.last.txt").exists(), "final-answer write ran with 0 ms remaining"
    rcpt_c = json.loads((run_c / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt_c["timedOut"] is True and rcpt_c["complete"] is False and rcpt_c["outputBytes"] == 0, rcpt_c


def test_r39_sol_r38_marker_read_failure_and_unbound_marker_preserve_exit_127(tmp_path: Path):
    """sol r38 #2: unreadable or unbound marker files must not turn observed child exit 127
    into a no-child receipt (-999 / processEnded=false); only nonce-bound agy-start-failed does."""
    def _exit127_fake(root: Path) -> Path:
        script = root / "fake_agy_127.py"
        script.write_text("import sys\nsys.stdin.read()\nsys.exit(127)\n", encoding="utf-8")
        cmd = root / "fake_agy_127.cmd"
        cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
        return cmd

    def _run_case(name: str, hook_ps: str) -> tuple[subprocess.CompletedProcess[str], dict]:
        d = tmp_path / name
        d.mkdir()
        run_d = d / "run"
        board_d = d / "board"
        board_d.mkdir()
        inv = _prepare_invoke_lane(d, _exit127_fake(d))
        src = inv.read_text(encoding="utf-8")
        needle = "if ($null -ne $agyHost -and $exitCode -eq 127) {"
        assert needle in src
        inv.write_text(src.replace(needle, hook_ps + "\n" + needle, 1), encoding="utf-8")
        env = os.environ.copy()
        env["MLV_BOARD_ROOT"] = str(board_d)
        proc = subprocess.run(
            [
                "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                "-File", str(inv),
                "-Lane", "helium", "-Prompt", "Reply OK",
                "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_d),
                "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
            ],
            env=env, capture_output=True, text=True, timeout=30,
        )
        rcpt = json.loads((run_d / "helium-001.receipt.json").read_text(encoding="utf-8"))
        return proc, rcpt

    # Case A: unbound marker text without current-run nonce.
    proc_a, rcpt_a = _run_case(
        "unbound",
        "[IO.File]::WriteAllText($agyHost.FailurePath, 'agy-start-failed: fixture', [Text.UTF8Encoding]::new($false))",
    )
    assert proc_a.returncode == 127, proc_a.stdout + proc_a.stderr
    assert rcpt_a["exitCode"] == 127 and rcpt_a["processEnded"] is True, rcpt_a
    assert "agy-host-failure-unbound:" in str(rcpt_a.get("failure", "")), rcpt_a

    # Case B: unreadable marker (exclusive sharing violation lock held during read).
    proc_b, rcpt_b = _run_case(
        "unreadable",
        "[IO.File]::WriteAllText($agyHost.FailurePath, 'agy-start-failed: locked', [Text.UTF8Encoding]::new($false)); "
        "$markerLock = [IO.File]::Open($agyHost.FailurePath, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)",
    )
    assert proc_b.returncode == 127, proc_b.stdout + proc_b.stderr
    assert rcpt_b["exitCode"] == 127 and rcpt_b["processEnded"] is True, rcpt_b
    assert "agy-host-failure-unreadable:" in str(rcpt_b.get("failure", "")), rcpt_b

    # Case C: nonce-bound agy-start-failed marker still maps to -999 / processEnded=false.
    proc_c, rcpt_c = _run_case(
        "bound_start_failed",
        "[IO.File]::WriteAllText($agyHost.FailurePath, \"[mlv-agy-host:$($agyHost.Nonce)] agy-start-failed: real host error\", [Text.UTF8Encoding]::new($false))",
    )
    assert proc_c.returncode != 0
    assert rcpt_c["exitCode"] == -999 and rcpt_c["processEnded"] is False, rcpt_c
    assert "agy-start-failed: real host error" in str(rcpt_c.get("failure", "")), rcpt_c

    # Case D (sol r39 LR-01): unsupported host kind under current-run nonce in marker and stderr preserves exit 127.
    proc_d, rcpt_d = _run_case(
        "unsupported_kind_marker",
        "[IO.File]::WriteAllText($agyHost.FailurePath, \"[mlv-agy-host:$($agyHost.Nonce)] agy-provider-refused: fixture\", [Text.UTF8Encoding]::new($false)); "
        "$stderrText = \"[mlv-agy-host:$($agyHost.Nonce)] agy-provider-refused: fixture\"",
    )
    assert proc_d.returncode == 127, proc_d.stdout + proc_d.stderr
    assert rcpt_d["exitCode"] == 127 and rcpt_d["processEnded"] is True, rcpt_d
    assert "agy-host-failure-unbound:" in str(rcpt_d.get("failure", "")), rcpt_d

    # Case E: unsupported host kind on stderr only (no marker) preserves exit 127 with no host attribution.
    proc_e, rcpt_e = _run_case(
        "unsupported_kind_stderr",
        "$stderrText = \"[mlv-agy-host:$($agyHost.Nonce)] agy-provider-refused: fixture\"",
    )
    assert proc_e.returncode == 127, proc_e.stdout + proc_e.stderr
    assert rcpt_e["exitCode"] == 127 and rcpt_e["processEnded"] is True, rcpt_e
    assert "agy-provider-refused" not in str(rcpt_e.get("failure", "")), rcpt_e

    # Case F: mismatched nonce with agy-start-failed preserves exit 127.
    proc_f, rcpt_f = _run_case(
        "mismatched_nonce",
        "$wrongNonce = '0' * 32; if ($wrongNonce -eq $agyHost.Nonce) { $wrongNonce = '1' * 32 }; "
        "[IO.File]::WriteAllText($agyHost.FailurePath, \"[mlv-agy-host:$wrongNonce] agy-start-failed: wrong run\", [Text.UTF8Encoding]::new($false))",
    )
    assert proc_f.returncode == 127, proc_f.stdout + proc_f.stderr
    assert rcpt_f["exitCode"] == 127 and rcpt_f["processEnded"] is True, rcpt_f
    assert "agy-host-failure-unbound:" in str(rcpt_f.get("failure", "")), rcpt_f


def test_r41_sol_r40_last_write_failure_clears_output_metadata(tmp_path: Path):
    """sol r40 #1 + luna r95 A1: if saving .last.txt throws (even after writing partial bytes),
    partial .last.txt is removed and receipt metadata reports 0 bytes and empty-string sha256."""
    import hashlib

    fake = _make_fake_agy(tmp_path, "gemini-helium-high", "SUCCESS", "OK")
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir()
    inv = _prepare_invoke_lane(tmp_path, fake)
    src = inv.read_text(encoding="utf-8")
    needle = "    # PR1145 r40 (sol r39 #1):"
    assert needle in src
    stub = (
        "    function Write-Utf8NoBomAtomic([string]$Path, [string]$Content, [long]$DeadlineQpc = 0) {\n"
        "        if ($Path -eq $lastPath) {\n"
        "            [System.IO.File]::WriteAllText($Path, 'partial', [System.Text.UTF8Encoding]::new($false))\n"
        "            throw [System.IO.IOException]::new('simulated last-file write denial')\n"
        "        }\n"
        "        Write-Utf8NoBom $Path $Content\n"
        "    }\n"
    )
    inv.write_text(src.replace(needle, stub + needle, 1), encoding="utf-8")
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(inv),
            "-Lane", "helium", "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
        ],
        env=env, capture_output=True, text=True, timeout=30,
    )
    assert proc.returncode != 0, proc.stdout + proc.stderr
    assert not (run_dir / "helium-001.last.txt").exists()
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "failed" and rcpt["complete"] is False, rcpt
    assert rcpt["resolvedModel"] == "unknown", rcpt
    assert rcpt["outputBytes"] == 0, rcpt
    assert rcpt["outputSha256"].lower() == hashlib.sha256(b"").hexdigest(), rcpt
    assert "simulated last-file write denial" in str(rcpt.get("failure", "")), rcpt


def test_r45_timeout_during_final_write_clears_provider_refusal(tmp_path: Path):
    """sol r44 / fable r44: TimeoutException raised during Write-Utf8NoBomAtomic at agy final-answer
    write must clear $providerRefusal and set resolvedModel=unknown, exiting 124 with timedOut=true."""
    fake = tmp_path / "fake_agy_refusal_timeout.cmd"
    fake.write_text(
        "@echo off\r\n"
        "echo ERROR: HTTP 429 1>&2\r\n"
        "exit /b 1\r\n",
        encoding="utf-8",
    )
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir()
    inv = _prepare_invoke_lane(tmp_path, fake)
    src = inv.read_text(encoding="utf-8")
    needle = "    # PR1145 r40 (sol r39 #1):"
    assert needle in src
    stub = (
        "    function Write-Utf8NoBomAtomic([string]$Path, [string]$Content, [long]$DeadlineQpc = 0) {\n"
        "        if ($Path -eq $lastPath) {\n"
        "            throw [System.TimeoutException]::new('simulated agy final-answer write deadline')\n"
        "        }\n"
        "        Write-Utf8NoBom $Path $Content\n"
        "    }\n"
    )
    inv.write_text(src.replace(needle, stub + needle, 1), encoding="utf-8")
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(inv),
            "-Lane", "helium", "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
        ],
        env=env, capture_output=True, text=True, timeout=30,
    )
    assert proc.returncode == 124, proc.stdout + proc.stderr
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["timedOut"] is True, rcpt
    assert rcpt.get("providerRefusal") is None, rcpt
    assert rcpt["resolvedModel"] == "unknown", rcpt
    assert rcpt["state"] != "refused", rcpt


def test_r53_agy_timeout_reason_overrides_prior_stderr_rate_limit(tmp_path: Path):
    """sol r52 B1: a valid AGY result with finished_reason=timeout must classify as agy-timeout
    (exit 3, providerRefusal=null) even when stderr contains an earlier ERROR: upstream returned 429; retrying."""
    fake = tmp_path / "fake_agy_timeout_after_429.cmd"
    fake.write_text(
        "@echo off\r\n"
        'echo {"event":"init","init":{"model":"gemini-helium-high"}}\r\n'
        'echo {"event":"result","result":{"status":"SUCCESS","response":"partial","finished_reason":"timeout","num_turns":1,"usage":{"output_tokens":42,"cache_read_tokens":0}}}\r\n'
        "echo ERROR: upstream returned 429; retrying 1>&2\r\n"
        "exit /b 0\r\n",
        encoding="utf-8",
    )
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir()
    inv = _prepare_invoke_lane(tmp_path, fake)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(inv),
            "-Lane", "helium", "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
        ],
        env=env, capture_output=True, text=True, timeout=30,
    )
    assert proc.returncode == 3, proc.stdout + proc.stderr
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "failed", rcpt
    assert rcpt.get("failure") == "agy-timeout", rcpt
    assert rcpt.get("providerRefusal") is None, rcpt
    assert rcpt["resolvedModel"] == "unknown", rcpt


def test_r54_malformed_stdout_cannot_override_provider_refusal(tmp_path: Path):
    """sol r53 B1: a malformed JSON line after a timeout result must NOT override
    a stderr provider-rate-limit refusal (expected exit 125, state=refused)."""
    fake = tmp_path / "fake_agy_timeout_then_malformed.cmd"
    fake.write_text(
        "@echo off\r\n"
        'echo {"event":"init","init":{"model":"gemini-helium-high"}}\r\n'
        'echo {"event":"result","result":{"status":"SUCCESS","response":"partial","finished_reason":"timeout","num_turns":1,"usage":{"output_tokens":42,"cache_read_tokens":0}}}\r\n'
        'echo {"event":"result","bad":}\r\n'
        "echo ERROR: HTTP 429 1>&2\r\n"
        "exit /b 0\r\n",
        encoding="utf-8",
    )
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir()
    inv = _prepare_invoke_lane(tmp_path, fake)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(inv),
            "-Lane", "helium", "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
        ],
        env=env, capture_output=True, text=True, timeout=30,
    )
    assert proc.returncode == 125, proc.stdout + proc.stderr
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "refused", rcpt
    assert (rcpt.get("providerRefusal") or {}).get("kind") == "provider-rate-limit", rcpt
    assert rcpt["resolvedModel"] == "unknown", rcpt


def test_r55_wrong_type_status_cannot_override_provider_refusal(tmp_path: Path):
    """sol r54 B1: status:null or status:["SUCCESS"] with finished_reason=timeout must NOT
    override a stderr provider-rate-limit refusal (expected exit 125, state=refused)."""
    for label, status_json in (("null", "null"), ("array", '["SUCCESS"]')):
        sub = tmp_path / label
        sub.mkdir()
        fake = sub / "fake_agy_bad_status.cmd"
        fake.write_text(
            "@echo off\r\n"
            'echo {"event":"init","init":{"model":"gemini-helium-high"}}\r\n'
            f'echo {{"event":"result","result":{{"status":{status_json},"response":"partial","finished_reason":"timeout"}}}}\r\n'
            "echo ERROR: HTTP 429 1>&2\r\n"
            "exit /b 0\r\n",
            encoding="utf-8",
        )
        run_dir = sub / "run"
        board_dir = sub / "board"
        board_dir.mkdir()
        inv = _prepare_invoke_lane(sub, fake)
        env = os.environ.copy()
        env["MLV_BOARD_ROOT"] = str(board_dir)
        proc = subprocess.run(
            [
                "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                "-File", str(inv),
                "-Lane", "helium", "-Prompt", "Reply OK",
                "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_dir),
                "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
            ],
            env=env, capture_output=True, text=True, timeout=30,
        )
        assert proc.returncode == 125, f"{label}: {proc.stdout}{proc.stderr}"
        rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
        assert rcpt["state"] == "refused", (label, rcpt)
        assert (rcpt.get("providerRefusal") or {}).get("kind") == "provider-rate-limit", (label, rcpt)
        assert rcpt["resolvedModel"] == "unknown", (label, rcpt)


def test_r55_malformed_stdout_visible_when_no_refusal_and_timeout_reason(tmp_path: Path):
    """sol r54 B2: with empty stderr, a malformed JSON line after a timeout result must report
    failure=agy-malformed-json instead of being masked by agy-timeout."""
    fake = tmp_path / "fake_agy_timeout_then_malformed_no_stderr.cmd"
    fake.write_text(
        "@echo off\r\n"
        'echo {"event":"init","init":{"model":"gemini-helium-high"}}\r\n'
        'echo {"event":"result","result":{"status":"SUCCESS","response":"partial","finished_reason":"timeout","num_turns":1,"usage":{"output_tokens":42,"cache_read_tokens":0}}}\r\n'
        'echo {"event":"result","bad":}\r\n'
        "exit /b 0\r\n",
        encoding="utf-8",
    )
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir()
    inv = _prepare_invoke_lane(tmp_path, fake)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(inv),
            "-Lane", "helium", "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
        ],
        env=env, capture_output=True, text=True, timeout=30,
    )
    assert proc.returncode != 0, proc.stdout + proc.stderr
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "failed", rcpt
    assert rcpt.get("failure") == "agy-malformed-json", rcpt


def test_r56_nonzero_exit_cannot_override_provider_refusal(tmp_path: Path):
    """sol r55 B1: a nonzero AGY child exit with finished_reason=timeout must NOT
    override a stderr provider-rate-limit refusal (expected exit 125, state=refused)."""
    fake = tmp_path / "fake_agy_timeout_exit1_429.cmd"
    fake.write_text(
        "@echo off\r\n"
        'echo {"event":"init","init":{"model":"gemini-helium-high"}}\r\n'
        'echo {"event":"result","result":{"status":"SUCCESS","response":"partial","finished_reason":"timeout","num_turns":1,"usage":{"output_tokens":42,"cache_read_tokens":0}}}\r\n'
        "echo ERROR: HTTP 429 1>&2\r\n"
        "exit /b 1\r\n",
        encoding="utf-8",
    )
    run_dir = tmp_path / "run"
    board_dir = tmp_path / "board"
    board_dir.mkdir()
    inv = _prepare_invoke_lane(tmp_path, fake)
    env = os.environ.copy()
    env["MLV_BOARD_ROOT"] = str(board_dir)
    proc = subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(inv),
            "-Lane", "helium", "-Prompt", "Reply OK",
            "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_dir),
            "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
        ],
        env=env, capture_output=True, text=True, timeout=30,
    )
    assert proc.returncode == 125, proc.stdout + proc.stderr
    rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
    assert rcpt["state"] == "refused", rcpt
    assert (rcpt.get("providerRefusal") or {}).get("kind") == "provider-rate-limit", rcpt
    assert rcpt["resolvedModel"] == "unknown", rcpt


def test_r57_nonsuccess_status_precedes_timeout_and_error_reason(tmp_path: Path):
    """sol r56 LR-01: with no provider refusal, non-success status (including
    lowercase 'success') must classify as agy-status-<status> ahead of
    agy-timeout / agy-error."""
    for status, reason in (("ERROR", "timeout"), ("ERROR", "error"), ("success", "timeout")):
        sub = tmp_path / f"{status}_{reason}"
        sub.mkdir()
        fake = sub / f"fake_agy_{status}_{reason}.cmd"
        fake.write_text(
            "@echo off\r\n"
            'echo {"event":"init","init":{"model":"gemini-helium-high"}}\r\n'
            f'echo {{"event":"result","result":{{"status":"{status}","response":"partial","finished_reason":"{reason}","num_turns":1,"usage":{{"output_tokens":42,"cache_read_tokens":0}}}}}}\r\n'
            "exit /b 0\r\n",
            encoding="utf-8",
        )
        run_dir = sub / "run"
        board_dir = sub / "board"
        board_dir.mkdir()
        inv = _prepare_invoke_lane(sub, fake)
        env = os.environ.copy()
        env["MLV_BOARD_ROOT"] = str(board_dir)
        proc = subprocess.run(
            [
                "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                "-File", str(inv),
                "-Lane", "helium", "-Prompt", "Reply OK",
                "-WorkDir", str(REPO_ROOT), "-RunDir", str(run_dir),
                "-Card", "GEMINI-LANE-TEST-1", "-TimeoutSec", "30", "-NoWorktreeSweep",
            ],
            env=env, capture_output=True, text=True, timeout=30,
        )
        assert proc.returncode == 3, proc.stdout + proc.stderr
        rcpt = json.loads((run_dir / "helium-001.receipt.json").read_text(encoding="utf-8"))
        assert rcpt["state"] == "failed", rcpt
        assert rcpt.get("failure") == f"agy-status-{status}", rcpt
