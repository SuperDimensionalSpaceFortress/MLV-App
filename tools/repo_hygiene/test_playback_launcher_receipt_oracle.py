"""PLAYBACK-CLIP-LENGTH-ENFORCE-3 round 2 -- the CLASS test for "no tracked tool or app path can end an evidence Play,
or report a normal result, having consumed < 20 s of source footage without the result being INVALID".

Round 1 closed the app (it counts source frames and every automation stop waits for them) and the runner / job
(exit 43 / 29 on the summary). Round 2 found the launchers that start the app for an evidence Play themselves and
trusted something else: validate-visible-playback.ps1 killed the app on its own wall clock (SettleMs + Captures x
IntervalMs, ~14 s) and read nothing; capture-reference-frame.ps1 and run-release-playback-profile.ps1 trusted the exit
code alone, so a binary that predates ENFORCE-3 passed them after a wall-clock hold. This file pins:

  1. the receipt oracle functions (gui-smoke-length-gate.ps1) -- EXECUTED on the app's real summary format, a profile
     receipt and a log directory: a short count, a missing summary, a build that predates ENFORCE-3, a wrap, an fps
     override, a launcher kill and a non-zero exit are all INVALID (exit 43);
  2. each direct launcher, EXECUTED against a fake app that writes a chosen summary and exits with a chosen code, and
     MUTATION-TESTED (take the oracle out of the launcher and the scenario that proved it must change);
  3. the static scan: every script that can make the app play carries the oracle unless it is on an explicit,
     reasoned exemption list; a script that kills the app must pass the kill into the verdict; and the counter /
     requirement WRITE PINS and the settings factory (app_play_scan.py) go red on deliberately broken sources;
  4. parity between the C++ safety-budget constants and the PowerShell mirror, and the docs.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from tools.repo_hygiene.app_play_scan import (
    PINNED_COUNTER_READS,
    PINNED_COUNTER_WRITES,
    PLAY_SOURCES,
    find_raw_app_settings,
    scan_app_play_sources,
)
from tools.repo_hygiene.synthetic_mlv import MLV_EXTENSION, write_synthetic_mlv
from tools.repo_hygiene.test_playback_clip_length_gate import (
    GATE,
    PLAYBACK_LAUNCH_ALLOWLIST,
    PROFILING,
    PWSH,
    ROOT,
    RUN_NONCE,
    _launches_play,
    _pwsh,
    _q,
    _strip_comments,
    _summary_line,
    _tool_files,
    requires_pwsh,
)

CAPTURE = PROFILING / "capture-reference-frame.ps1"
PROFILE_WRAPPER = PROFILING / "run-release-playback-profile.ps1"
VISIBLE = PROFILING / "validate-visible-playback.ps1"
RUNNER = PROFILING / "run-release-gui-smoke.ps1"
OFFSCREEN = PROFILING / "test-app-play-gate-offscreen.ps1"
HEADER = ROOT / "platform" / "qt" / "PlaybackFrameRange.h"
DOC = ROOT / "docs" / "playback-clip-length-rule.md"

EXIT_INVALID = 43
requires_windows = unittest.skipUnless(os.name == "nt", "the filmstrip launcher drives Win32 window capture")

# CrashForensics.cpp uses [INFO] with a UTC timestamp and hexadecimal thread id.
APP_LOG_PREFIX = "[2026-11-20T00:00:00.000Z] [INFO] [0x1] "
FORTY_SECONDS_AT_23976 = 960 + 24
GOOD_FIELDS = dict(wrapped=0, wrap_count=0, total_frames=FORTY_SECONDS_AT_23976, clip_seconds=41.04, presented_frames=900,
                   source_advanced=480, required_source_frames=480, native_fps=23.976, pace_fps=23.976, fps_override=0)
SOURCE_KEYS = ("source_advanced", "required_source_frames", "native_fps", "pace_fps", "fps_override", "source_start_frame")


def _good_line(**overrides: object) -> str:
    return _summary_line(**{**GOOD_FIELDS, **overrides})


def _pre_enforce_3_line() -> str:
    """A summary from a build that predates ENFORCE-3: everything else, none of the source-frame fields."""
    line = _good_line()
    for key in SOURCE_KEYS:
        line = re.sub(rf"\b{key}=\S+", "", line)
    return line


def _oracle(summary_line: str | None, *, exit_code: object = 0, killed: bool = False, message: str = "",
            gate: Path = GATE, window: float = 25.0, nonce: str | None = RUN_NONCE) -> dict:
    """Runs Get-GuiSmokeEvidencePlayVerdict on a parsed summary line (None = the app wrote none). `nonce` is the run nonce
    THIS run generated (None = the launcher bound none, which must be INVALID)."""
    summary = "$null" if summary_line is None else f"(Convert-PlaybackLogLineToObject {_q(summary_line)})"
    code = "$null" if exit_code is None else str(int(exit_code))
    nonce_argument = "" if nonce is None else f"-ExpectedRunNonce {_q(nonce)} "
    proc = _pwsh(
        f". {_q(gate)}; Get-GuiSmokeEvidencePlayVerdict -Summary {summary} -ExitCode {code} {nonce_argument}"
        f"-KilledByLauncher ${'true' if killed else 'false'} -WindowSeconds {window} -AppMessage {_q(message)} "
        "| Select-Object invalid, failures, exitCode | ConvertTo-Json -Compress -Depth 4")
    assert proc.returncode == 0, proc.stdout + proc.stderr
    return json.loads(proc.stdout)


@requires_pwsh
class ReceiptOracleFunctionTests(unittest.TestCase):
    """1. The oracle, executed."""

    def test_a_run_that_consumed_its_source_frames_at_native_pace_is_valid(self) -> None:
        verdict = _oracle(_good_line())
        self.assertFalse(verdict["invalid"], verdict)

    def test_every_way_to_report_a_normal_result_on_less_footage_is_invalid_exit_43(self) -> None:
        cases = {
            "239 of 480 source frames (a ~10 s Play)": (_good_line(source_advanced=239), 0, False, "INVALID_SOURCE_FRAMES"),
            "no playback_smoke.summary at all": (None, 0, False, "INVALID_SOURCE_FRAMES"),
            "a build that predates ENFORCE-3": (_pre_enforce_3_line(), 0, False, "INVALID_SOURCE_FRAMES"),
            "required_source_frames unknown (0)": (_good_line(required_source_frames=0), 0, False, "INVALID_SOURCE_FRAMES"),
            "the timeline wrapped": (_good_line(wrapped=1, wrap_count=2), 0, False, "INVALID_LOOPED"),
            "a persisted fps override paced the run": (_good_line(fps_override=1), 0, False, "INVALID_SOURCE_FRAMES"),
            "the engine paced at half the clip's fps": (_good_line(pace_fps=11.988), 0, False, "INVALID_SOURCE_FRAMES"),
            "the launcher had to kill the app": (_good_line(), 0, True, "PLAY_SAFETY_TIMEOUT"),
            "the app never reported an exit code": (_good_line(), None, False, "PLAY_NOT_FINISHED"),
            "the app exited 14 (typed refusal)": (_good_line(), 14, False, "APP_EXIT_NONZERO"),
        }
        for name, (line, exit_code, killed, token) in cases.items():
            with self.subTest(name):
                verdict = _oracle(line, exit_code=exit_code, killed=killed)
                self.assertTrue(verdict["invalid"], verdict)
                self.assertEqual(verdict["exitCode"], EXIT_INVALID)
                self.assertIn(token, json.dumps(verdict["failures"]))

    def test_hfr_evidence_needs_ten_seconds_of_source_frames_and_every_other_clip_twenty(self) -> None:
        # PLAYBACK-CLIP-LENGTH-HFR-10S-1 (owner amendment 2026-10-15): "Amend rule so that hfr 60fps clips are allowed to be 10 seconds".
        hfr = dict(total_frames=720, clip_seconds=12.012, presented_frames=600, native_fps=59.94, pace_fps=59.94)
        self.assertFalse(_oracle(_good_line(**hfr, source_advanced=600, required_source_frames=600), window=10)["invalid"])   # 59.94 10 s
        fifty = dict(total_frames=600, clip_seconds=12.0, presented_frames=500, native_fps=50.0, pace_fps=50.0)
        self.assertFalse(_oracle(_good_line(**fifty, source_advanced=500, required_source_frames=500), window=10)["invalid"])  # 50 fps 10 s
        refused = {
            "59.94 fps admitted for 9.9 s": (_good_line(**hfr, source_advanced=594, required_source_frames=594), "INVALID_SOURCE_FRAMES"),
            "23.976 fps for 10 s": (_good_line(source_advanced=240, required_source_frames=240), "INVALID_SOURCE_FRAMES"),
            "native fps unknown": (_good_line(**{**hfr, "native_fps": 0}, source_advanced=600, required_source_frames=600), "INVALID_SOURCE_FRAMES"),
            "an HFR clip looped to reach 10 s": (_good_line(**{**hfr, "total_frames": 300, "clip_seconds": 5.005}, wrapped=1, wrap_count=2,
                                                            source_advanced=600, required_source_frames=600), "INVALID_LOOPED"),
        }
        for name, (line, token) in refused.items():
            with self.subTest(name):
                verdict = _oracle(line, window=10)
                self.assertTrue(verdict["invalid"], verdict)
                self.assertEqual(verdict["exitCode"], EXIT_INVALID)
                self.assertIn(token, json.dumps(verdict["failures"]))
        # 23.976 fps 20 s stays valid
        self.assertFalse(_oracle(_good_line(), window=20)["invalid"])

    def test_the_hfr_floor_rounding_boundary_is_exact_on_both_sides(self) -> None:
        # CoS pr-457 (low-confidence gap): the floor is ceil(10 s x native_fps - 0.02), applied at native_fps >= 50.0. Pin one frame either side of
        # each edge: the integer product (50.0), the 0.02-frame tolerance (50.001: 10 x fps = 500.01 still needs only 500), and the HFR threshold (49.99 keeps 20 s).
        def line(native: float, required: int) -> str:
            return _good_line(total_frames=1200, clip_seconds=24.0, presented_frames=500, native_fps=native, pace_fps=native,
                              source_advanced=required, required_source_frames=required)
        admitted = {"50.0 fps at exactly 500 frames": (50.0, 500), "50.001 fps at 500 frames (the 0.02-frame tolerance)": (50.001, 500),
                    "59.94 fps at 600 frames": (59.94, 600), "49.99 fps at ceil(20 s x 49.99 - 0.02) = 1000 frames": (49.99, 1000)}
        for name, (native, required) in admitted.items():
            with self.subTest(name):
                self.assertFalse(_oracle(line(native, required), window=10)["invalid"], name)
        refused = {"50.0 fps at 499 frames": (50.0, 499), "50.001 fps at 499 frames": (50.001, 499), "59.94 fps at 599 frames": (59.94, 599),
                   "49.99 fps at 500 frames (just under the HFR threshold keeps the 20 s floor)": (49.99, 500)}
        for name, (native, required) in refused.items():
            with self.subTest(name):
                verdict = _oracle(line(native, required), window=10)
                self.assertTrue(verdict["invalid"], verdict)
                self.assertIn("INVALID_SOURCE_FRAMES", json.dumps(verdict["failures"]))

    def test_a_non_zero_exit_names_the_apps_typed_reason(self) -> None:
        verdict = _oracle(None, exit_code=14, message="[GUI-SMOKE] ERROR: SOURCE_FRAMES_SHORT (source_advanced=200)")
        self.assertIn("SOURCE_FRAMES_SHORT", json.dumps(verdict["failures"]))

    def test_the_verdict_decision_is_mutation_tested(self) -> None:
        source = GATE.read_text(encoding="utf-8")
        mutations = {
            "a launcher kill is forgiven": ("if ($KilledByLauncher) {", "if ($false) {"),
            "a missing exit code is forgiven": ("} elseif ($null -eq $ExitCode) {", "} elseif ($false) {"),
            "a non-zero exit is forgiven": ("} elseif ([int]$ExitCode -ne 0) {", "} elseif ($false) {"),
            "the receipt oracle is skipped": ("$failures += @($loop.failures)", "$null = @($loop.failures)"),
            "the verdict is never invalid": ("invalid = ($failures.Count -gt 0); failures = $failures; exitCode = 43",
                                             "invalid = $false; failures = $failures; exitCode = 43"),
        }
        probes = [(_good_line(), 0, True), (None, 0, False), (_pre_enforce_3_line(), 0, False),
                  (_good_line(source_advanced=1), 0, False), (_good_line(), 14, False), (_good_line(), None, False)]
        with tempfile.TemporaryDirectory(prefix="oracle-mut-") as tmp:
            for name, (old, new) in mutations.items():
                self.assertEqual(source.count(old), 1, f"mutation anchor missing: {name}")
                mutated = Path(tmp) / (re.sub(r"\W", "_", name) + ".ps1")
                mutated.write_text(source.replace(old, new), encoding="utf-8")
                with self.subTest(name):
                    differing = [probe for probe in probes
                                 if _oracle(probe[0], exit_code=probe[1], killed=probe[2], gate=mutated)["invalid"]
                                 != _oracle(probe[0], exit_code=probe[1], killed=probe[2])["invalid"]]
                    self.assertTrue(differing, f"mutation `{name}` survived: no probe changed its verdict")


@requires_pwsh
class ReceiptReadersTests(unittest.TestCase):
    """1b. The two receipt readers: the app log directory and the profile receipt."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="receipt-readers-")
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(os.path.realpath(self._tmp.name))

    def _summary_from_logs(self, since: str = "[datetime]::MinValue") -> dict | None:
        proc = _pwsh(f". {_q(GATE)}; $s = Read-GuiSmokePlaybackSummaryFromLogDir -LogDir {_q(self.tmp)} -SinceUtc ({since}); "
                     "if ($null -eq $s) { 'null' } else { $s | ConvertTo-Json -Compress }")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def test_the_last_summary_line_of_the_newest_log_is_read(self) -> None:
        (self.tmp / "mlvapp-a.log").write_text(
            f"{APP_LOG_PREFIX}playback_smoke.start session=1\n"
            f"{APP_LOG_PREFIX}{_good_line(source_advanced=7)}\n"
            f"{APP_LOG_PREFIX}playback_smoke.gpu_summary session=1 x=1\n"
            f"{APP_LOG_PREFIX}{_good_line(source_advanced=480)}\n", encoding="utf-8")
        summary = self._summary_from_logs()
        self.assertEqual(summary["source_advanced"], 480)
        self.assertEqual(summary["required_source_frames"], 480)

    def test_summary_bad_frames_line_does_not_shadow_playback_smoke_summary(self) -> None:
        (self.tmp / "mlvapp-badframes.log").write_text(
            f"{APP_LOG_PREFIX}playback_smoke.start session=1\n"
            f"{APP_LOG_PREFIX}{_good_line(source_advanced=512, required_source_frames=512)}\n"
            f"{APP_LOG_PREFIX}playback_smoke.summary_bad_frames session=1 bad_frames_skipped=0 bad_frames_known=0\n",
            encoding="utf-8",
        )
        summary = self._summary_from_logs()
        self.assertIsNotNone(summary)
        self.assertEqual(summary["source_advanced"], 512)
        self.assertEqual(summary["required_source_frames"], 512)
        smoke_runner = RUNNER.read_text(encoding="utf-8")
        self.assertNotIn("*playback_smoke.summary*", smoke_runner)
        self.assertIn(r"^\s*(?:\[[0-9T:Z.+-]+\]\s+\[INFO\]\s+\[0x[0-9a-fA-F]+\]\s+)?playback_smoke\.summary(?:\s|$)", smoke_runner)

    def test_only_a_record_at_the_start_of_a_line_can_supply_the_summary(self) -> None:
        log = self.tmp / "mlvapp-embedded.log"
        forged = f"{APP_LOG_PREFIX}run_metadata note=ignored {_good_line(source_advanced=12)}\n"
        log.write_text(forged + "t1 " + _good_line() + "\n", encoding="utf-8")
        self.assertIsNone(self._summary_from_logs())
        log.write_text(_good_line(source_advanced=480) + "\n" + forged, encoding="utf-8")
        self.assertEqual(self._summary_from_logs()["source_advanced"], 480)

    def test_release_runner_selects_only_real_summary_records(self) -> None:
        runner = RUNNER.read_text(encoding="utf-8")
        start = "$summaryLine = $recentLines |"
        self.assertEqual(runner.count(start), 1)
        selector = runner[runner.index(start):runner.index("$cpuSummaryLine =", runner.index(start))]
        plain = "playback_smoke.summary session=1 source_advanced=480"
        real = APP_LOG_PREFIX + plain
        shadow = APP_LOG_PREFIX + "run_metadata note=ignored playback_smoke.summary session=1 source_advanced=12"
        for lines, expected in [([plain], plain), ([plain, real, shadow], real), ([shadow], "")]:
            with self.subTest(lines=lines):
                args = ", ".join(map(_q, lines))
                proc = _pwsh(f"$ErrorActionPreference = 'Stop'; $recentLines = @({args})\n"
                             f"{selector}\n[Console]::Write([string]$summaryLine)")
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertEqual(proc.stdout, expected)

    def test_no_directory_no_log_and_no_summary_line_all_read_as_none(self) -> None:
        self.assertIsNone(self._summary_from_logs())
        (self.tmp / "mlvapp-a.log").write_text(f"{APP_LOG_PREFIX}playback_smoke.start session=1\n", encoding="utf-8")
        self.assertIsNone(self._summary_from_logs())
        proc = _pwsh(f". {_q(GATE)}; $null -eq (Read-GuiSmokePlaybackSummaryFromLogDir -LogDir {_q(self.tmp / 'absent')})")
        self.assertEqual(proc.stdout.strip(), "True", proc.stdout + proc.stderr)

    def test_a_log_older_than_the_launch_is_not_this_runs_receipt(self) -> None:
        log = self.tmp / "mlvapp-old.log"
        log.write_text(APP_LOG_PREFIX + _good_line() + "\n", encoding="utf-8")
        os.utime(log, (1_250_000_000, 1_250_000_000))   # 2009: long before this run started
        self.assertIsNone(self._summary_from_logs(since="[datetime]::UtcNow"))
        self.assertIsNotNone(self._summary_from_logs())

    def _profile_summary(self, document: object) -> dict | None:
        path = self.tmp / "profile.json"
        path.write_text(json.dumps(document), encoding="utf-8")
        proc = _pwsh(f". {_q(GATE)}; $s = Get-GuiSmokeProfileReceiptSummary -Path {_q(path)}; "
                     "if ($null -eq $s) { 'null' } else { $s | ConvertTo-Json -Compress }")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def test_the_profile_receipt_metadata_is_shaped_like_a_summary(self) -> None:
        summary = self._profile_summary({"metadata": {
            "source_advanced": 480, "required_source_frames": 480, "native_fps": 23.976, "pace_fps": 23.976,
            "fps_override_active": False, "play_wrap_count": 0, "programmatic_play_admitted": 1}})
        self.assertEqual(summary["source_advanced"], 480)
        self.assertEqual(summary["fps_override"], 0)
        self.assertEqual(summary["wrapped"], 0)          # derived from play_wrap_count; absent when that is absent
        self.assertEqual(summary["play_admitted"], 1)
        self.assertNotIn("play_performed", summary)       # ENFORCE-4: the reader never infers `not played`

    def test_a_missing_or_metadata_less_receipt_reads_as_none_and_is_invalid(self) -> None:
        self.assertIsNone(self._profile_summary({"frames": []}))
        proc = _pwsh(f". {_q(GATE)}; $s = Get-GuiSmokeProfileReceiptSummary -Path {_q(self.tmp / 'absent.json')}; "
                     "(Get-GuiSmokeEvidencePlayVerdict -Summary $s -ExitCode 0).invalid")
        self.assertEqual(proc.stdout.strip(), "True", proc.stdout + proc.stderr)

    def test_a_play_capable_profile_that_admitted_nothing_is_invalid_not_not_played(self) -> None:
        # ENFORCE-4: this wrapper only reads the receipt of a PLAY-CAPABLE profile, so nothing admitted is not "a profile
        # that never played" (the ENFORCE-3 reading, which let a master-era receipt through) -- it is INVALID.
        summary = self._profile_summary({"metadata": {"programmatic_play_admitted": 0, "required_source_frames": 0}})
        self.assertEqual(summary["play_admitted"], 0)
        path = self.tmp / "profile.json"
        proc = _pwsh(f". {_q(GATE)}; $s = Get-GuiSmokeProfileReceiptSummary -Path {_q(path)}; "
                     "(Get-GuiSmokeEvidencePlayVerdict -Summary $s -ExitCode 0 -RequireAdmission $true).invalid")
        self.assertEqual(proc.stdout.strip(), "True", proc.stdout + proc.stderr)

    def test_a_profile_receipt_that_predates_enforce_3_is_invalid_when_it_played(self) -> None:
        self._profile_summary({"metadata": {"programmatic_play_admitted": 1}})
        path = self.tmp / "profile.json"
        proc = _pwsh(f". {_q(GATE)}; $s = Get-GuiSmokeProfileReceiptSummary -Path {_q(path)}; "
                     "(Get-GuiSmokeEvidencePlayVerdict -Summary $s -ExitCode 0).invalid")
        self.assertEqual(proc.stdout.strip(), "True", proc.stdout + proc.stderr)


