"""Unit tests for Gemini (agy) lane integration in tools/coordination/Invoke-Lane.ps1."""

import json
import os
import subprocess
import sys
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
INVOKE_LANE = REPO_ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"


def _make_fake_agy(tmp_path: Path, init_model: str, status: str, response: str, finished_reason: str = "") -> Path:
    script = tmp_path / "fake_agy.py"
    script.write_text(
        "import json, sys\n"
        "raw = sys.stdin.read()\n"
        "msg = json.loads(raw)\n"
        "assert msg.get('event') == 'user'\n"
        "assert msg.get('message', {}).get('role') == 'user'\n"
        f"print(json.dumps({{'event': 'init', 'init': {{'model': {init_model!r}}}}}))\n"
        f"res = {{'status': {status!r}, 'response': {response!r}, 'num_turns': 1, 'usage': {{'output_tokens': 42, 'cache_read_tokens': 0}}}}\n"
        f"if {finished_reason!r}:\n"
        f"    res['finished_reason'] = {finished_reason!r}\n"
        "print(json.dumps({'event': 'result', 'result': res}))\n",
        encoding="utf-8",
    )
    cmd = tmp_path / "fake_agy.cmd"
    cmd.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
    return cmd


def _run_lane(tmp_path: Path, fake_agy: Path, lane: str = "hydrogen") -> dict:
    run_dir = tmp_path / "run"
    env = os.environ.copy()
    env["MLV_LANE_AGY_EXE"] = str(fake_agy)
    subprocess.run(
        [
            "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(INVOKE_LANE),
            "-Lane", lane,
            "-Prompt", "Reply OK",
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
    fake = _make_fake_agy(tmp_path, "gemini-4-hydrogen-high", "SUCCESS", "HYDROGEN_OK")
    rcpt = _run_lane(tmp_path, fake, lane="hydrogen")
    assert rcpt["state"] == "complete"
    assert rcpt["complete"] is True
    assert rcpt["exitCode"] == 0
    assert rcpt["requestedModel"] == "gemini-4-hydrogen-high"
    assert rcpt["resolvedModel"] == "gemini-4-hydrogen-high"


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
    fake = _make_fake_agy(tmp_path, "gemini-4-hydrogen-high", "SUCCESS", "partial", finished_reason="timeout")
    rcpt = _run_lane(tmp_path, fake, lane="hydrogen")
    assert rcpt["state"] != "complete"
    assert rcpt["complete"] is False
    assert rcpt["resolvedModel"] == "unknown"
    assert rcpt["exitCode"] != 0
    assert rcpt.get("failure") == "agy-timeout"