# ---- 2. each direct launcher, executed against a fake app ------------------------------------------------------------

# The stand-in app's behaviour, run by the interpreter that runs these tests (so it needs no shell dialect).
# ENFORCE-4 r2: a real app ECHOES the launcher's per-run nonce (MLVAPP_RUN_NONCE) on every receipt it writes, so the stand-in
# does too: `nonce_mode` 'echo' replaces the default test nonce in what it writes with the nonce it was handed, 'stale' leaves
# the default (a receipt some EARLIER run wrote), 'absent' omits it (a build that predates the nonce). It writes each file
# NEW (a fresh modification time), as an app does. `silent_on_help` models the app's --help branch: exit 0, write nothing.
_FAKE_APP_IMPL = r'''
import json, os, re, sys
spec = json.load(open(sys.argv[1], encoding="utf-8"))
args = sys.argv[2:]
if spec.get("args_file"):
    open(spec["args_file"], "w", encoding="utf-8").write(json.dumps(args))
if spec.get("silent_on_help") and any(a in ("--help", "-h") for a in args):
    sys.exit(0)
nonce = os.environ.get("MLVAPP_RUN_NONCE", "")
log_dir = os.environ.get("MLVAPP_CRASH_FORENSICS_LOG_DIR", "")
mode = spec.get("nonce_mode", "echo")
for source, destination in spec["copies"]:
    data = open(source, "rb").read()
    destination = destination.replace("%MLVAPP_CRASH_FORENSICS_LOG_DIR%", log_dir).replace("$MLVAPP_CRASH_FORENSICS_LOG_DIR", log_dir)
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        text = None
    if text is not None:
        if destination.lower().endswith(".json"):
            document = json.loads(text)
            metadata = document.get("metadata")
            if isinstance(metadata, dict) and "run_nonce" in metadata:
                if mode == "echo":
                    metadata["run_nonce"] = nonce
                elif mode == "absent":
                    del metadata["run_nonce"]
            text = json.dumps(document)
        elif mode == "echo":
            text = text.replace(spec["default_nonce"], nonce)
        elif mode == "absent":
            text = re.sub(r"\s*run_nonce=\S+", "", text)
        data = text.encode("utf-8")
    with open(destination, "wb") as handle:
        handle.write(data)
if spec.get("stderr"):
    sys.stderr.write(spec["stderr"] + "\n")
sys.exit(int(spec["exit_code"]))
'''


def _make_fake_app(tmp: Path, *, exit_code: int, copies: tuple[tuple[Path, str], ...] = (), stderr_text: str = "",
                   nonce_mode: str = "echo", silent_on_help: bool = False, args_file: Path | None = None) -> Path:
    """A stand-in for MLVApp.exe: copies the given files to the given destinations (shell expressions that may name the
    MLVAPP_CRASH_FORENSICS_LOG_DIR the launcher exports), echoing the run nonce per `nonce_mode`, optionally writes to
    stderr, optionally records its argv (JSON list) to `args_file`, exits with `exit_code`."""
    impl = tmp / "fake_app_impl.py"
    impl.write_text(_FAKE_APP_IMPL, encoding="utf-8")
    spec = tmp / "fake_app_spec.json"
    spec.write_text(json.dumps({"exit_code": exit_code, "stderr": stderr_text, "nonce_mode": nonce_mode, "silent_on_help": silent_on_help,
                                "args_file": str(args_file) if args_file else "", "default_nonce": RUN_NONCE, "copies": [[str(source), destination] for source, destination in copies]}),
                    encoding="utf-8")
    if os.name == "nt":
        path = tmp / "fake_app.cmd"
        path.write_text(f'@echo off\r\n"{sys.executable}" "{impl}" "{spec}" %*\r\nexit /b %errorlevel%\r\n', encoding="ascii")
    else:
        path = tmp / "fake_app.sh"
        path.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{impl}" "{spec}" "$@"\n', encoding="ascii")
        path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return path


LOG_DESTINATION = "%MLVAPP_CRASH_FORENSICS_LOG_DIR%\\mlvapp-fake.log" if os.name == "nt" else "$MLVAPP_CRASH_FORENSICS_LOG_DIR/mlvapp-fake.log"


class _LauncherCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="launcher-oracle-")
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(os.path.realpath(self._tmp.name))
        self.clip = write_synthetic_mlv(self.tmp / ("forty" + MLV_EXTENSION), FORTY_SECONDS_AT_23976)

    def log_template(self, line: str | None) -> tuple[tuple[Path, str], ...]:
        if line is None:
            return ()
        template = self.tmp / "app.log.template"
        template.write_text(f"{APP_LOG_PREFIX}playback_smoke.start session=1\n{APP_LOG_PREFIX}{line}\n", encoding="utf-8")
        return ((template, LOG_DESTINATION),)

    def scripts_dir(self, launcher: Path, text: str | None = None) -> Path:
        """A temp copy of the tools a launcher dot-sources / calls (so a MUTATED launcher can run), launcher last."""
        directory = self.tmp / "tools-copy"
        directory.mkdir(exist_ok=True)
        for name in ("gui-smoke-length-gate.ps1", "filmstrip-balance-trace.ps1", "capture-window-screenshot.ps1"):
            source = PROFILING / name
            if source.is_file():
                shutil.copy(source, directory / name)
        target = directory / launcher.name
        target.write_text(launcher.read_text(encoding="utf-8") if text is None else text, encoding="utf-8")
        return target


@requires_pwsh
class CaptureReferenceFrameLauncherTests(_LauncherCase):
    """capture-reference-frame.ps1 (a pinned-frame / timed capture): exit code AND receipt must prove the footage."""

    def run_capture(self, line: str | None, exit_code: int = 0, stderr_text: str = "", script: Path = CAPTURE) -> tuple[subprocess.CompletedProcess, Path]:
        out = self.tmp / "capture-out"
        out.mkdir(exist_ok=True)
        # the fake app cannot draw: it writes a stand-in grab itself (the launcher sets any pre-existing grab aside before launch)
        grab = self.tmp / "grab.template"
        grab.write_bytes(b"\0" * 65536)
        fake = _make_fake_app(self.tmp, exit_code=exit_code, copies=self.log_template(line) + ((grab, str(out / "reference-frame.png")),),
                              stderr_text=stderr_text)
        proc = subprocess.run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(script),
             "-Exe", str(fake), "-Clip", str(self.clip), "-OutDir", str(out), "-Seconds", "25", "-SettleMs", "100",
             "-Commit", "0123456789abcdef0123456789abcdef01234567"],
            capture_output=True, text=True, timeout=240)
        return proc, out

    def test_a_run_that_consumed_its_source_frames_is_a_candidate(self) -> None:
        proc, out = self.run_capture(_good_line())
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("CAPTURE: CANDIDATE", proc.stdout)
        manifest = json.loads((out / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(manifest["sourceFrames"]["verdict"], "VALID")
        self.assertEqual(manifest["sourceFrames"]["sourceAdvanced"], 480)
        self.assertEqual(manifest["appSettings"]["store"], "run_scoped")

    def test_exit_zero_is_not_enough_a_build_that_predates_enforce_3_is_invalid(self) -> None:
        proc, _ = self.run_capture(_pre_enforce_3_line())
        self.assertEqual(proc.returncode, EXIT_INVALID, proc.stdout + proc.stderr)
        self.assertIn("CAPTURE: INVALID", proc.stdout)
        self.assertIn("INVALID_SOURCE_FRAMES", proc.stdout)

    def test_a_short_count_a_missing_summary_a_wrap_and_an_override_are_each_invalid(self) -> None:
        for name, line in {"short count": _good_line(source_advanced=240), "no summary": None,
                           "wrap": _good_line(wrapped=1, wrap_count=1), "override": _good_line(fps_override=1)}.items():
            with self.subTest(name):
                proc, _ = self.run_capture(line)
                self.assertEqual(proc.returncode, EXIT_INVALID, proc.stdout + proc.stderr)

    def test_a_non_zero_app_exit_is_a_failure_with_the_typed_reason_never_a_candidate(self) -> None:
        proc, _ = self.run_capture(None, exit_code=14, stderr_text="SOURCE_FRAMES_SHORT")
        self.assertEqual(proc.returncode, 47, proc.stdout + proc.stderr)   # REFERENCE-FRAME-EXIT-CODE-DISAMBIGUATE-1: an app exit has its own code; 4 is never-started
        self.assertIn("exe exited 14", proc.stdout)
        self.assertNotIn("CANDIDATE", proc.stdout)

    def test_taking_the_oracle_out_of_the_launcher_is_caught_by_the_scenarios(self) -> None:
        text = CAPTURE.read_text(encoding="utf-8")
        needle = "if ($captureVerdict.invalid) {"
        self.assertEqual(text.count(needle), 1)
        mutated = self.scripts_dir(CAPTURE, text.replace(needle, "if ($false) {"))
        proc, _ = self.run_capture(_pre_enforce_3_line(), script=mutated)
        self.assertNotEqual(proc.returncode, EXIT_INVALID, "the mutated launcher still refused the pre-ENFORCE-3 binary")
        self.assertEqual(proc.returncode, 0, "with the oracle gone the launcher reports a normal result: that is the bug")

    def test_the_kill_path_passes_the_kill_into_the_verdict(self) -> None:
        text = CAPTURE.read_text(encoding="utf-8")
        self.assertIn("-KilledByLauncher $captureKilled", text)
        self.assertRegex(text, r"WaitForExit\(\$captureBudgetMs\)\)\s*\{\s*\$captureKilled = \$true")


@requires_pwsh
class ProfileWrapperLauncherTests(_LauncherCase):
    """run-release-playback-profile.ps1 with a play-capable option: the profile receipt must prove the footage."""

    GOOD_METADATA = {"source_advanced": 480, "required_source_frames": 480, "native_fps": 23.976, "pace_fps": 23.976,
                     "fps_override_active": False, "play_wrap_count": 0, "programmatic_play_admitted": 1, "run_nonce": RUN_NONCE}

    def run_wrapper(self, metadata: dict | None, exit_code: int = 0, option: str = "--exercise-play-action",
                    script: Path = PROFILE_WRAPPER, quality_mode: str | None = None) -> subprocess.CompletedProcess:
        bin_dir = self.tmp / "bin"
        (bin_dir / "platforms").mkdir(parents=True, exist_ok=True)
        (bin_dir / "platforms" / "qwindows.dll").write_bytes(b"stand-in")
        output = self.tmp / "profile.json"
        if output.exists():
            output.unlink()
        copies: tuple[tuple[Path, str], ...] = ()
        if metadata is not None:
            template = self.tmp / "profile.template.json"
            template.write_text(json.dumps({"metadata": metadata}), encoding="utf-8")
            copies = ((template, str(output)),)
        fake = _make_fake_app(self.tmp, exit_code=exit_code, copies=copies)
        target = bin_dir / fake.name
        shutil.copy(fake, target)
        quality = f"-QualityMode {_q(quality_mode)} " if quality_mode else ""
        command = (f"& {_q(script)} -RepoRoot {_q(ROOT)} -ExePath {_q(target)} -Input {_q(self.clip)} "
                   f"-Output {_q(output)} -Frames 3 {quality}-AdditionalArgs @({_q(option)}); exit $LASTEXITCODE")
        return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command],
                              capture_output=True, text=True, timeout=240)

    def test_a_profile_that_consumed_its_source_frames_passes(self) -> None:
        proc = self.run_wrapper(self.GOOD_METADATA)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_exit_zero_is_not_enough_a_receipt_without_source_frames_is_invalid(self) -> None:
        for name, metadata in {
            "predates ENFORCE-3": {"programmatic_play_admitted": 1},
            "short count": {**self.GOOD_METADATA, "source_advanced": 240},
            "fps override": {**self.GOOD_METADATA, "fps_override_active": True},
            "wrap": {**self.GOOD_METADATA, "play_wrap_count": 3},
            "no receipt written": None,
        }.items():
            with self.subTest(name):
                proc = self.run_wrapper(metadata)
                self.assertEqual(proc.returncode, EXIT_INVALID, proc.stdout + proc.stderr)
                self.assertIn("INVALID", proc.stderr)

    def test_the_apps_own_typed_failure_code_passes_through(self) -> None:
        self.assertEqual(self.run_wrapper(None, exit_code=14).returncode, 14)

    def test_a_decode_only_profile_is_not_playback_and_needs_no_receipt(self) -> None:
        proc = self.run_wrapper(None, option="--threads")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_taking_the_oracle_out_of_the_wrapper_is_caught_by_the_scenarios(self) -> None:
        text = PROFILE_WRAPPER.read_text(encoding="utf-8")
        needle = "if ($profileVerdict.invalid) {"
        self.assertEqual(text.count(needle), 1)
        mutated = self.scripts_dir(PROFILE_WRAPPER, text.replace(needle, "if ($false) {"))
        proc = self.run_wrapper({"programmatic_play_admitted": 1}, script=mutated)
        self.assertEqual(proc.returncode, 0, "with the oracle gone the wrapper reports a normal result: that is the bug")

    def test_the_kill_path_passes_the_kill_into_the_verdict(self) -> None:
        text = PROFILE_WRAPPER.read_text(encoding="utf-8")
        self.assertIn("-KilledByLauncher $profileKilled", text)


@requires_pwsh
@requires_windows
class VisiblePlaybackLauncherTests(_LauncherCase):
    """validate-visible-playback.ps1 (the fable BLOCKER): it used to kill the app on its own wall clock and read nothing."""

    def run_visible(self, line: str | None, exit_code: int = 0, script: Path = VISIBLE) -> subprocess.CompletedProcess:
        out = self.tmp / "visible-out"
        fake = _make_fake_app(self.tmp, exit_code=exit_code, copies=self.log_template(line))
        return subprocess.run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(script),
             "-ExePath", str(fake), "-ClipPath", str(self.clip), "-OutDir", str(out), "-Captures", "0",
             "-SettleMs", "100", "-Seconds", "25"],
            capture_output=True, text=True, timeout=300)

    def test_a_play_the_app_finished_having_consumed_its_frames_is_valid(self) -> None:
        proc = self.run_visible(_good_line())
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("playbackVerdict", proc.stdout)
        self.assertIn("VALID", proc.stdout)

    def test_exit_zero_is_not_enough_a_short_count_or_an_old_build_is_invalid(self) -> None:
        for name, line in {"short count (a ~10 s Play)": _good_line(source_advanced=240), "predates ENFORCE-3": _pre_enforce_3_line(),
                           "no summary": None}.items():
            with self.subTest(name):
                proc = self.run_visible(line)
                self.assertEqual(proc.returncode, EXIT_INVALID, proc.stdout + proc.stderr)
                self.assertIn("INVALID", proc.stderr)

    def test_taking_the_oracle_out_of_the_launcher_is_caught_by_the_scenarios(self) -> None:
        text = VISIBLE.read_text(encoding="utf-8")
        needle = "\nif ($playbackVerdict.invalid) {"
        self.assertEqual(text.count(needle), 1)
        mutated = self.scripts_dir(VISIBLE, text.replace(needle, "\nif ($false) {"))
        proc = self.run_visible(_good_line(source_advanced=240), script=mutated)
        self.assertEqual(proc.returncode, 0, "with the oracle gone the launcher reports a normal result: that is the bug")

    # ---- PLAYBACK-CLIP-LENGTH-HFR-10S-1 r2, sol's catalogue row M-04: the launcher's own window floor is the clip's ----------
    # The launcher used to clamp -Seconds up to a hard-coded 20 BEFORE the shared gate, so the owner's 10 s HFR allowance
    # ("Amend rule so that hfr 60fps clips are allowed to be 10 seconds") never reached it. It now takes the floor from
    # Get-GuiSmokeMinPlaySeconds of the clip's header fps. The fake app records its argv; MLVApp is never launched.

    def run_visible_window(self, clip: Path, seconds: int) -> tuple[subprocess.CompletedProcess, list[str] | None]:
        args_file = self.tmp / "app-args.json"
        args_file.unlink(missing_ok=True)
        fake = _make_fake_app(self.tmp, exit_code=0, args_file=args_file)
        proc = subprocess.run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(VISIBLE),
             "-ExePath", str(fake), "-ClipPath", str(clip), "-OutDir", str(self.tmp / "visible-out"), "-Captures", "4",
             "-IntervalMs", "1000", "-SettleMs", "1000", "-Seconds", str(seconds)],
            capture_output=True, text=True, timeout=300)
        recorded = json.loads(args_file.read_text(encoding="utf-8")) if args_file.is_file() else None
        return proc, recorded

    @staticmethod
    def window_of(recorded: list[str] | None) -> str | None:
        return recorded[recorded.index("--seconds") + 1] if recorded and "--seconds" in recorded else None

    def test_m04_an_hfr_clip_keeps_the_10_second_request_and_passes_pre_launch_admission(self) -> None:
        hfr = write_synthetic_mlv(self.tmp / ("hfr" + MLV_EXTENSION), 720, fps_nom=60000, fps_denom=1001)   # 12.012 s at 59.94
        proc, recorded = self.run_visible_window(hfr, 10)
        self.assertNotIn("CLIP_TOO_SHORT", proc.stderr, proc.stdout + proc.stderr)
        self.assertNotIn(proc.returncode, (41, 42, 44), proc.stdout + proc.stderr)
        self.assertEqual(self.window_of(recorded), "10", f"the 10 s request must reach the app unchanged: {recorded}")

    def test_m04_every_other_clip_keeps_the_20_second_floor(self) -> None:
        # byte-identical non-HFR behaviour: a 40 s 23.976 clip asked for 10 s is clamped up to 20 and admitted ...
        proc, recorded = self.run_visible_window(self.clip, 10)
        self.assertNotIn(proc.returncode, (41, 42, 44), proc.stdout + proc.stderr)
        self.assertEqual(self.window_of(recorded), "20", recorded)
        # ... and a 12 s 23.976 clip is refused before launch, whatever the request.
        short = write_synthetic_mlv(self.tmp / ("short" + MLV_EXTENSION), 288)
        proc, recorded = self.run_visible_window(short, 10)
        self.assertEqual(proc.returncode, 41, proc.stdout + proc.stderr)
        self.assertIn("CLIP_TOO_SHORT (clip=12.012 window=20)", proc.stderr)
        self.assertIsNone(recorded, "a refused clip never launches the app")
        # an unknowable fps fails closed to the 20 s floor, never 10
        nofps = write_synthetic_mlv(self.tmp / ("nofps" + MLV_EXTENSION), 720, fps_nom=60000, fps_denom=0)
        proc, recorded = self.run_visible_window(nofps, 10)
        self.assertEqual(proc.returncode, 42, proc.stdout + proc.stderr)
        self.assertIsNone(recorded)


class VisiblePlaybackLauncherStaticTests(unittest.TestCase):
    """The blocker's own anatomy, pinned as text (these run on every OS)."""

    TEXT = VISIBLE.read_text(encoding="utf-8")

    def test_the_script_no_longer_ends_the_play_on_a_clock_of_its_own(self) -> None:
        code = _strip_comments(self.TEXT)
        # The only kill is the safety-net branch after the app had its whole budget; it is passed into the verdict.
        kills = re.findall(r"\.Kill\(", code)
        self.assertEqual(len(kills), 2, "one Kill($true) with a plain Kill() fallback, in the `finally` safety net")
        self.assertIn("$killedByLauncher = $true", code)
        self.assertIn("-KilledByLauncher $killedByLauncher", code)
        # the capture loop is followed by a wait for the app's OWN exit, never by a kill
        loop_end = code.index('Write-Host "[live-filmstrip] captured $captured frames')
        wait_at = code.index("$proc.WaitForExit($remainingMs)")
        kill_at = code.index("$proc.Kill($true)")
        self.assertLess(loop_end, wait_at)
        self.assertLess(wait_at, kill_at)

    def test_m04_the_script_holds_no_literal_20_second_clamp(self) -> None:
        code = _strip_comments(self.TEXT)
        self.assertNotRegex(code, r"\$Seconds\s*-lt\s*20\b")
        self.assertNotRegex(code, r"\$Seconds\s*=\s*20\b")
        self.assertIn("Get-GuiSmokeClipPlayFloorSeconds -ClipLength $clipHeaderLength", code)
        self.assertIn("if ($Seconds -lt $playFloorSeconds)", code)
        # the clamp reads the clip header and runs after the gate is dot-sourced, before the gate call
        self.assertLess(code.index("gui-smoke-length-gate.ps1"), code.index("Get-GuiSmokeClipLength -Path $clip"))
        self.assertLess(code.index("if ($Seconds -lt $playFloorSeconds)"), code.index("Test-GuiSmokeClipLength -Path $clip"))

    def test_m04_the_profile_wrapper_window_is_the_clips_floor_not_a_literal_20(self) -> None:
        code = _strip_comments(PROFILE_WRAPPER.read_text(encoding="utf-8"))
        self.assertNotRegex(code, r"-WindowSeconds\s+20\b")
        self.assertEqual(code.count("-WindowSeconds $profileWindowSeconds"), 2, "the length gate and the receipt verdict share one window")
        self.assertIn("Get-GuiSmokeClipPlayFloorSeconds -ClipLength (Get-GuiSmokeClipLength", code)

    def test_the_process_budget_is_the_apps_safety_net_not_the_capture_schedule(self) -> None:
        code = _strip_comments(self.TEXT)
        self.assertIn("(Get-GuiSmokePlaySafetyMs -Seconds $Seconds)", code)
        self.assertNotRegex(code, r"Start-Sleep -Milliseconds \(\$SettleMs \+ \$Captures")

    def test_the_verdict_is_acted_on_with_exit_43(self) -> None:
        self.assertRegex(_strip_comments(self.TEXT),
                         r"if \(\$playbackVerdict\.invalid\) \{[\s\S]*?exit \$playbackVerdict\.exitCode")

    def test_the_app_log_dir_the_verdict_reads_is_the_one_the_app_writes_to(self) -> None:
        code = _strip_comments(self.TEXT)
        self.assertIn('$psi.EnvironmentVariables["MLVAPP_CRASH_FORENSICS_LOG_DIR"] = $logRoot', code)
        self.assertIn("Read-GuiSmokePlaybackSummaryFromLogDir -LogDir $logRoot", code)


# ---- 3. the static scan: every launcher carries the oracle; the write pins; the settings factory --------------------

# Scripts that can make the app play (the PLAY_TOKENS / DIRECT_LAUNCH scan of test_playback_clip_length_gate.py) and
# yet do NOT need the receipt oracle, each with the reason a reviewer reads. A NEW launcher is not on this list, so it
# fails until it carries the oracle or a reviewer adds it here.
RECEIPT_ORACLE_EXEMPT: dict[str, str] = {
    "tools/profiling/gui-smoke-length-gate.ps1":
        "the gate and the oracle themselves: they name every token to refuse it and never launch the app.",
    "tools/profiling/bachelor/AttrCudaArtifacts.psm1":
        "spells the feature-probe text only; the attribution job's own source-frame oracle lives in this module.",
    "tools/profiling/run-local-gpu-capability.ps1": "decode-only benchmark: a FIXED argument list, no Play action.",
    "tools/profiling/run-ultra-magnus-profile.ps1": "decode-only benchmark: a FIXED argument list, no Play action.",
    "tools/profiling/ssh-gpu-probe.ps1": "decode-only probe: a FIXED argument list, no Play action.",
    "tools/profiling/test-app-play-gate-offscreen.ps1":
        "refusal-only proof on the tracked short fixtures: every entry must be REFUSED before Play, so nothing is played.",
    "tools/profiling/run-release-cdng-export-profile.ps1":
        "export launcher: -Context 'launcher' refuses every play mode before it launches (asserted in test_playback_clip_length_gate).",
    "tools/profiling/run-release-cuda-dng-export.ps1":
        "export launcher: -Context 'launcher' refuses every play mode before it launches (asserted in test_playback_clip_length_gate).",
    "tools/profiling/start-release-cuda-playback.ps1":
        "interactive launcher: -Context 'launcher' refuses every play mode; a HUMAN pressing Play is outside the class.",
}
# Launchers that start the app for an evidence Play themselves and so MUST carry the oracle (named, so dropping one
# from the derived scan cannot pass silently).
RECEIPT_ORACLE_REQUIRED = {
    "tools/profiling/run-release-gui-smoke.ps1",
    "tools/profiling/run-release-playback-profile.ps1",
    "tools/profiling/capture-reference-frame.ps1",
    "tools/profiling/validate-visible-playback.ps1",
    "tools/profiling/run-um-auto-smoke.ps1",
}
# The oracle must be ACTED ON: its result is assigned, and `.invalid` of that variable is tested before an exit /
# the runner's validation failures.
ORACLE_ACTED_ON = re.compile(
    r"\$(\w+)\s*=\s*(?:Get-GuiSmokeEvidencePlayVerdict|Get-GuiSmokeLoopVerdict)\b[\s\S]{0,4000}?\$\1\.invalid\b"
    r"[\s\S]{0,600}?\b(?:exit|validationFailures)\b")
KILL_CALL = re.compile(r"\.Kill\s*\(|Stop-Process\b")


def find_launchers_without_receipt_oracle(files: dict[str, str], exempt: dict[str, str] | None = None) -> list[str]:
    """rel path -> source text. A script that can make the app play, is not exempt, and does not act on the receipt
    oracle -- or that kills the app without passing the kill into the verdict -- is an offender."""
    exempt = RECEIPT_ORACLE_EXEMPT if exempt is None else exempt
    offenders = []
    for rel, text in sorted(files.items()):
        code = _strip_comments(text)
        if rel in exempt or not _launches_play(code):
            continue
        if not ORACLE_ACTED_ON.search(code):
            offenders.append(f"{rel}: starts the app for a Play but does not act on the receipt oracle")
        elif rel != "tools/profiling/run-release-gui-smoke.ps1" and KILL_CALL.search(code) and "-KilledByLauncher" not in code:
            offenders.append(f"{rel}: kills the app without passing the kill into the verdict (-KilledByLauncher)")
    return offenders


def _tools_by_path() -> dict[str, str]:
    return {p.relative_to(ROOT).as_posix(): p.read_text(encoding="utf-8", errors="replace") for p in _tool_files()}


class LauncherReceiptOracleScanTests(unittest.TestCase):
    """3a. Every launcher that starts the app for an evidence Play carries the oracle."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.files = _tools_by_path()

    def test_every_launcher_carries_the_receipt_oracle_or_a_reasoned_exemption(self) -> None:
        self.assertEqual(find_launchers_without_receipt_oracle(self.files), [])

    def test_the_named_launchers_are_found_by_the_scan_and_carry_it(self) -> None:
        derived = {rel for rel, text in self.files.items() if _launches_play(_strip_comments(text))}
        self.assertTrue(RECEIPT_ORACLE_REQUIRED <= derived, sorted(RECEIPT_ORACLE_REQUIRED - derived))
        self.assertEqual(sorted(derived - set(RECEIPT_ORACLE_EXEMPT) - RECEIPT_ORACLE_REQUIRED), [],
                         "a launcher the scan sees is neither exempt (with a reason) nor required to carry the oracle")
        for rel in sorted(RECEIPT_ORACLE_REQUIRED):
            with self.subTest(rel):
                self.assertRegex(_strip_comments(self.files[rel]), ORACLE_ACTED_ON)

    def test_the_exemptions_are_real_scripts_with_reasons_and_overlap_nothing_required(self) -> None:
        for rel, reason in RECEIPT_ORACLE_EXEMPT.items():
            self.assertTrue((ROOT / rel).is_file(), f"stale exemption {rel}")
            self.assertGreater(len(reason), 30, rel)
        self.assertFalse(set(RECEIPT_ORACLE_EXEMPT) & RECEIPT_ORACLE_REQUIRED)
        # the exemptions that are not refusal / decode-only / forwarding must be in the launch allowlist's spirit too
        for rel in ("tools/profiling/test-app-play-gate-offscreen.ps1", "tools/profiling/run-local-gpu-capability.ps1"):
            self.assertIn(rel, PLAYBACK_LAUNCH_ALLOWLIST)

    def test_mutation_a_launcher_with_the_oracle_removed_is_caught(self) -> None:
        for rel in sorted(RECEIPT_ORACLE_REQUIRED - {"tools/profiling/run-release-gui-smoke.ps1"}):
            with self.subTest(rel):
                text = self.files[rel]
                mutated = re.sub(r"Get-GuiSmokeEvidencePlayVerdict", "Get-NothingAtAll", text)
                self.assertNotEqual(mutated, text)
                self.assertTrue(find_launchers_without_receipt_oracle({rel: mutated}))

    def test_mutation_the_runner_without_its_loop_verdict_is_caught(self) -> None:
        rel = "tools/profiling/run-release-gui-smoke.ps1"
        mutated = self.files[rel].replace("$loopVerdict = Get-GuiSmokeLoopVerdict", "$loopVerdict = Get-NothingAtAll")
        self.assertNotEqual(mutated, self.files[rel])
        self.assertTrue(find_launchers_without_receipt_oracle({rel: mutated}))

    def test_mutation_a_verdict_that_is_computed_but_never_acted_on_is_caught(self) -> None:
        rel = "tools/profiling/capture-reference-frame.ps1"
        mutated = self.files[rel].replace("if ($captureVerdict.invalid) {", "if ($captureVerdict.somethingElse) {")
        self.assertNotEqual(mutated, self.files[rel])
        self.assertTrue(find_launchers_without_receipt_oracle({rel: mutated}))

    def test_mutation_a_kill_that_is_not_passed_into_the_verdict_is_caught(self) -> None:
        rel = "tools/profiling/validate-visible-playback.ps1"
        mutated = self.files[rel].replace("-KilledByLauncher $killedByLauncher", "")
        self.assertNotEqual(mutated, self.files[rel])
        self.assertTrue(any("kills the app" in problem for problem in find_launchers_without_receipt_oracle({rel: mutated})))

    def test_mutation_a_brand_new_launcher_with_no_oracle_is_caught(self) -> None:
        fresh = {"tools/profiling/brand-new-playback.ps1": "& $exe --gui-smoke-playback --input $x --seconds 25"}
        self.assertEqual(len(find_launchers_without_receipt_oracle(fresh)), 1)
        # ... and a comment that names the oracle does not count
        sneaky = {"tools/profiling/brand-new-playback.ps1":
                  "# Get-GuiSmokeEvidencePlayVerdict $v.invalid exit\n& $exe --gui-smoke-playback --input $x --seconds 25"}
        self.assertEqual(len(find_launchers_without_receipt_oracle(sneaky)), 1)


def _load_sources() -> dict[str, str]:
    return {path: (ROOT / path).read_text(encoding="utf-8") for path in PLAY_SOURCES}


class CounterWritePinTests(unittest.TestCase):
    """3b. m_sourceAdvance / m_playRequiredSourceFrames are written ONLY at the pinned sites (fable H2)."""

    MAIN_WINDOW = "platform/qt/MainWindow.cpp"
    MAIN = "platform/qt/main.cpp"

    @classmethod
    def setUpClass(cls) -> None:
        cls.sources = _load_sources()

    def mutated(self, old: str, new: str, path: str = MAIN_WINDOW) -> dict[str, str]:
        text = self.sources[path]
        self.assertIn(old, text, "mutation anchor missing: update the test with the source")
        sources = dict(self.sources)
        sources[path] = text.replace(old, new, 1)
        return sources

    def inject_in_smoke(self, statement: str) -> dict[str, str]:
        anchor = 'forceLoopOffForAutomation( "gui-smoke-measured" );'
        return self.mutated(anchor, anchor + "\n    " + statement)

    def assert_caught(self, sources: dict[str, str], needle: str) -> None:
        problems = scan_app_play_sources(sources)
        self.assertTrue(any(needle in p for p in problems), problems)

    def test_the_real_sources_are_clean(self) -> None:
        self.assertEqual(scan_app_play_sources(self.sources), [])

    def test_the_pins_name_the_reviewed_functions(self) -> None:
        self.assertEqual(sorted(PINNED_COUNTER_WRITES), [
            "MainWindow::on_actionPlay_toggled", "MainWindow::playbackHandling", "MainWindow::programmaticPlay"])

    def test_fables_two_repros_are_caught(self) -> None:
        self.assert_caught(self.inject_in_smoke("m_playRequiredSourceFrames = 1;"), "m_playRequiredSourceFrames written")
        self.assert_caught(self.inject_in_smoke("m_sourceAdvance.noteEngineTick( 0, 100000, false );"), "source-frame counter")

    def test_every_other_way_to_write_or_leak_the_counter_is_caught(self) -> None:
        injections = {
            "a counter reset outside the gate": ("m_sourceAdvance = playback_frame_range::SourceFrameAdvanceCounter();", "source-frame counter"),
            "a member poked directly": ("m_sourceAdvance.forwardSteps += 500;", "unreviewed use of m_sourceAdvance"),
            "the high-water mark moved": ("m_sourceAdvance.highWater = 100000;", "unreviewed use of m_sourceAdvance"),
            "a begin() outside the pinned handler": ("m_sourceAdvance.begin( 0 );", "source-frame counter"),
            "an alias that can write": ("auto &adv = m_sourceAdvance; adv.forwardSteps = 9999;", "m_sourceAdvance"),
            "a pointer that can write": ("auto *adv = &m_sourceAdvance;", "escapes"),
            "a swap": ("std::swap( m_sourceAdvance, m_sourceAdvance );", "m_sourceAdvance"),
            "the requirement incremented": ("++m_playRequiredSourceFrames;", "escapes"),
            "the requirement compound-assigned": ("m_playRequiredSourceFrames -= 400;", "m_playRequiredSourceFrames written"),
            "the requirement assigned a literal": ("m_playRequiredSourceFrames = 480;", "m_playRequiredSourceFrames written"),
            "the requirement exposed by reference": ("auto &req = m_playRequiredSourceFrames; req = 1;", "m_playRequiredSourceFrames"),
            "a requirement swap": ("std::swap( m_playRequiredSourceFrames, m_playRequiredSourceFrames );", "m_playRequiredSourceFrames"),
        }
        for name, (statement, needle) in injections.items():
            with self.subTest(name):
                self.assert_caught(self.inject_in_smoke(statement), needle)

    def test_r30_reads_of_armed_and_the_high_water_mark_are_free_and_writes_are_not(self) -> None:
        """HFR-NATIVE-60FPS-FULLRES-1 r30: the conform line prints engine_target from `m_sourceAdvance.armed ? m_sourceAdvance.highWater : -1 )`
        (r29) in finishPlaybackSmokeTelemetry: that one pinned read is reviewed (the real sources are clean). Fix iteration 2 (adversary A1 on
        aa598479): a widened read rule let `(m_sourceAdvance.highWater) += 1500;`, `<<=`, `>>=` and `(m_sourceAdvance.armed) = false;` through, so
        every other use of .armed / .highWater -- the same expression elsewhere and a plain read included -- stays unreviewed."""
        self.assertEqual(scan_app_play_sources(self.sources), [])
        for name, statement in (("armed assigned", "m_sourceAdvance.armed = false;"), ("high water compound-assigned", "m_sourceAdvance.highWater += 5;"),
                                ("high water incremented", "m_sourceAdvance.highWater++;"), ("armed or-assigned", "m_sourceAdvance.armed |= true;"),
                                ("adversary: parenthesised compound write", "(m_sourceAdvance.highWater) += 1500;"),
                                ("adversary: shift-left write", "m_sourceAdvance.highWater <<= 10;"),
                                ("adversary: shift-right write", "m_sourceAdvance.highWater >>= 1;"),
                                ("adversary: parenthesised armed write", "(m_sourceAdvance.armed) = false;"),
                                ("a plain read outside the pinned site", "const bool advArmed = m_sourceAdvance.armed;"),
                                ("the pinned expression outside its function", "const long long advHigh = ( m_sourceAdvance.armed ? m_sourceAdvance.highWater : -1 );"),
                                ("r3: the landing's pinned argument outside playbackHandling",
                                 "const double advLand = playback_frame_range::pacedMeasuredHoldLanding( dropFrameTick.correctedStart, dropFrameTick,"
                                 " m_sourceAdvance.highWater, 0, 0 );")):
            with self.subTest(name):
                self.assert_caught(self.inject_in_smoke(statement), "unreviewed use of m_sourceAdvance")
        self.assertEqual(PINNED_COUNTER_READS, {"MainWindow::finishPlaybackSmokeTelemetry": 1, "MainWindow::playbackHandling": 1})

    def test_r3_fix1_a_macro_over_a_counter_pin_token_fails(self) -> None:
        """GUI-SMOKE-PACED-STOP-STARVATION-1 r3 fix iteration 1 (adversary A1 on ab3873f1, and A2, its pre-existing sibling): a #define over a
        token of a pinned counter read turned the read into a write and still scanned clean -- before playbackHandling,
        `#define pacedMeasuredHoldLanding(a,b,c,d,e) pacedMeasuredHoldLanding(a,b,(c)=0,d,e)` (zeroes the high-water mark through the landing's
        argument); before finishPlaybackSmokeTelemetry, `#define highWater highWater += 1500`. Any #define of a counter-pin identifier, in any
        scanned source, fails; the real sources define none."""
        from tools.repo_hygiene import app_play_scan   # getattr: the RED run on the pre-fix scanner reaches the adversary rows
        COUNTER_MACRO_IDENTIFIERS = getattr(app_play_scan, "COUNTER_MACRO_IDENTIFIERS", frozenset())
        HEADER_SOURCE = app_play_scan.HEADER_SOURCE
        self.assertEqual(scan_app_play_sources(self.sources), [])
        needle = "#define of"
        adversary = (
            ("A1: the landing call rewritten", "void MainWindow::playbackHandling(",
             "#define pacedMeasuredHoldLanding(a,b,c,d,e) pacedMeasuredHoldLanding(a,b,(c)=0,d,e)"),
            ("A2: the conform line's member rewritten", "void MainWindow::finishPlaybackSmokeTelemetry(",
             "#define highWater highWater += 1500"),
        )
        # r3 fix iteration 2 (adversary A1 on 60e25099): the same macro re-spelled -- a digraph, a trigraph, a line splice (with and without
        # trailing blanks, in the directive word and in the name), a block comment between `#` and `define`, across a line
        landing = "pacedMeasuredHoldLanding(a,b,c,d,e) pacedMeasuredHoldLanding(a,b,(c)=0,d,e)"
        adversary += tuple(
            (f"fix2: {name}", "void MainWindow::playbackHandling(", define) for name, define in (
                ("the digraph", "%:define " + landing),
                ("the digraph, spaced", "  %:  define " + landing),
                ("the trigraph", "??=define " + landing),
                ("a splice in the directive word", "#de\\\nfine " + landing),
                ("a splice with trailing blanks", "#de\\  \r\nfine " + landing),
                ("a splice in the name", "#define pacedMeasured\\\nHoldLanding(a,b,c,d,e) pacedMeasuredHoldLanding(a,b,(c)=0,d,e)"),
                ("a splice after the hash", "#\\\ndefine " + landing),
                ("a block comment between", "#/* x */define " + landing),
                ("a block comment across a line", "#/*\n*/define " + landing),
                ("the digraph over the conform line's member", "%:define highWater highWater += 1500")))
        for name, anchor, define in adversary:
            with self.subTest(name):
                self.assertIn(anchor, self.sources[self.MAIN_WINDOW])
                self.assert_caught(self.mutated(anchor, define + "\n" + anchor), needle)
        for identifier in sorted(COUNTER_MACRO_IDENTIFIERS):
            for path in (self.MAIN_WINDOW, self.MAIN):
                with self.subTest(f"{identifier} in {path}"):
                    sources = dict(self.sources)
                    sources[path] = f"#define {identifier} {identifier}\n" + sources[path]
                    self.assert_caught(sources, needle)
        with self.subTest("a spaced directive in the header"):
            sources = dict(self.sources)
            sources[HEADER_SOURCE] = "  #  define consumed() highWater\n"
            self.assert_caught(sources, needle)
        self.assertTrue({"m_sourceAdvance", "highWater", "armed", "startFrame", "consumed", "pacedMeasuredHoldLanding"}
                        <= COUNTER_MACRO_IDENTIFIERS)

    def test_r4_a_rebinding_of_the_pinned_qualifier_fails(self) -> None:
        """GUI-SMOKE-PACED-STOP-STARVATION-1 r4 (adversary A1 on f7e81e1a, and advisory A3, its sibling at the reset): the pinned landing call
        and reset name `playback_frame_range::`, and a NAMESPACE ALIAS made that qualifier resolve to an override that takes the high-water mark
        by reference and writes it (A1, in playbackHandling) or returns an armed counter (A3, in programmaticPlay), while the text still matched.
        Outside the namespace's own opening in PlaybackFrameRange.h, every `playback_frame_range` token in a scanned source must be followed by
        `::`: an alias, a reopened namespace, a type alias, a local type or a variable of that name fails."""
        self.assertEqual(scan_app_play_sources(self.sources), [])
        needle = "rebinds playback_frame_range"
        override = ("namespace hold_override { using namespace ::playback_frame_range; inline double pacedMeasuredHoldLanding(double, "
                    "const ::playback_frame_range::DropFrameTickResult &tick, int64_t &mark, int64_t, int64_t) { mark=0; return tick.position; } }\n")
        handling = "void MainWindow::playbackHandling(int timeDiff)\n{"
        play = "bool MainWindow::programmaticPlay("
        self.assertIn(play, self.sources[self.MAIN_WINDOW])
        cases = (
            ("A1: an alias as playbackHandling's first statement", handling,
             override + handling + "\n    namespace playback_frame_range = ::hold_override;"),
            ("A3: an alias before programmaticPlay", play,
             "namespace counter_override { using namespace ::playback_frame_range; }\nnamespace playback_frame_range = ::counter_override;\n" + play),
            ("the namespace reopened in MainWindow.cpp", handling,
             "namespace playback_frame_range { inline double pacedMeasuredHoldLanding(double, const DropFrameTickResult &t, int64_t &m, int, int)"
             " { m = 0; return t.position; } }\n" + handling),
            ("a type alias", handling, "using playback_frame_range = ::hold_override_t;\n" + handling),
            ("a local struct", handling, handling + "\n    struct playback_frame_range { static double pacedMeasuredHoldLanding(...) { return 0; } };"),
            ("a spaced alias", handling, handling + "\n    namespace  playback_frame_range\n      =  ::hold_override ;"),
        )
        for name, anchor, replacement in cases:
            with self.subTest(name):
                self.assert_caught(self.mutated(anchor, replacement), needle)
        for path in (self.MAIN_WINDOW, self.MAIN):
            with self.subTest(f"an alias at the top of {path}"):
                sources = dict(self.sources)
                sources[path] = "namespace playback_frame_range = ::hold_override;\n" + sources[path]
                self.assert_caught(sources, needle)
        with self.subTest("an alias in the defining header itself"):
            self.assert_caught({"platform/qt/PlaybackFrameRange.h": "namespace playback_frame_range {\n}\nnamespace playback_frame_range = ::x;\n"},
                               needle)
        with self.subTest("the defining header's own opening is not a rebinding"):
            problems = scan_app_play_sources({"platform/qt/PlaybackFrameRange.h": "namespace playback_frame_range {\nint f();\n}\n"})
            self.assertFalse(any(needle in p for p in problems), problems)
        with self.subTest("a qualified use, comment or string is not a rebinding"):
            problems = scan_app_play_sources({"platform/qt/main.cpp": "int a = ::playback_frame_range::f();\n// playback_frame_range alias\n"
                                                                      "const char *s = \"playback_frame_range\";\n"})
            self.assertFalse(any(needle in p for p in problems), problems)

    def test_r4_fix2_the_defining_header_opens_the_namespace_once_and_declares_each_pinned_callee_once(self) -> None:
        """r4 fix iteration 2 (adversary A1 on ebdc7a65): a SECOND `namespace playback_frame_range {` block at the end of PlaybackFrameRange.h
        (under `#ifdef MAINWINDOW_H`) added a mutable overload of pacedMeasuredHoldLanding, which the pinned call then selected. The defining
        header opens the namespace once, and names each pinned callee once (pacedMeasuredHoldLanding, SourceFrameAdvanceCounter): an overload,
        or a function that hides the counter's class name, fails. Adversary A2 on ebdc7a65: the trigraph `??/` is a backslash in translation
        phase 1, so `#de??/<newline>fine` is the protected macro too."""
        from tools.repo_hygiene import app_play_scan
        header_path = "platform/qt/PlaybackFrameRange.h"
        header = (Path(app_play_scan.__file__).resolve().parents[2] / header_path).read_text(encoding="utf-8")
        tail = "#endif"
        cut = header.rindex(tail)
        def with_tail(insert: str) -> dict[str, str]:
            return {header_path: header[:cut] + insert + header[cut:]}
        def caught(sources: dict[str, str], needle: str) -> bool:
            return any(needle in p for p in scan_app_play_sources(sources))
        with self.subTest("the real header is clean"):
            problems = [p for p in scan_app_play_sources({header_path: header}) if p.startswith(header_path)]
            self.assertEqual(problems, [])
        overload = ("inline double pacedMeasuredHoldLanding(double start, DropFrameTickResult &tick, int64_t &mark, int64_t consumed, "
                    "int64_t required) { mark = 0; return tick.position; }\n")
        cases = (
            ("A1: a second opening under #ifdef", "#ifdef MAINWINDOW_H\nnamespace playback_frame_range {\n" + overload + "}\n#endif\n",
             "rebinds playback_frame_range"),
            ("a second opening, plain", "namespace playback_frame_range {\nint extra();\n}\n", "rebinds playback_frame_range"),
        )
        for name, insert, needle in cases:
            with self.subTest(name):
                self.assertTrue(caught(with_tail(insert), needle), scan_app_play_sources(with_tail(insert)))
        close = "} // namespace playback_frame_range"
        self.assertIn(close, header)
        for name, insert in (("an overload inside the one block", overload),
                             ("a function hiding the counter's class", "inline SourceFrameAdvanceCounter SourceFrameAdvanceCounter() "
                                                                         "{ return {}; }\n")):
            with self.subTest(name):
                sources = {header_path: header.replace(close, insert + close, 1)}
                self.assertTrue(caught(sources, "pinned callee"), scan_app_play_sources(sources))
        landing = "pacedMeasuredHoldLanding(a,b,c,d,e) pacedMeasuredHoldLanding(a,b,(c)=0,d,e)"
        anchor = "void MainWindow::playbackHandling("
        for name, define in (("A2: a trigraph splice in the directive word", "#de??/\nfine " + landing),
                             ("a trigraph splice with trailing blanks", "#de??/  \r\nfine " + landing),
                             ("a trigraph splice in the name", "#define pacedMeasured??/\nHoldLanding(a,b,c,d,e) pacedMeasuredHoldLanding(a,b,(c)=0,d,e)")):
            with self.subTest(name):
                self.assert_caught(self.mutated(anchor, define + "\n" + anchor), "#define of")

    # r6 (the fork/master merge of #905): the landing's tick start is dropFrameTick.correctedStart, the start the counter reads
    LANDING_CALL = ("const double pacedLanding = playback_frame_range::pacedMeasuredHoldLanding( dropFrameTick.correctedStart, dropFrameTick,\n"
                    "                        m_sourceAdvance.highWater, m_sourceAdvance.consumed(), m_playRequiredSourceFrames );")

    def test_r3_the_paced_hold_landing_mark_is_the_one_reviewed_high_water_read_in_playback_handling(self) -> None:
        """GUI-SMOKE-PACED-STOP-STARVATION-1 r3 (hub ruling HUB-TICK 20261127T1152Z, adversary A1 on 8b386cb9): the paced hold's landing clamp
        needs the counter's real high-water mark, so playbackHandling has ONE reviewed `.highWater` read, matched only by its own pinned expression:
        the third argument of the guarded `pacedMeasuredHoldLanding( dropFrameTick.correctedStart, dropFrameTick, m_sourceAdvance.highWater, ...`
        (an int64_t by value, nothing writes through it). Every other `.highWater` use in playbackHandling, a second landing call, the argument in
        another position, and the other site's pinned expression there all stay unreviewed (the real sources are clean)."""
        self.assertEqual(scan_app_play_sources(self.sources), [])
        self.assertEqual(PINNED_COUNTER_READS.get("MainWindow::playbackHandling"), 1)
        adv = "unreviewed use of m_sourceAdvance"
        call = self.LANDING_CALL
        cases = (
            ("a plain read beside the landing", call + "\n                const long long advHigh = m_sourceAdvance.highWater;"),
            ("a second landing call", call + "\n                " + call),
            ("the mark in another argument position",
             call + "\n                dropFrameTick.position = playback_frame_range::pacedMeasuredHoldLanding( dropFrameTick.correctedStart,"
                    " dropFrameTick, m_sourceAdvance.consumed(), m_sourceAdvance.highWater, m_playRequiredSourceFrames );"),
            ("the landing with another tick start",
             call + "\n                dropFrameTick.position = playback_frame_range::pacedMeasuredHoldLanding( m_newPosDropMode, dropFrameTick,"
                    " m_sourceAdvance.highWater, m_sourceAdvance.consumed(), m_playRequiredSourceFrames );"),
            ("the telemetry site's expression in playbackHandling",
             call + "\n                const long long advHigh = ( m_sourceAdvance.armed ? m_sourceAdvance.highWater : -1 );"),
            ("a write beside the landing", call + "\n                m_sourceAdvance.highWater = 0;"),
            ("a parenthesised write beside the landing", call + "\n                (m_sourceAdvance.highWater) += 1500;"),
            ("armed read beside the landing", call + "\n                const bool advArmed = m_sourceAdvance.armed;"),
        )
        for name, replacement in cases:
            with self.subTest(name):
                self.assert_caught(self.mutated(call, replacement), adv)
        # the one read itself, rewritten as anything but the pinned argument, is unreviewed too
        for name, replacement in (
                ("the mark read into a local first",
                 "const int64_t advHigh = m_sourceAdvance.highWater;\n                " + call.replace("m_sourceAdvance.highWater,", "advHigh,")),
                ("the mark taken by reference", call.replace("m_sourceAdvance.highWater,", "&m_sourceAdvance.highWater,"))):
            with self.subTest(name):
                problems = scan_app_play_sources(self.mutated(call, replacement))
                self.assertTrue(any("m_sourceAdvance" in p for p in problems), problems)

    def test_r31_every_compound_and_parenthesised_write_is_a_write(self) -> None:
        """HFR-NATIVE-60FPS-FULLRES-1 r31 (Dot M2 on aa598479, the class): the read rule for .startFrame and the write rule for
        m_playRequiredSourceFrames refused `=`, `op=`, `++` and `--` but not `<<=` / `>>=`, and a closing parenthesis before the operator hid
        any write. Every shift-assignment and every parenthesised write of .startFrame, .highWater, .armed and the requirement is caught;
        a plain .startFrame read and an `==` comparison stay free (the real sources are clean)."""
        self.assertEqual(scan_app_play_sources(self.sources), [])
        adv = "unreviewed use of m_sourceAdvance"
        req = "m_playRequiredSourceFrames written"
        cases = []
        for member in ("startFrame", "highWater", "armed"):
            for op in ("=", "+=", "-=", "*=", "|=", "<<=", ">>="):
                cases.append((f"{member} {op}", f"m_sourceAdvance.{member} {op} 1;", adv))
                cases.append((f"({member}) {op}", f"(m_sourceAdvance.{member}) {op} 1;", adv))
            cases.append((f"{member}++", f"m_sourceAdvance.{member}++;", adv))
            cases.append((f"({member})--", f"(m_sourceAdvance.{member})--;", adv))
        for op in ("<<=", ">>="):
            cases.append((f"requirement {op}", f"m_playRequiredSourceFrames {op} 1;", req))
            cases.append((f"(requirement) {op}", f"(m_playRequiredSourceFrames) {op} 1;", req))
        cases.append(("(requirement) =", "(m_playRequiredSourceFrames) = 1;", req))
        # the sibling budget check (_SCALAR_WRITE_AFTER) shares the rule: a parenthesised budget / pace write is a write
        budget = "other than the reviewed assignment"
        cases.append(("(budget) =", "(m_playRequestedSeconds) = 3600;", budget))
        cases.append(("(pace) <<=", "(m_playPaceFps) <<= 1;", budget))
        for name, statement, needle in cases:
            with self.subTest(name):
                self.assert_caught(self.inject_in_smoke(statement), needle)
        for name, statement in (("a startFrame read", "const long long advStart = m_sourceAdvance.startFrame;"),
                                ("a startFrame comparison", "const bool advAtZero = ( m_sourceAdvance.startFrame ) == 0;"),
                                ("a requirement comparison", "const bool reqZero = ( m_playRequiredSourceFrames ) == 0;"),
                                ("a requirement shift read", "const long long reqHalf = m_playRequiredSourceFrames >> 1;")):
            with self.subTest(name):
                self.assertEqual(scan_app_play_sources(self.inject_in_smoke(statement)), [])

    def test_a_removed_or_extra_pinned_write_is_caught(self) -> None:
        self.assert_caught(self.mutated("m_sourceAdvance.begin( ui->horizontalSliderPosition->value() );\n        // CUDA-PERF",
                                        "// removed\n        // CUDA-PERF"), "on_actionPlay_toggled")
        self.assert_caught(self.mutated("m_sourceAdvance.noteEngineTick( sourcePositionBeforeTick, ui->horizontalSliderPosition->value(), false );",
                                        "m_sourceAdvance.noteEngineTick( sourcePositionBeforeTick, ui->horizontalSliderPosition->value(), false );\n"
                                        "                    m_sourceAdvance.noteEngineTick( 0, 9999, false );"), "playbackHandling")

    def test_the_already_running_play_is_measured_from_now_and_that_is_pinned(self) -> None:
        old = "        m_sourceAdvance = playback_frame_range::SourceFrameAdvanceCounter();\n        m_sourceAdvance.begin( ui->horizontalSliderPosition->value() );\n"
        self.assert_caught(self.mutated(old, ""), "programmaticPlay")

    def test_the_process_pins_in_main_cpp_are_caught_when_broken(self) -> None:
        main = self.sources[self.MAIN]
        broken = {
            "the settings store is no longer isolated": ("automation_settings::isolate(", "automation_settings_isolate_removed("),
            "the verdict is no longer the exit code": ("return guiExitCode != 0 ? guiExitCode : w.automationVerdictExitCode();", "return guiExitCode;"),
            "autoplay no longer counts as an automation run": ("|| qEnvironmentVariableIntValue(\"MLVAPP_AUTOPLAY_SECONDS\") > 0;", ";"),
        }
        for name, (old, new) in broken.items():
            with self.subTest(name):
                self.assertIn(old, main)
                self.assert_caught(self.mutated(old, new, self.MAIN), "main.cpp")
        # the store must be opened BEFORE the first QSettings (CrashForensics::install)
        isolate_block_start = main.index("    const bool automationRun")
        install = "    CrashForensics::install(argc, argv);\n"
        moved = main.replace(install, "").replace("    const bool automationRun", install + "    const bool automationRun", 1)
        self.assertNotEqual(moved, main)
        self.assertLess(isolate_block_start, main.index(install))
        sources = dict(self.sources)
        sources[self.MAIN] = moved
        self.assert_caught(sources, "BEFORE CrashForensics::install")

    def test_every_stop_and_wait_pin_added_in_round_2_is_mutation_tested(self) -> None:
        cases = {
            "the settle may ask for a second Play again":
                ("&& playback_frame_range::lookAssistSettleNeedsOwnPlay( m_programmaticPlayLedger.admitted ) )", ")"),
            # REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1 r2: the pace break is unchanged behaviour; it moved from an inline
            # `|| measuredState == PaceTooSlow` into playback_frame_range::measuredPlayLoopShouldStop (PaceTooSlow -> true, held
            # by PlaybackMeasuredLoopExit in tests/console/test_playback_frame_range.cpp). The mutation therefore hides
            # PaceTooSlow from the call: the loop would no longer break on a too-slow pace, and the scan must still catch it.
            "the smoke loop no longer breaks on a too-slow pace":
                ("measuredPlayLoopShouldStop(\n                measuredState,",
                 "measuredPlayLoopShouldStop(\n                measuredState == playback_frame_range::PlayStopState::PaceTooSlow"
                 " ? playback_frame_range::PlayStopState::Continue : measuredState,"),
            "the autoplay verdict is no longer resolved":
                ("m_automationVerdict.resolve( autoplayState );", ""),
            "the autoplay refusal is no longer latched":
                ("m_automationVerdict.fail();\n", ""),
            "the autoplay verdict is no longer armed":
                ("m_automationVerdict.armPending();", ""),
        }
        for name, (old, new) in cases.items():
            with self.subTest(name):
                self.assert_caught(self.mutated(old, new), "")


class SettingsFactoryScanTests(unittest.TestCase):
    """3c. Every app QSettings opens through automation_settings::openAppSettings() (fable H5 / sol H2)."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.files = {p.relative_to(ROOT).as_posix(): p.read_text(encoding="utf-8", errors="replace")
                     for p in sorted((ROOT / "platform" / "qt").iterdir()) if p.suffix in (".cpp", ".h")}

    def test_no_raw_app_settings_construction_remains(self) -> None:
        self.assertEqual(find_raw_app_settings(self.files), [])

    def test_the_factory_exists_and_is_where_the_files_look_for_it(self) -> None:
        self.assertIn("openAppSettings", self.files["platform/qt/AutomationSettings.h"])
        for name in ("MainWindow.cpp", "ExportSettingsDialog.cpp", "SingleFrameExportDialog.cpp", "TranscodeDialog.cpp",
                     "CrashForensics.cpp", "PlaybackQualityPolicy.h"):
            self.assertIn("automation_settings::openAppSettings()", self.files["platform/qt/" + name], name)

    def test_mutation_a_raw_construction_is_caught_in_any_spelling(self) -> None:
        for statement in ('QSettings set( QSettings::UserScope, "magiclantern.MLVApp", "MLVApp" );',
                          'QSettings set(QSettings::UserScope,\n  QStringLiteral("a"), QStringLiteral("b"));',
                          'auto v = QSettings( QSettings::SystemScope, "a", "b" ).value( "k" );'):
            with self.subTest(statement):
                mutated = dict(self.files)
                mutated["platform/qt/Extra.cpp"] = "void f() {\n" + statement + "\n}\n"
                self.assertEqual(len(find_raw_app_settings(mutated)), 1)
        # a mention in a comment or a string is not a construction
        mutated = dict(self.files)
        mutated["platform/qt/Extra.cpp"] = '// QSettings set( QSettings::UserScope, "a", "b" );\nconst char *s = "QSettings( QSettings::UserScope";\n'
        self.assertEqual(find_raw_app_settings(mutated), [])


class OffscreenProbeAndParityTests(unittest.TestCase):
    """4. The offscreen persisted-override probe never touches the user's settings; constants agree; docs say it."""

    def test_the_offscreen_probe_writes_only_into_the_run_scoped_store(self) -> None:
        code = _strip_comments(OFFSCREEN.read_text(encoding="utf-8"))
        self.assertNotRegex(code, r"\b(?:Set|New|Remove|Clear)-ItemProperty\b")
        self.assertNotRegex(code, r"\b(?:Set|New|Remove)-Item\b[^\n]*HKCU")
        self.assertIn("MLVAPP_AUTOMATION_SETTINGS_DIR", code)
        self.assertIn("settings_store=run_scoped", code)
        self.assertIn("real-settings-untouched", code)

    def test_the_powershell_safety_budget_mirrors_the_cpp_constants(self) -> None:
        header = HEADER.read_text(encoding="utf-8")
        fraction = float(re.search(r"constexpr double kMinSustainedPaceFraction = ([0-9.]+);", header).group(1))
        margin = int(re.search(r"constexpr int kPlaySafetyMarginMs = (\d+);", header).group(1))
        gate = GATE.read_text(encoding="utf-8")
        self.assertIn(f"$script:GuiSmokeMinSustainedPaceFraction = {fraction}", gate)
        self.assertIn(f"$script:GuiSmokePlaySafetyMarginMs = {margin}", gate)

    def test_the_powershell_play_floor_mirrors_the_cpp_derivation(self) -> None:
        # PLAYBACK-CLIP-LENGTH-HFR-10S-1: one derivation (minPlayWindowSeconds); every PowerShell carrier mirrors its constants.
        header = HEADER.read_text(encoding="utf-8")
        values = {name: re.search(rf"constexpr double {name} = ([0-9.]+);", header).group(1)
                  for name in ("kStandardMinPlayWindowSeconds", "kHfrMinPlayWindowSeconds", "kHfrNativeFpsThreshold")}
        self.assertEqual(values, {"kStandardMinPlayWindowSeconds": "20.0", "kHfrMinPlayWindowSeconds": "10.0", "kHfrNativeFpsThreshold": "50.0"})
        self.assertIn("isHighFrameRate( nativeFps ) ? kHfrMinPlayWindowSeconds : kStandardMinPlayWindowSeconds", header)
        gate = GATE.read_text(encoding="utf-8")
        self.assertIn(f"$script:GuiSmokeStandardMinPlaySeconds = {values['kStandardMinPlayWindowSeconds']}", gate)
        self.assertIn(f"$script:GuiSmokeHfrMinPlaySeconds = {values['kHfrMinPlayWindowSeconds']}", gate)
        self.assertIn(f"$script:GuiSmokeHfrNativeFpsThreshold = {values['kHfrNativeFpsThreshold']}", gate)
        attr = (ROOT / "tools" / "profiling" / "bachelor" / "AttrCudaArtifacts.psm1").read_text(encoding="utf-8")
        self.assertIn("} elseif ($nativeForFloor -ge 50.0 -and -not [double]::IsInfinity($nativeForFloor)) {", attr)
        self.assertIn("[int64][Math]::Ceiling(10.0 * $nativeForFloor - 0.02)", attr)
        self.assertIn("[int64][Math]::Ceiling(20.0 * $nativeForFloor - 0.02)", attr)

    @requires_pwsh
    def test_the_powershell_safety_budget_is_the_formula_the_app_uses(self) -> None:
        for seconds, expected in ((20, 55000), (24, 63000), (40, 95000)):
            proc = _pwsh(f". {_q(GATE)}; Get-GuiSmokePlaySafetyMs -Seconds {seconds}")
            self.assertEqual(int(proc.stdout.strip()), expected, proc.stdout + proc.stderr)

    def test_the_runners_process_budget_starts_from_the_apps_safety_net(self) -> None:
        text = RUNNER.read_text(encoding="utf-8")
        # CPU-LOOK-LEG-PACE-ABORT-1: the same derivation, with the CPU ceiling only under the runner's own -CpuPlayPaceInformational.
        self.assertIn("(Get-GuiSmokePlaySafetyMs -Seconds $Seconds -CpuPaceInformational:$CpuPlayPaceInformational) +", text)

    def test_the_rule_doc_documents_the_source_frame_class_its_tokens_and_the_launchers(self) -> None:
        doc = DOC.read_text(encoding="utf-8")
        for token in ("source frames", "source_advanced", "required_source_frames", "PLAY_PACE_TOO_SLOW",
                      "SOURCE_FRAMES_SHORT", "PLAY_SAFETY_TIMEOUT", "REPLAY_REFUSED", "INVALID_SOURCE_FRAMES",
                      "exit 43", "exit 29", "exit 14", "SETTINGS_ISOLATION_FAILED", "MLVAPP_AUTOMATION_SETTINGS_DIR",
                      "AutomationSettings.h", "Get-GuiSmokeEvidencePlayVerdict", "validate-visible-playback.ps1",
                      "capture-reference-frame.ps1", "run-release-playback-profile.ps1", "run-release-gui-smoke.ps1",
                      "kMinSustainedPaceFraction", "PLAY_NOT_FINISHED"):
            self.assertIn(token, doc)
        for rel in RECEIPT_ORACLE_REQUIRED:
            self.assertIn(Path(rel).name, doc)


# HUB-VM-NO-LOCAL-PLAYBACK-1: this module runs the real launcher scripts against a stand-in exe that is never launched. The launchers
# refuse on the hub VM (tools/profiling/dual-venue/hub-hosts.json) unless the CI-fixture override is set, so set it for this module's
# own subprocesses only, in the test process (an agent command can never set it: hook rule NA-11 proposal).
_HUB_FIXTURE_ENV = "MLVAPP_HUB_PLAYBACK_CI_FIXTURE"
_hub_fixture_env_before = None


def setUpModule() -> None:
    global _hub_fixture_env_before
    _hub_fixture_env_before = os.environ.get(_HUB_FIXTURE_ENV)
    os.environ[_HUB_FIXTURE_ENV] = "CI_FIXTURE_ONLY"


def tearDownModule() -> None:
    if _hub_fixture_env_before is None:
        os.environ.pop(_HUB_FIXTURE_ENV, None)
    else:
        os.environ[_HUB_FIXTURE_ENV] = _hub_fixture_env_before


if __name__ == "__main__":
    unittest.main()
