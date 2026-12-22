"""Tests for UM-REGULAR-BASELINE-1: the tracked regular baseline runner tools/profiling/dual-venue/Invoke-VenueBaseline.ps1.

Owner directive 2026-10-18 (Layi): "I'm curious how playback performs on ultramagnus so id like regular benchmarking there as well when possible". Ultra-Magnus
becomes a regular benchmark venue; Bachelor stays the ACCEPTANCE venue (venues.json roles are not touched); every Ultra-Magnus number is supplementary and carries the
hub-VM load at run time (the hub VM is a guest on Ultra-Magnus).

WHAT IS PINNED
  * the plan (-WhatIf): both standard legs, both backends, the chain command line with -PreferQuietWindows; nothing is created, read or run;
  * the role in every row/plan line comes from venues.json (a changed table changes the role; Bachelor is acceptance for the display-matrix card);
  * one trend line per leg that touched the venue, with utc, venue, role, source sha, leg, backend, the receipt's own fps / drop / stall figures, the receipt path and
    hubLoad {commitGiB, cpuPercent} sampled at the start AND the end;
  * typed non-zero exits: a busy agent (20), an unreachable share (21), a build that is not staged (22), a gate refusal (23), a leg that died (25), a chain with no
    result (27), an unresolvable master (26), a trend file outside .claude-state (2);
  * the total wall-clock cap (24): a chain that never returns is killed at the cap and the run exits typed instead of waiting.

Offline only: the chain and the hub-load sampler are stubs passed with -ChainScript / -HubLoadScript, the agent share and the claim directory are temp directories.
Nothing here reaches a venue, starts MLVApp, or touches the board's claim path. Windows-only (PowerShell tools).
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
import uuid
from datetime import datetime, timedelta, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DV = ROOT / "tools" / "profiling" / "dual-venue"
BASELINE = DV / "Invoke-VenueBaseline.ps1"
VENUES = DV / "venues.json"
PWSH = shutil.which("pwsh")
requires_windows_pwsh = unittest.skipIf(PWSH is None or sys.platform != "win32", "needs pwsh on Windows")


def psq(value: object) -> str:
    """The text of `value` for the inside of a single-quoted PowerShell literal: a path such as C:\\Users\\O'Neil\\Temp keeps its apostrophe (doubled), it does not end the literal.
    PowerShell also reads the typographic quotes U+2018, U+2019, U+201A and U+201B as single quotes (adversary r5 pass 6 A7: C:\\Users\\O\u2019Neil\\Temp ended the literal), so each is doubled too."""
    return re.sub("['\u2018\u2019\u201a\u201b]", lambda q: q.group(0) * 2, str(value))

SHA = "a" * 40
SHORT = SHA[:12]
MANIFEST_BYTES = b'{"sourceCommit": "' + SHA.encode() + b'"}\n'
MANIFEST_SHA = hashlib.sha256(MANIFEST_BYTES).hexdigest()
LEG_IDS = ("m16-1243-look", "m16-1243-display-fullscreen-s1")
EXIT = {"OK": 0, "USAGE": 2, "AGENT_BUSY": 20, "SHARE_UNREACHABLE": 21, "BUILD_NOT_STAGED": 22, "GATE_REFUSED": 23,
        "BASELINE_CAP_EXCEEDED": 24, "LEG_FAILED": 25, "SOURCE_COMMIT_UNRESOLVED": 26, "CHAIN_FAILED": 27, "FETCH_TIMEOUT": 28}

# Invoke-VenueChain.ps1 stand-in. FAKE_CHAIN_MODE: ok | legfail | deadline | gate | noresult | sleep | ranfail | randeadline | emptyok (exit 0, every leg NOT_RUN). It logs each call to FAKE_CHAIN_LOG and, for ok,
# writes a receipt per leg with the metrics the real receipt carries and prints CHAIN_RESULT= exactly as the real chain does. ranfail / randeadline: the FIRST leg RAN with a
# readable receipt, then a later leg died (chain exit 7) / the deadline hit (chain exit 3): a documented exit that agrees with its CHAIN_RESULT.
FAKE_CHAIN = r"""
[CmdletBinding()]
param([string]$Venue, [string]$LegSpec, [string]$Backend = '', [string]$RunDir, [string]$SourceCommit, [string]$BuildManifestSha256, [switch]$PreferQuietWindows,
      [int]$QuietMaxWaitSec = 0, [string]$DeadlineUtc = '', [string]$Purpose = '')
$mode = $(if ($env:FAKE_CHAIN_MODE) { $env:FAKE_CHAIN_MODE } else { 'ok' })
# legfailtranscript (r5, adversary pass 8 A1): the cuda chain's leg fails (exit 7), then the cpu chain stops TRANSCRIPT_PATH_REFUSED (exit 2)
if ($mode -ceq 'legfailtranscript') { $mode = $(if ($Backend -ceq 'cuda') { 'legfail' } else { 'transcript' }) }
Add-Content -LiteralPath $env:FAKE_CHAIN_LOG -Value ("CALL backend=$Backend venue=$Venue commit=$SourceCommit manifest=$BuildManifestSha256 prefer=$($PreferQuietWindows.IsPresent) deadline=$DeadlineUtc legspec=$LegSpec pid=$PID")
New-Item -ItemType Directory -Force -Path $RunDir | Out-Null
$specs = @($LegSpec -split ',' | Where-Object { $_ })
function Emit($legs, [int]$code, $stop, $procExit = $null) {
    $r = [ordered]@{ schema = 'mlv-app/venue-chain-result/v1'; venue = $Venue; runDir = $RunDir; exitCode = $code; stopReason = $stop; legs = @($legs)
        ran = @($legs | Where-Object { $_.status -ceq 'RAN' }).Count; failed = @($legs | Where-Object { $_.status -ceq 'LEG_FAILED' }).Count; notRun = @($legs | Where-Object { $_.status -ceq 'NOT_RUN' }).Count }
    'CHAIN_RESULT=' + ($r | ConvertTo-Json -Compress -Depth 6)
    exit $(if ($null -ne $procExit) { $procExit } else { $code })
}
$n = 0
$legs = foreach ($s in $specs) {
    $n++
    $legId = [IO.Path]::GetFileNameWithoutExtension($s)
    $name = ('{0:00}-{1}-{2}' -f $n, $legId, $Backend)
    switch ($mode) {
        { $_ -in 'ok', 'mismatch', 'undocumented', 'noreceipt' -or ($_ -in 'ranfail', 'randeadline' -and $n -eq 1) } {
            $rd = Join-Path $env:FAKE_ROOT "receipts\CARD-1\$legId\$Venue"
            New-Item -ItemType Directory -Force -Path $rd | Out-Null
            $rp = Join-Path $rd ("rcpt-$Backend-$n.json")
            $outc = $(if ($env:FAKE_RECEIPT_OUTCOME) { $env:FAKE_RECEIPT_OUTCOME } else { 'PASS' })
            # FAKE_RECEIPT_IDENTITY: stale | wrongid | wrongleg | wrongbuild | wrongvenue | wrongbackend | nobackend (upperbackend: the planned backend upper-cased, a PASSING control) -- a receipt that is NOT the one this run's leg wrote (it still parses and carries figures)
            $idm = $env:FAKE_RECEIPT_IDENTITY
            $rc = [ordered]@{ schema = 'mlv-app/dual-venue-receipt/v1'; receiptId = $(if ($idm -ceq 'wrongid') { 'someone-elses-receipt' } else { "rcpt-$Backend-$n" })
                legId = $(if ($idm -ceq 'wrongleg') { 'some-other-leg' } else { $legId }); outcome = $outc
                startedUtc = $(if ($idm -ceq 'stale') { [DateTime]::UtcNow.AddDays(-1).ToString('o') } else { [DateTime]::UtcNow.ToString('o') })
                subject = [ordered]@{ buildManifestSha256 = $(if ($idm -ceq 'wrongbuild') { 'e' * 64 } else { $BuildManifestSha256 }); backend = $(if ($idm -ceq 'wrongbackend') { $(if ($Backend -ceq 'cuda') { 'cpu' } else { 'cuda' }) } elseif ($idm -ceq 'upperbackend') { $Backend.ToUpperInvariant() } else { $Backend }) }
                venue =[ordered]@{ name = $(if ($idm -ceq 'wrongvenue') { 'bachelor' } else { $Venue }); role = 'supplementary' }
                metrics = [ordered]@{ cpuFrames = 389; gpuFramesTotal = $(if ($Backend -eq 'cuda') { 600 } else { 0 }); skippedOrUnpresentedRatio = 0.35058430717863104; cpuPaceTimelineFps = $(if ($Backend -eq 'cpu') { 11.185 } else { $null })
                    presentMonTemporalMaxGapMs = 41.7; presentMonTemporalGapKind = 'positive-interval-rows'; presentMonStatus = 'ok'
                    presentMonStats = [ordered]@{ count = 12; meanMs = 16.7; p99Ms = 33.4; fpsEquivalentMean = $(if ($Backend -eq 'cuda') { 59.9 } else { $null }) } }
                playback = [ordered]@{ sourceAdvanced = 600; requiredSourceFrames = 600; nativeFps = 23.976; paceFps = 23.976 }
                display = [ordered]@{ requestedMode = 'fullscreen' }; scale = [ordered]@{ requestedScale = 1 } }
            if ($idm -ceq 'nobackend') { $rc.subject.Remove('backend') }
            # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1 r3: like the real leg, the receipt binds its smoke result (<root parent>\evidence\<receiptId>\result.json). FAKE_HOSTLOAD:
            # quiet (default) | cim (the 2026-11-21 a134532e CimException shape) | none (no smoke result bound)
            $hlm = $(if ($env:FAKE_HOSTLOAD) { $env:FAKE_HOSTLOAD } else { 'quiet' })
            if ($hlm -cne 'none') {
                $hlb = $(if ($hlm -ceq 'cim') { '{"before":{"collected":false,"error":"collection failed: CimException"},"after":{"collected":false,"error":"collection failed: CimException"},"state":"unknown","provisional":true}' }
                         else { '{"before":{"collected":true},"after":{"collected":true},"state":"quiet","provisional":false}' })
                $ed = Join-Path $env:FAKE_ROOT "evidence\$($rc.receiptId)"
                New-Item -ItemType Directory -Force -Path $ed | Out-Null
                $rb = [Text.UTF8Encoding]::new($false).GetBytes('{"schema":"mlvapp-gui-smoke-result.v2","hostLoad":' + $hlb + '}')
                [IO.File]::WriteAllBytes((Join-Path $ed 'result.json'), $rb)
                $rc['evidence'] = [ordered]@{ resultJsonSha256 = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($rb)).ToLowerInvariant() }
            }
            Set-Content -LiteralPath $rp -Value ($rc | ConvertTo-Json -Depth 8)
            # adversary-7efea617.json A2: like the real chain row (Invoke-VenueChain.ps1 receiptSha256), the row carries the sha256 of the receipt bytes the leg published;
            # FAKE_CHAIN_NO_PUBLISHED_SHA=1 leaves the member out, as a legacy chain row does
            $rsha = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([IO.File]::ReadAllBytes($rp))).ToLowerInvariant()
            if ($mode -ceq 'noreceipt') { Remove-Item -LiteralPath $rp -Force }
            $row = [ordered]@{ name = $name; spec = $s; backend = $Backend; status = 'RAN'; verdict = 'QUIET'; outcome = $outc; legExit = 0; receipt = $rp }
            if ($env:FAKE_CHAIN_NO_PUBLISHED_SHA -cne '1') { $row['receiptSha256'] = $rsha }
            # FAKE_CHAIN_HL_REFUSED=1: the row as the real chain writes it when it skipped the host-load read at its deadline (class HOSTLOAD_PROVISIONAL, the unknown provisional standing),
            # over a result.json that is still quiet and hash-bound: the baseline must carry that refusal, never re-read the standing and promote the row
            if ($env:FAKE_CHAIN_HL_REFUSED -ceq '1') { $row['class'] = 'HOSTLOAD_PROVISIONAL'; $row['hostLoadState'] = 'unknown'; $row['hostLoadProvisional'] = $true }
            [pscustomobject]$row
        }
        # transcript (VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r5, adversary pass 7 A8): the row the real chain writes when it stops TRANSCRIPT_PATH_REFUSED (its gate.log is a directory)
        { $_ -ceq 'transcript' } { [pscustomobject]@{ name = $name; spec = $s; backend = $Backend; status = 'NOT_RUN'; verdict = 'TRANSCRIPT_PATH_REFUSED'; reason = "path=$(Join-Path $RunDir 'gate.log') kind=directory" } }
        { $_ -ceq 'legfail' -or ($_ -ceq 'ranfail' -and $n -gt 1) } { [pscustomobject]@{ name = $name; spec = $s; backend = $Backend; status = 'LEG_FAILED'; verdict = 'QUIET'; outcome = 'INVALID'; printedOutcome = 'PASS'; legExit = 5; receipt = $null } }
        default { [pscustomobject]@{ name = $name; spec = $s; backend = $Backend; status = 'NOT_RUN'; verdict = 'DEADLINE'; reason = 'deadline-before-leg' } }
    }
}
switch ($mode) {
    'ok' { Emit $legs 0 $null }
    'noreceipt' { Emit $legs 0 $null }
    'mismatch' { Emit $legs 0 $null 7 }
    'undocumented' { Emit $legs 9 $null }
    'legfail' { Emit $legs 7 $null }
    'ranfail' { Emit $legs 7 $null }
    'randeadline' { Emit $legs 3 'DEADLINE' }
    'emptyok' { Emit $legs 0 $null }
    'deadline' { Emit $legs 3 'DEADLINE' }
    'gate' { Emit $legs 4 'GATE_UNREADABLE' }
    'transcript' { Emit $legs 2 'TRANSCRIPT_PATH_REFUSED' }
    # transcriptskipped (r5, adversary pass 8 A7): exit 2 TRANSCRIPT_PATH_REFUSED whose only refusal-shaped row is no NOT_RUN row (a SKIPPED row naming another run's path)
    'transcriptskipped' { Emit @([pscustomobject]@{ name = 'x'; spec = 'x'; backend = $Backend; status = 'SKIPPED'; verdict = 'TRANSCRIPT_PATH_REFUSED'; reason = 'path=D:\other-run\gate.log kind=directory' }) 2 'TRANSCRIPT_PATH_REFUSED' }
    'noresult' { 'the chain died'; exit 0 }
    'sleep' { Start-Sleep -Seconds 300; exit 0 }
}
"""

# Test-DvReceiptValid stand-in (-ValidatorScript): logs the receipt it was asked about and prints the verdict FAKE_VALIDATOR_MODE names. advisory is what a production
# receipt gets at best (valid=false by design, DualVenueRunner.psm1 Test-DvReceiptValid); error exits non-zero with no output.
FAKE_VALIDATOR = r"""
[CmdletBinding()]
param([string]$ReceiptPath)
Add-Content -LiteralPath $env:FAKE_VALIDATOR_LOG -Value $ReceiptPath
switch ($env:FAKE_VALIDATOR_MODE) {
    'invalid' { '{"status":"INVALID","valid":false,"reasons":["PLAYBACK_NOT_FROM_EVIDENCE: playback.sourceAdvanced is not what the hashed run log and result re-derive"]}' }
    'incomplete' { '{"status":"INCOMPLETE","valid":false,"reasons":["EVIDENCE_ABSENT: summary.json is not in the evidence"]}' }
    'unknown' { '{"status":"SOMETHING_NEW","valid":true,"reasons":[]}' }
    'nosignal' { '{"status":"NO_SIGNAL","valid":true,"reasons":[]}' }
    'error' { exit 3 }
    'hang' { Start-Sleep -Seconds 30; '{"status":"ADVISORY","valid":false,"reasons":[]}' }
    default { '{"status":"ADVISORY","valid":false,"reasons":["VENUE_ANCHOR_ABSENT"]}' }
}
"""

# Hub-load sampler stand-in: the first call reads one value, every later call another, so a row's start and end differ.
FAKE_HUB_LOAD = r"""
$f = $env:FAKE_HUB_COUNT
$n = $(if (Test-Path -LiteralPath $f) { [int](Get-Content -LiteralPath $f) } else { 0 })
Set-Content -LiteralPath $f -Value ($n + 1)
if ($n -eq 0) { '{"commitGiB":10.5,"cpuPercent":12.5}' } else { '{"commitGiB":11.5,"cpuPercent":40.0}' }
"""


def utc_iso(dt: datetime) -> str:
    return dt.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%f0Z")


def process_start_iso(pid: int) -> str:
    out = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-Command", f"(Get-Process -Id {pid}).StartTime.ToUniversalTime().ToString('o')"],
                         capture_output=True, text=True, timeout=60, stdin=subprocess.DEVNULL)
    return out.stdout.strip()


def pid_alive(pid: int) -> bool:
    out = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True, text=True, timeout=30, stdin=subprocess.DEVNULL)
    return str(pid) in out.stdout


@requires_windows_pwsh
class VenueBaselineTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="um-baseline-")
        self.addCleanup(tmp.cleanup)
        self.case = Path(tmp.name)
        self.state = self.case / ".claude-state"
        self.trend = self.state / "dual-venue" / "baseline-trend.jsonl"
        self.run_dir = self.state / "dual-venue" / "baseline-runs" / "run1"
        self.claims = self.case / "claims"
        self.share = self.case / "share"
        (self.share / "cache").mkdir(parents=True)
        (self.share / "cache" / f"playback-attr-3-cuda-{SHORT}-build.json").write_bytes(MANIFEST_BYTES)
        self.chain = self.case / "fake-chain.ps1"
        self.chain.write_text(FAKE_CHAIN, encoding="utf-8")
        self.hub = self.case / "fake-hub-load.ps1"
        self.hub.write_text(FAKE_HUB_LOAD, encoding="utf-8")
        self.validator = self.case / "fake-validator.ps1"
        self.validator.write_text(FAKE_VALIDATOR, encoding="utf-8")
        self.validator_log = self.case / "validator-calls.log"
        self.chain_log = self.case / "chain-calls.log"
        self.fake_root = self.case / "fake-root"
        self.fake_root.mkdir()

    def env(self, **extra: str) -> dict[str, str]:
        e = dict(os.environ)
        e.update({"FAKE_CHAIN_LOG": str(self.chain_log), "FAKE_ROOT": str(self.fake_root), "FAKE_HUB_COUNT": str(self.case / "hub-count.txt"),
                  "FAKE_VALIDATOR_LOG": str(self.validator_log)})
        e.update(extra)
        return e

    def args(self, *extra: str, share: Path | None = None, commit: str | None = SHA, stub_chain: bool = True, stub_validator: bool = True) -> list[str]:
        a = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(BASELINE), "-TrendFile", str(self.trend), "-RunDir", str(self.run_dir),
             "-AgentShare", str(share or self.share), "-ClaimDir", str(self.claims), "-HubLoadScript", str(self.hub)]
        if stub_chain:       # the plan test leaves the real chain script in place: that is the path the plan must print
            a += ["-ChainScript", str(self.chain)]
        if stub_validator:   # the stub receipts have no admission or hashed evidence, so the REAL validator can only call them INVALID; a test of the real one passes stub_validator=False
            a += ["-ValidatorScript", str(self.validator)]
        if commit:
            a += ["-SourceCommit", commit]
        return a + list(extra)

    def run_baseline(self, *extra: str, mode: str = "ok", validator: str = "advisory", outcome: str = "PASS", timeout: int = 240, **kw) -> subprocess.CompletedProcess:
        return subprocess.run(self.args(*extra, **kw), capture_output=True, text=True, timeout=timeout,
                              env=self.env(FAKE_CHAIN_MODE=mode, FAKE_VALIDATOR_MODE=validator, FAKE_RECEIPT_OUTCOME=outcome), stdin=subprocess.DEVNULL)

    def chain_calls(self) -> list[str]:
        return self.chain_log.read_text(encoding="utf-8").splitlines() if self.chain_log.exists() else []

    def validator_calls(self) -> list[str]:
        return self.validator_log.read_text(encoding="utf-8").splitlines() if self.validator_log.exists() else []

    def trend_rows(self) -> list[dict]:
        return [json.loads(line) for line in self.trend.read_text(encoding="utf-8").splitlines() if line.strip()] if self.trend.exists() else []

    def result(self, stdout: str) -> dict:
        line = [l for l in stdout.splitlines() if l.startswith("BASELINE_RESULT=")]
        self.assertTrue(line, stdout)
        return json.loads(line[-1][len("BASELINE_RESULT="):])

    # ---------------------------------------------------------------- the plan (-WhatIf)
    def test_whatif_plan_names_both_legs_and_both_backends_and_runs_nothing(self) -> None:
        missing_share = self.case / "no-such-share"
        p = self.run_baseline("-WhatIf", share=missing_share, stub_chain=False)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        legs = re.findall(r"BASELINE_LEG (\d)/4 leg=(\S+) card=(\S+) backend=(\S+) role=(\S+)", p.stdout)
        self.assertEqual(len(legs), 4, p.stdout)
        self.assertEqual({(l[1], l[3]) for l in legs}, {(leg, b) for leg in LEG_IDS for b in ("cuda", "cpu")})
        cmds = [l for l in p.stdout.splitlines() if l.startswith("BASELINE_CMD")]
        self.assertEqual(len(cmds), 2, p.stdout)
        for backend, cmd in zip(("cuda", "cpu"), cmds):
            self.assertIn(f"backend={backend}", cmd)
            self.assertIn(f"-Backend {backend}", cmd)
            self.assertIn("Invoke-VenueChain.ps1", cmd)
            self.assertIn("-Venue ultra-magnus", cmd)
            self.assertIn("-PreferQuietWindows", cmd)
            for leg in LEG_IDS:
                self.assertIn(f"{leg}.json", cmd)
        # nothing was created, run or read: no trend file, no run dir, no chain call, no hub-load sample, and a missing share did not matter
        self.assertFalse(self.trend.exists())
        self.assertFalse(self.run_dir.exists())
        self.assertEqual(self.chain_calls(), [])
        self.assertFalse((self.case / "hub-count.txt").exists())

    def test_tdr1_a_chain_transcript_name_that_is_a_directory_is_refused_before_any_chain(self) -> None:
        """VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 (the chain's PR #1000 pass-7 A10 sibling here): <RunDir>\\chain-<backend>.out.txt was written by a throwing WriteAllText AFTER the
        chain ran, so a directory at that name lost every row and BASELINE_RESULT. It is a typed USAGE refusal before any chain, hub-load sample or venue read."""
        for b in ("cuda", "cpu"):
            with self.subTest(b):
                self.setUp()
                (self.run_dir / f"chain-{b}.out.txt").mkdir(parents=True)
                p = self.run_baseline()
                self.assertEqual(p.returncode, 2, p.stdout + p.stderr)
                self.assertRegex(p.stdout, r"BASELINE_EXIT code=2 reason=USAGE detail=TRANSCRIPT_PATH_REFUSED path=.*chain-" + b + r"\.out\.txt kind=directory")
                self.assertEqual(self.chain_calls(), [], "a chain started")
                self.assertFalse((self.case / "hub-count.txt").exists(), "the hub load was sampled")
                self.assertEqual(json.loads((self.run_dir / "baseline-result.json").read_text(encoding="utf-8"))["reason"], "USAGE")
                self.assertTrue((self.run_dir / f"chain-{b}.out.txt").is_dir())

    def test_tdr5_p7_a8_a_chains_own_transcript_refusal_keeps_its_cause_and_its_path(self) -> None:
        """r5 (adversary pass 7 on 30283798, A8): a chain that stopped TRANSCRIPT_PATH_REFUSED (exit 2, an agreeing CHAIN_RESULT) was labelled 'refused its arguments (CHAIN_USAGE)'
        and the refused name was dropped. It keeps reason USAGE (exit 2, as the baseline's own transcript refusal) with the chain's TRANSCRIPT_PATH_REFUSED record and path."""
        p = self.run_baseline(mode="transcript")
        self.assertEqual(p.returncode, 2, p.stdout + p.stderr)
        res = self.result(p.stdout)
        self.assertEqual((res["exitCode"], res["reason"]), (2, "USAGE"), res)
        self.assertIn("TRANSCRIPT_PATH_REFUSED path=", res["detail"], "old: 'the cuda chain refused its arguments (CHAIN_USAGE)'\n" + p.stdout)
        self.assertIn("gate.log kind=directory", res["detail"])
        self.assertNotIn("CHAIN_USAGE", res["detail"])
        self.assertRegex(p.stdout, r"BASELINE_EXIT code=2 reason=USAGE rows=0 detail=TRANSCRIPT_PATH_REFUSED path=.*gate\.log kind=directory")
        self.assertEqual([c["stopReason"] for c in res["chains"]], ["TRANSCRIPT_PATH_REFUSED"], res)

    def test_tdr5_p8_a1_a_later_chains_transcript_refusal_after_a_failed_leg_keeps_its_cause_and_path(self) -> None:
        """r5 (adversary pass 8 on e25ce2c2, A1): the r5 branch ran only while nothing was typed, so a cpu chain's TRANSCRIPT_PATH_REFUSED after the cuda chain's LEG_FAILED
        (which lets the next backend run) was dropped with its path. The first cause still decides the exit (LEG_FAILED, 25); the later refusal and its path are kept in the detail."""
        p = self.run_baseline(mode="legfailtranscript")
        self.assertEqual(p.returncode, 25, p.stdout + p.stderr)
        res = self.result(p.stdout)
        self.assertEqual(res["reason"], "LEG_FAILED", res)
        self.assertIn("TRANSCRIPT_PATH_REFUSED path=", res["detail"], "old: the cpu chain's refusal and its path were dropped\n" + p.stdout)
        self.assertRegex(res["detail"], r"chain-cpu[\\/]+gate\.log kind=directory")
        self.assertEqual([c["stopReason"] for c in res["chains"]], [None, "TRANSCRIPT_PATH_REFUSED"], res)

    def test_tdr5_p8_a7_only_a_not_run_row_names_the_refused_path(self) -> None:
        """r5 (adversary pass 8 on e25ce2c2, A7, minor): the path was taken from ANY row with the verdict (a SKIPPED row naming another run's folder). Only a NOT_RUN refusal row counts."""
        p = self.run_baseline(mode="transcriptskipped")
        self.assertEqual(p.returncode, 2, p.stdout + p.stderr)
        res = self.result(p.stdout)
        self.assertIn("TRANSCRIPT_PATH_REFUSED path=unknown", res["detail"], res)
        self.assertNotIn("other-run", res["detail"], "old: a SKIPPED row's path was published as this chain's refusal\n" + p.stdout)

    def test_r7_p11_a5_a_result_or_rows_file_that_cannot_be_written_never_costs_the_typed_result(self) -> None:
        """r7 (r6 pass 11 A5, = pass 10 A4): the chain's TRANSCRIPT_PATH_REFUSED handoff reached the run's end, and there WriteAllText of baseline-result.json (a directory at that
        name) threw before BASELINE_EXIT, BASELINE_RESULT and the typed exit 2; with baseline-rows.jsonl a directory, WriteAllBytes threw before the preserved exit 25 and the
        appended cpu refusal reached stdout. Both writes are best effort now: the failure is reported on stderr and the typed result and exit stand."""
        cases = (
            # (blocked name, fake chain mode, the typed exit, its reason)
            ("baseline-result.json", "transcript", 2, "USAGE"),
            ("baseline-rows.jsonl", "legfailtranscript", 25, "LEG_FAILED"),
        )
        for blocked, mode, code, reason in cases:
            with self.subTest(blocked=blocked):
                self.setUp()
                (self.run_dir / blocked).mkdir(parents=True)
                p = self.run_baseline(mode=mode)
                self.assertEqual(p.returncode, code, p.stdout + p.stderr)
                res = self.result(p.stdout)
                self.assertEqual((res["exitCode"], res["reason"]), (code, reason), res)
                self.assertIn("TRANSCRIPT_PATH_REFUSED path=", res["detail"], res)
                self.assertRegex(p.stdout, rf"BASELINE_EXIT code={code} reason={reason} ")
                self.assertIn(blocked, p.stderr, "the failed write is reported, not silent")
                self.assertTrue((self.run_dir / blocked).is_dir(), "the blocking directory was touched")

    def test_r7_p11_a5_sibling_a_trend_folder_that_cannot_be_made_never_costs_the_typed_result(self) -> None:
        """r7 (pass 11 A5 sibling sweep, same sink class): a FILE where the trend folder should be. Checked RED-first and it was already green on 79783990 (red-a5-2.txt: the
        folder step does not throw past the typed result), so no code changed for it; this test pins that the run still ends with the typed cause (the cuda LEG_FAILED, exit 25,
        with the cpu chain's transcript refusal in its detail), BASELINE_EXIT on stdout and the run-dir rows copy kept, whatever the trend folder is.
        r12 (pass 19 A1): master refuses a -TrendFile with a file for an ancestor at admission, so the file is made while the cuda chain runs."""
        self.trend = self.state / "blocked" / "baseline-trend.jsonl"
        self._chain_that_first(f"if (-not [IO.File]::Exists('{self.state / 'blocked'}')) {{ [IO.File]::WriteAllText('{self.state / 'blocked'}', 'a file where the trend folder should be') }}")
        p = self.run_baseline(mode="legfailtranscript")
        self.assertTrue((self.state / "blocked").is_file(), "the fixture did not block the trend folder")
        self.assertEqual(p.returncode, 25, p.stdout + p.stderr)
        res = self.result(p.stdout)
        self.assertEqual((res["exitCode"], res["reason"]), (25, "LEG_FAILED"), res)
        self.assertIn("TRANSCRIPT_PATH_REFUSED path=", res["detail"], res)
        self.assertRegex(p.stdout, r"BASELINE_EXIT code=25 reason=LEG_FAILED ")
        self.assertTrue((self.run_dir / "baseline-rows.jsonl").is_file(), "the run-dir rows copy was not kept")

    def _chain_that_first(self, ps: str) -> None:
        # the fake chain behind a wrapper that runs `ps` first: a path that goes bad AFTER the baseline admitted it, while a chain runs
        wrap = self.case / "wrapped-chain.ps1"
        wrap.write_text(f"{ps}\n& ([Environment]::ProcessPath) -NoProfile -NonInteractive -File '{self.chain}' @args\nexit $LASTEXITCODE\n", encoding="utf-8")
        self.chain = wrap

    def test_r8_p12_a4_rows_appended_counts_only_rows_the_trend_file_kept(self) -> None:
        """VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r8 (pass 12 A4): with a LEG_FAILED already typed, a failed trend append was dropped silently and rowsAppended still said
        rows.Count, so a run whose rows reached neither sink (the run-dir copy and the trend file both directories) published rowsAppended=1. rowsAppended now counts the rows
        the trend file took, and the typed detail names the failed append and whether the run-dir copy holds the rows. The first cause still decides the exit (LEG_FAILED, 25).
        r12 (pass 19 A1): master refuses a -TrendFile that is a directory at admission, so the directory is made while the cuda chain runs."""
        cases = (
            # (rows copy blocked, trend blocked, rowsAppended is the produced count, text the detail must carry)
            (True, True, False, "no copy of the rows is on disk"),
            (False, True, False, "baseline-rows.jsonl"),
            (False, False, True, None),   # control: both sinks fine, every row counted, no append failure named
        )
        for rows_blocked, trend_blocked, counted, needle in cases:
            with self.subTest(rows_blocked=rows_blocked, trend_blocked=trend_blocked):
                self.setUp()
                if rows_blocked:
                    (self.run_dir / "baseline-rows.jsonl").mkdir(parents=True)
                if trend_blocked:
                    self._chain_that_first(f"[void][IO.Directory]::CreateDirectory('{self.trend}')")
                p = self.run_baseline(mode="legfailtranscript")
                self.assertEqual(p.returncode, 25, p.stdout + p.stderr)
                res = self.result(p.stdout)
                self.assertEqual(res["reason"], "LEG_FAILED", res)
                produced = int(re.search(r"BASELINE_EXIT code=25 reason=LEG_FAILED rows=(\d+)", p.stdout).group(1))
                self.assertGreater(produced, 0, p.stdout)
                if counted:
                    self.assertEqual(res["rowsAppended"], produced, res)
                    self.assertEqual(len(self.trend_rows()), produced)
                    self.assertNotIn("TREND_APPEND_FAILED", res["detail"], res)
                else:
                    self.assertEqual(res["rowsAppended"], 0, "old: rowsAppended counted rows no trend file took\n" + json.dumps(res))
                    self.assertIn("TREND_APPEND_FAILED", res["detail"], "old: the failed append was dropped under the earlier LEG_FAILED\n" + json.dumps(res))
                    self.assertIn(needle, res["detail"], res)
                    self.assertTrue(res["detail"].startswith("a leg process of the cuda chain"), "the first cause must lead the detail\n" + res["detail"])
                self.assertIn("TRANSCRIPT_PATH_REFUSED path=", res["detail"], res)

    def test_r8_p12_a9_sibling_a_venue_in_another_case_is_the_canonical_venue(self) -> None:
        """r8 (pass 12 A9 sibling, Invoke-VenueBaseline.ps1): ValidateSet('bachelor', 'ultra-magnus') accepts -Venue Ultra-Magnus and kept that spelling for the chain call, the
        claim status read and the ordinal receipt venue check. The venue is the canonical lower-case word after binding."""
        p = self.run_baseline("-Venue", "Ultra-Magnus")
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        calls = self.chain_calls()
        self.assertTrue(calls, p.stdout)
        for c in calls:
            self.assertIn(" venue=ultra-magnus ", c, "old: the chain got the caller's spelling\n" + c)
        self.assertEqual(self.result(p.stdout)["venue"], "ultra-magnus")

    def test_tdr2_a7_a_pre_chain_refusal_prints_its_baseline_result_line_even_when_the_json_cannot_be_written(self) -> None:
        """r1 pass 3 A7: Stop-Baseline (every refusal before a chain) printed BASELINE_EXIT and wrote baseline-result.json, but no BASELINE_RESULT line, so a caller reading stdout
        (the run's own contract) got no typed result, and with baseline-result.json blocked (a directory there) no result at all. The line is on stdout now, the json's content."""
        for blocked in (False, True):
            with self.subTest(blocked=blocked):
                self.setUp()
                (self.run_dir / "chain-cuda.out.txt").mkdir(parents=True)
                if blocked:
                    (self.run_dir / "baseline-result.json").mkdir()
                p = self.run_baseline()
                self.assertEqual(p.returncode, 2, p.stdout + p.stderr)
                res = self.result(p.stdout)
                self.assertEqual((res["exitCode"], res["reason"]), (2, "USAGE"), res)
                self.assertIn("TRANSCRIPT_PATH_REFUSED", res["detail"])
                self.assertIn("chain-cuda.out.txt kind=directory", res["detail"])
                self.assertEqual(self.chain_calls(), [], "a chain started")
                if not blocked:
                    self.assertEqual(json.loads((self.run_dir / "baseline-result.json").read_text(encoding="utf-8")), res)

    def test_tdr2_a2_a_link_put_at_a_chain_transcript_during_the_run_is_never_written_through(self) -> None:
        """r1 pass 3 A2 (this script's sibling): the copy chain-<backend>.out.txt was written by name with WriteAllText, which follows a link, so a link put there while the
        chain ran (to an operator file) truncated its target. The name is pinned for the write now: the link is refused, the target keeps its bytes, and only the copy is lost."""
        operator = self.case / "operator.txt"
        operator.write_text("keep", encoding="utf-8")
        wrap = self.case / "late-link-chain.ps1"
        wrap.write_text("$i = [Array]::IndexOf([string[]]$args, '-RunDir')\n"
                        "$t = Join-Path (Split-Path -Parent ([string]$args[$i + 1])) 'chain-cuda.out.txt'\n"
                        f"if (-not (Test-Path -LiteralPath $t)) {{ try {{ New-Item -ItemType SymbolicLink -Path $t -Target '{operator}' -ErrorAction Stop | Out-Null }} catch {{ }} }}\n"
                        f"& ([Environment]::ProcessPath) -NoProfile -NonInteractive -File '{self.chain}' @args\nexit $LASTEXITCODE\n", encoding="utf-8")
        self.chain = wrap
        p = self.run_baseline()
        if not (self.run_dir / "chain-cuda.out.txt").is_symlink():
            self.skipTest("this host cannot make a file symlink")
        self.assertEqual(operator.read_text(encoding="utf-8"), "keep", "the transcript copy was written through the link\n" + p.stdout + p.stderr)
        self.assertIn("chain transcript write failed for cuda", p.stderr)
        res = self.result(p.stdout)
        self.assertEqual(p.returncode, res["exitCode"], p.stdout + p.stderr)
        self.assertEqual(len(self.chain_calls()), 2, "the cpu chain did not run")

    def test_tdr3_a1_a_junctioned_run_dir_copy_is_pinned_at_its_final_path_and_never_written_through_a_leaf_link(self) -> None:
        """VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r3 (r2 pass 5 A1, this script's sibling): under a junctioned -RunDir the copy's pin refused the link on the way and the copy was
        written BY NAME, unpinned, so a leaf replaced by a link (to an operator file) between the kind check and the write was written through. The pin is taken at the
        folder's FINAL path now and only that path is written. The link is injected right before the write (a mutated copy of the script beside the original)."""
        probe = self.case / "symlink-probe"
        try:
            os.symlink(self.case / "nothing", probe)
            probe.unlink()
        except OSError as e:
            self.skipTest(f"this host cannot make a file symlink: {e}")
        # r7 (hosted CI on c799638d): the junction's target is under the case's own .claude-state, so its FINAL path still passes the -RunDir rule (a LOCAL path under a
        # .claude-state directory); outside it the run was a USAGE refusal on a host whose TEMP is not under .claude-state (it passed only where TEMP is)
        real = self.state / "real-run"
        real.mkdir(parents=True)
        if self.run_dir.exists():
            shutil.rmtree(self.run_dir)
        self.run_dir.parent.mkdir(parents=True, exist_ok=True)
        mk = subprocess.run(["cmd", "/c", "mklink", "/J", str(self.run_dir), str(real)], capture_output=True, text=True)
        if mk.returncode != 0:
            self.skipTest(f"no junction: {mk.stdout}{mk.stderr}")
        operator = self.case / "operator.txt"
        operator.write_text("keep", encoding="utf-8")
        text = BASELINE.read_text(encoding="utf-8")
        anchors = re.findall(r"(?m)^[ \t]*\[IO\.File\]::WriteAllText\(\$(?:P|pp), \$Text\)\r?\n", text)
        self.assertEqual(len(anchors), 1, "mutation anchor changed")
        # (a refused pin had already CREATED the leaf through the junction, OPEN_ALWAYS: the race removes it and puts the link there, as pass 5 A1 describes)
        inject = (f"            try {{ Remove-Item -LiteralPath $P -Force -ErrorAction Stop }} catch {{ }}\n"
                  f"            try {{ New-Item -ItemType SymbolicLink -Path $P -Target '{operator}' -ErrorAction Stop | Out-Null }} catch {{ }}\n")
        mut = DV / f"Invoke-VenueBaseline.mut-tdr3-{os.getpid()}.ps1"
        mut.write_text(text.replace(anchors[0], inject + anchors[0]), encoding="utf-8")
        self.addCleanup(lambda: mut.unlink(missing_ok=True))
        a = self.args()
        a[a.index(str(BASELINE))] = str(mut)
        p = subprocess.run(a, capture_output=True, text=True, timeout=240, env=self.env(FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS"), stdin=subprocess.DEVNULL)
        self.assertEqual(operator.read_text(encoding="utf-8"), "keep", "the transcript copy was written through a link at its leaf\n" + p.stdout + p.stderr)
        res = self.result(p.stdout)
        self.assertEqual(p.returncode, res["exitCode"], p.stdout + p.stderr)
        for b in ("cuda", "cpu"):
            t = real / f"chain-{b}.out.txt"
            self.assertFalse(t.is_symlink(), f"{b}: the leaf was replaced while it was pinned")
            self.assertTrue(t.is_file(), f"{b}: the copy was not written at the pinned path\n" + p.stdout + p.stderr)

    def test_tdr3_a2_invoke_bounded_ends_at_its_not_after_time_in_slices(self) -> None:
        """r2 pass 5 A2 (this script's sibling): Invoke-Bounded waited ONE WaitOne of its whole grant, sampled before the wait, and its transcript-kind preflight had no deadline
        of its own. It takes -NotAfterUtc now and slices the wait, so a worker that hangs past it is given up within a slice of that instant (a 30 s grant, a 1 s end)."""
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
            f"Import-Module '{DV / 'VenueChain.psm1'}' -Force -DisableNameChecking; "
            f"$tok = $null; $perr = $null; $ast = [System.Management.Automation.Language.Parser]::ParseFile('{BASELINE}', [ref]$tok, [ref]$perr); "
            "$f = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Invoke-Bounded' }, $true); . ([scriptblock]::Create($f.Extent.Text)); "
            "$sw = [Diagnostics.Stopwatch]::StartNew(); $r = Invoke-Bounded { Start-Sleep -Seconds 20; 'late' } @() 30 ([DateTime]::UtcNow.AddSeconds(1)); "
            "$t = $sw.Elapsed.TotalSeconds; $c = Invoke-Bounded { 'fast' } @() 30 ([DateTime]::UtcNow.AddSeconds(10)); "
            "\"timedOut=$($r.timedOut) under3=$($t -lt 3.0) over09=$($t -ge 0.9) control=$($c.ok):$($c.value)\""],
            capture_output=True, text=True, timeout=120)
        self.assertIn("timedOut=True under3=True over09=True control=True:fast", out.stdout, out.stdout + out.stderr)

    def test_r9_p14_a1_invoke_bounded_names_the_deadline_cut_it_saw(self) -> None:
        """r9 (the chain's adversary pass 14 A1, this script's siblings :305/:315): Invoke-Bounded's wait that ended on -NotAfterUtc returned the same answer as one its
        $Sec cap ended, so the caller judged it by reading the wall clock AGAIN, and a clock stepped back made a deadline cut a USAGE refusal. It now says which end it saw
        (deadlineCut, from the clock reading that ended the wait). Control: a cut by $Sec with the deadline far away is not the deadline's."""
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
            f"Import-Module '{DV / 'VenueChain.psm1'}' -Force -DisableNameChecking; "
            f"$tok = $null; $perr = $null; $ast = [System.Management.Automation.Language.Parser]::ParseFile('{BASELINE}', [ref]$tok, [ref]$perr); "
            "$f = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Invoke-Bounded' }, $true); . ([scriptblock]::Create($f.Extent.Text)); "
            "$d = Invoke-Bounded { Start-Sleep -Seconds 20; 'late' } @() 30 ([DateTime]::UtcNow.AddSeconds(1)); "
            "$c = Invoke-Bounded { Start-Sleep -Seconds 20; 'late' } @() 1 ([DateTime]::UtcNow.AddMinutes(10)); "
            "\"d=$($d.timedOut):$($d.deadlineCut) c=$($c.timedOut):$($c.deadlineCut)\""],
            capture_output=True, text=True, timeout=120)
        self.assertIn("d=True:True c=True:False", out.stdout, "old: d=True: (no cause)\n" + out.stdout + out.stderr)

    def test_r10_p16_a1_invoke_bounded_keeps_a_late_answer_for_its_caller(self) -> None:
        """r10 (the chain's adversary pass 16 A1, this script's siblings :136/:143/:313/:327): an answer that came after $Sec (the caller descheduled past its grant) was
        disposed unread, so the kind worker's '#DEADLINE' (a forward step it saw, undone before the caller looked) was lost and a full 30 s grant read USAGE
        (TRANSCRIPT_PATH_REFUSED kind=unanswered) instead of BASELINE_CAP_EXCEEDED (exit 24). A worker that completed after the wait loop's last slice was abandoned unread
        the same way. Both are still refused as late (ok=false, timedOut), and the value they carried is now handed back. The caller's pause is a fixture: 1.5 s injected
        after the wait loop of the production function. Control: an answer within $Sec is ok, and a worker still running when the caller looks is abandoned (no value)."""
        text = BASELINE.read_text(encoding="utf-8")
        tok = "# VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r2 (r1 pass 3 A4 sibling): an answer is used only when"   # the first line after the wait loop
        self.assertEqual(text.count(tok), 1, "seam anchor changed")
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
            f"Import-Module '{DV / 'VenueChain.psm1'}' -Force -DisableNameChecking; "
            f"$tok = $null; $perr = $null; $ast = [System.Management.Automation.Language.Parser]::ParseFile('{BASELINE}', [ref]$tok, [ref]$perr); "
            "$f = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Invoke-Bounded' }, $true); "
            f". ([scriptblock]::Create($f.Extent.Text.Replace('{tok}', 'Start-Sleep -Milliseconds 1500 {tok}'))); "
            "$late = Invoke-Bounded { '#DEADLINE' } @() 1 ([DateTime]::UtcNow.AddMinutes(10)); "
            "$after = Invoke-Bounded { Start-Sleep -Milliseconds 400; '#DEADLINE' } @() 30 ([DateTime]::UtcNow.AddMilliseconds(200)); "
            "$hung = Invoke-Bounded { Start-Sleep -Seconds 20; 'x' } @() 1 ([DateTime]::UtcNow.AddMinutes(10)); "
            ". ([scriptblock]::Create($f.Extent.Text)); $ok = Invoke-Bounded { 'fast' } @() 30 ([DateTime]::UtcNow.AddMinutes(10)); "
            "\"late=$($late.ok):$($late.timedOut):$($late.value) after=$($after.ok):$($after.deadlineCut):$($after.value) hung=$($hung.ok):$($null -eq $hung.value) ok=$($ok.ok):$($ok.value)\""],
            capture_output=True, text=True, timeout=120)
        self.assertIn("late=False:True:#DEADLINE after=False:True:#DEADLINE hung=False:True ok=True:fast", out.stdout,
                      "old: late=False:True: (the value dropped), after=False:True: (abandoned unread)\n" + out.stdout + out.stderr)

    def test_r9_p12_a5_a_kind_check_its_floored_allowance_ended_is_the_cap_stop(self) -> None:
        """r9 (adversary pass 12 A5, and pass 14 A1's sibling :318): the transcript-kind grant is the whole seconds left before the deadline (30 s cap). A worker that did not
        answer within a grant SHORTER than the cap was cut by the deadline's room, yet with the fraction of a second the floor left the caller read UtcNow < deadline and
        refused it as USAGE (TRANSCRIPT_PATH_REFUSED kind=unanswered, exit 2). It is the cap's stop now: BASELINE_CAP_EXCEEDED, exit 24, and no chain runs."""
        text = BASELINE.read_text(encoding="utf-8")
        anchors = re.findall(r"(?m)^[ \t]*\$tp = Join-Path \$Dir \"chain-\$b\.out\.txt\"\r?\n", text)
        self.assertEqual(len(anchors), 1, "mutation anchor changed")
        mut = DV / f"Invoke-VenueBaseline.mut-r9p12a5-{os.getpid()}.ps1"
        mut.write_text(text.replace(anchors[0], "        Start-Sleep -Seconds 60   # TEST FIXTURE: the -RunDir share stalls\n" + anchors[0]), encoding="utf-8")
        self.addCleanup(lambda: mut.unlink(missing_ok=True))
        a = self.args("-MaxTotalSec", "12", "-KillGraceSec", "0")
        a[a.index(str(BASELINE))] = str(mut)
        p = subprocess.run(a, capture_output=True, text=True, timeout=180, env=self.env(FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS"), stdin=subprocess.DEVNULL)
        self.assertEqual(p.returncode, EXIT["BASELINE_CAP_EXCEEDED"], "old: USAGE (2), TRANSCRIPT_PATH_REFUSED kind=unanswered\n" + p.stdout + p.stderr)
        self.assertNotIn("TRANSCRIPT_PATH_REFUSED", p.stdout)
        self.assertEqual(self.chain_calls(), [])

    def test_r10_p15_a3_a_stalled_transcript_copy_never_spends_the_next_chains_budget(self) -> None:
        """r10 (adversary pass 15 A3, introduced): the cuda chain's transcript copy ran on a fresh 30 s grant BEFORE the cpu chain started, whose -DeadlineUtc is the run's
        one deadline, so a copy whose folder lookup stalled spent the cpu chain's budget: cpu skipped, BASELINE_CAP_EXCEEDED. The copies are written after the LAST chain
        now, each on a grant of -ProbeTimeoutSec: both chains run and a stalled copy costs only itself (one stderr line). The stall is a fixture (40 s before the pin)."""
        text = BASELINE.read_text(encoding="utf-8")
        anchor = "        $rc = [VenueLegSpecNative]::PinFinalBy($P, [string[]]@(), $QpcEnd, $UtcEnd, [ref]$h, [ref]$pp, [ref]$e)\n"
        self.assertEqual(text.count(anchor), 1, "mutation anchor changed")
        mut = DV / f"Invoke-VenueBaseline.mut-r10p15a3-{os.getpid()}.ps1"
        mut.write_text(text.replace(anchor, "        Start-Sleep -Seconds 40   # TEST FIXTURE: the copy's folder lookup stalls\n" + anchor), encoding="utf-8")
        self.addCleanup(lambda: mut.unlink(missing_ok=True))
        a = self.args("-MaxTotalSec", "25", "-KillGraceSec", "0", "-ProbeTimeoutSec", "5")
        a[a.index(str(BASELINE))] = str(mut)
        p = subprocess.run(a, capture_output=True, text=True, timeout=240, env=self.env(FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS"), stdin=subprocess.DEVNULL)
        self.assertNotEqual(p.returncode, EXIT["BASELINE_CAP_EXCEEDED"], "old: the cuda copy spent the cpu chain's budget\n" + p.stdout + p.stderr)
        self.assertIn("BASELINE_CHAIN backend=cpu start", p.stdout, p.stdout + p.stderr)
        self.assertEqual(sum("cpu" in c for c in self.chain_calls()), 1, self.chain_calls())
        self.assertIn("chain transcript write failed for cuda", p.stderr, "the stalled copy is reported, not silent")
        res = self.result(p.stdout)
        self.assertEqual(p.returncode, res["exitCode"], p.stdout + p.stderr)

    def test_tdr1_r1_a10_a_chain_transcript_directory_made_during_the_run_costs_only_the_copy(self) -> None:
        """r1 adversary A10: the transcript was written by a throwing WriteAllText after the chain ran, so a directory made at chain-cuda.out.txt while the cuda chain ran threw
        away that chain's rows, the cpu chain and BASELINE_RESULT. The copy is best-effort now (one stderr line); the result is read from the captured stdout."""
        wrap = self.case / "late-dir-chain.ps1"
        wrap.write_text("$i = [Array]::IndexOf([string[]]$args, '-RunDir')\n"
                        "New-Item -ItemType Directory -Force -Path (Join-Path (Split-Path -Parent ([string]$args[$i + 1])) 'chain-cuda.out.txt') | Out-Null\n"
                        f"& ([Environment]::ProcessPath) -NoProfile -NonInteractive -File '{self.chain}' @args\nexit $LASTEXITCODE\n", encoding="utf-8")
        self.chain = wrap
        p = self.run_baseline()
        self.assertTrue((self.run_dir / "chain-cuda.out.txt").is_dir(), p.stdout + p.stderr)
        self.assertIn("chain transcript write failed for cuda", p.stderr)
        res = self.result(p.stdout)
        self.assertEqual(p.returncode, res["exitCode"], p.stdout + p.stderr)
        self.assertEqual(len(self.chain_calls()), 2, "the cpu chain did not run after the cuda transcript was lost")
        self.assertTrue((self.run_dir / "chain-cpu.out.txt").is_file())

    def test_whatif_default_venue_is_ultra_magnus(self) -> None:
        p = self.run_baseline("-WhatIf")
        self.assertIn("BASELINE_PLAN venue=ultra-magnus", p.stdout)

    # ---------------------------------------------------------------- roles come from venues.json
    def test_role_for_ultra_magnus_is_supplementary_from_venues_json(self) -> None:
        table = json.loads(VENUES.read_text(encoding="utf-8"))
        self.assertEqual(table["roles"]["DUAL-VENUE-DISPLAY-MATRIX-1"]["ultra-magnus"], "supplementary")
        p = self.run_baseline("-WhatIf")
        roles = {m for m in re.findall(r"role=(\S+)", p.stdout)}
        self.assertEqual(roles, {"supplementary"}, p.stdout)

    def test_role_is_read_from_the_table_not_hardcoded(self) -> None:
        # Bachelor is ACCEPTANCE for the display-matrix card and falls back to defaultRole (supplementary) for the look card: the table says so, the runner follows.
        p = self.run_baseline("-WhatIf", "-Venue", "bachelor")
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        by_leg: dict[tuple[str, str], str] = {}   # (leg id, backend) -> the role the plan printed for it, filled from the BASELINE_LEG lines just below
        for leg, backend, role in re.findall(r"leg=(\S+) card=\S+ backend=(\S+) role=(\S+)", p.stdout):
            by_leg[(leg, backend)] = role
        self.assertEqual(by_leg[("m16-1243-display-fullscreen-s1", "cuda")], "acceptance")
        self.assertEqual(by_leg[("m16-1243-look", "cuda")], "supplementary")
        # and a table that turns ultra-magnus into the acceptance venue for that card changes the plan
        table = json.loads(VENUES.read_text(encoding="utf-8"))
        table["roles"]["DUAL-VENUE-DISPLAY-MATRIX-1"]["ultra-magnus"] = "acceptance"
        alt = self.case / "venues-alt.json"
        alt.write_text(json.dumps(table), encoding="utf-8")
        p2 = self.run_baseline("-WhatIf", "-VenueTablePath", str(alt))
        self.assertIn("leg=m16-1243-display-fullscreen-s1 card=DUAL-VENUE-DISPLAY-MATRIX-1 backend=cuda role=acceptance", p2.stdout)

    def test_the_standard_legs_are_unchanged_and_venue_roles_untouched(self) -> None:
        table = json.loads(VENUES.read_text(encoding="utf-8"))
        for card, roles in table["roles"].items():
            self.assertEqual(roles, {"bachelor": "acceptance", "ultra-magnus": "supplementary"}, card)
        self.assertEqual(table["defaultRole"], "supplementary")

    # ---------------------------------------------------------------- the source commit default
    def test_default_source_commit_is_fork_master(self) -> None:
        repo = self.case / "repo"
        repo.mkdir()
        git = lambda *a: subprocess.run(["git", "-C", str(repo), *a], capture_output=True, text=True, check=True, stdin=subprocess.DEVNULL).stdout.strip()
        git("init", "-q")
        git("config", "user.email", "unit@example.invalid")
        git("config", "user.name", "unit")
        (repo / "f.txt").write_text("x", encoding="utf-8")
        git("add", "f.txt")
        git("commit", "-q", "-m", "one")
        head = git("rev-parse", "HEAD")
        unresolved = self.run_baseline("-WhatIf", "-RepoRoot", str(repo), commit=None)
        self.assertEqual(unresolved.returncode, EXIT["SOURCE_COMMIT_UNRESOLVED"], unresolved.stdout + unresolved.stderr)
        self.assertIn("reason=SOURCE_COMMIT_UNRESOLVED", unresolved.stdout)
        git("update-ref", "refs/remotes/fork/master", head)
        ok = self.run_baseline("-WhatIf", "-RepoRoot", str(repo), commit=None)
        self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
        self.assertIn(f"sourceCommit={head}", ok.stdout)

    # ---------------------------------------------------------------- the trend lines
    def test_a_run_appends_one_line_per_leg_with_every_field(self) -> None:
        p = self.run_baseline()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        rows = self.trend_rows()
        self.assertEqual(len(rows), 4, p.stdout)
        self.assertEqual({(r["leg"], r["backend"]) for r in rows}, {(leg, b) for leg in LEG_IDS for b in ("cuda", "cpu")})
        for r in rows:
            for key in ("utc", "venue", "role", "sourceCommit", "leg", "backend", "fps", "drops", "stall", "receiptPath", "hubLoad", "status", "outcome"):
                self.assertIn(key, r, key)
            self.assertEqual(r["venue"], "ultra-magnus")
            self.assertEqual(r["role"], "supplementary")
            self.assertEqual(r["sourceCommit"], SHA)
            self.assertRegex(r["utc"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$")
            self.assertEqual(r["status"], "RAN")
            self.assertEqual(r["outcome"], "PASS")
            self.assertTrue(Path(r["receiptPath"]).is_file(), r["receiptPath"])
            # the receipt went through the validator and the row carries its verdict: ADVISORY is the best a production receipt can be (valid=false by design), and the only
            # kind whose figures are copied (INVALID / INCOMPLETE / a validator error are refused: test_a_receipt_the_validator_refuses_...)
            self.assertEqual(r["receiptVerification"]["status"], "ADVISORY", r["receiptVerification"])
            self.assertIs(r["receiptVerification"]["valid"], False)
            # the hub-VM load, sampled at the start AND the end of the run (the stub reads 10.5/12.5 first, 11.5/40.0 after)
            hl = r["hubLoad"]
            self.assertEqual((hl["start"]["commitGiB"], hl["start"]["cpuPercent"]), (10.5, 12.5))
            self.assertEqual((hl["end"]["commitGiB"], hl["end"]["cpuPercent"]), (11.5, 40.0))
        # the figures are the receipt's own, verbatim
        cpu = next(r for r in rows if r["backend"] == "cpu")
        cuda = next(r for r in rows if r["backend"] == "cuda")
        self.assertEqual(cpu["fps"]["cpuPaceTimelineFps"], 11.185)
        self.assertEqual(cuda["fps"]["presentMonFpsEquivalentMean"], 59.9)
        self.assertEqual(cuda["fps"]["nativeFps"], 23.976)
        self.assertEqual(cpu["drops"]["skippedOrUnpresentedRatio"], 0.35058430717863104)
        self.assertEqual(cuda["drops"]["gpuFramesTotal"], 600)
        self.assertEqual(cpu["drops"]["sourceAdvanced"], 600)
        self.assertEqual(cpu["stall"]["presentMonTemporalMaxGapMs"], 41.7)
        # the chain was called once per backend, with the staged manifest's sha, the commit, -PreferQuietWindows and a deadline
        calls = self.chain_calls()
        self.assertEqual([c.split()[1] for c in calls], ["backend=cuda", "backend=cpu"])
        for c in calls:
            self.assertIn(f"manifest={MANIFEST_SHA}", c)
            self.assertIn(f"commit={SHA}", c)
            self.assertIn("prefer=True", c)
            self.assertIn("venue=ultra-magnus", c)
            self.assertRegex(c, r"deadline=\d{4}-\d\d-\d\dT")
        res = self.result(p.stdout)
        self.assertEqual((res["exitCode"], res["reason"], res["rowsAppended"]), (0, "OK", 4))

    def test_a_second_run_appends_instead_of_overwriting(self) -> None:
        self.assertEqual(self.run_baseline().returncode, 0)
        (self.case / "hub-count.txt").unlink()
        self.assertEqual(self.run_baseline().returncode, 0)
        self.assertEqual(len(self.trend_rows()), 8)

    def test_a_dead_leg_still_gets_a_row_with_no_figures(self) -> None:
        p = self.run_baseline(mode="legfail")
        self.assertEqual(p.returncode, EXIT["LEG_FAILED"], p.stdout + p.stderr)
        rows = self.trend_rows()
        self.assertEqual(len(rows), 4)       # both chains still ran: a dead leg does not stop the other backend
        self.assertTrue(all(r["status"] == "LEG_FAILED" and r["outcome"] == "INVALID" and r["receiptPath"] is None and r["fps"] is None for r in rows), rows)
        self.assertIn("reason=LEG_FAILED", p.stdout)

    # ---------------------------------------------------------------- the chain's exit code gates every row (evidence-completeness guard)
    def assert_no_ran_row_and_no_figures(self, rows: list[dict], expected: int) -> None:
        self.assertEqual(len(rows), expected, rows)
        for r in rows:
            self.assertEqual(r["status"], "EVIDENCE_INCOMPLETE", r)
            self.assertEqual(r["outcome"], "INVALID", r)
            self.assertTrue(r["failure"], r)
            self.assertTrue(r["fps"] is None and r["drops"] is None and r["stall"] is None, r)

    def test_a_chain_exit_that_disagrees_with_its_chain_result_records_no_ran_row(self) -> None:
        p = self.run_baseline(mode="mismatch")      # CHAIN_RESULT says exitCode 0, the process exits 7
        self.assertEqual(p.returncode, EXIT["CHAIN_FAILED"], p.stdout + p.stderr)
        self.assertIn("reason=CHAIN_FAILED", p.stdout)
        self.assert_no_ran_row_and_no_figures(self.trend_rows(), 2)
        self.assertEqual(len(self.chain_calls()), 1)      # an untrusted chain stops the plan: the cpu chain never started

    def test_an_undocumented_chain_exit_records_no_ran_row(self) -> None:
        p = self.run_baseline(mode="undocumented")      # CHAIN_RESULT and the process agree on 9, which the chain never documents
        self.assertEqual(p.returncode, EXIT["CHAIN_FAILED"], p.stdout + p.stderr)
        self.assert_no_ran_row_and_no_figures(self.trend_rows(), 2)

    def test_a_ran_leg_with_no_readable_receipt_is_an_incomplete_row_and_a_failed_run(self) -> None:
        p = self.run_baseline(mode="noreceipt")
        self.assertEqual(p.returncode, EXIT["LEG_FAILED"], p.stdout + p.stderr)
        self.assertIn("reason=LEG_FAILED", p.stdout)
        self.assert_no_ran_row_and_no_figures(self.trend_rows(), 4)      # a dead receipt does not stop the other backend

    def test_a_clean_chain_rows_carry_no_failure_text(self) -> None:
        self.assertEqual(self.run_baseline().returncode, 0)
        self.assertTrue(all(r["failure"] is None and r["status"] == "RAN" for r in self.trend_rows()))

    # ---------------------------------------------------------------- r5 B1: a receipt the validator refuses yields no figures
    def test_a_receipt_the_validator_refuses_yields_no_figures_and_a_typed_failure(self) -> None:
        # exit-0 chain, readable receipt with figures, the validator says INVALID / INCOMPLETE / (errors) / (a status nobody documented): every one fails closed
        for verdict, status, token in (("invalid", "EVIDENCE_INVALID", "EVIDENCE_INVALID"), ("incomplete", "EVIDENCE_INCOMPLETE", "EVIDENCE_INCOMPLETE"),
                                       ("error", "EVIDENCE_INCOMPLETE", "EVIDENCE_INCOMPLETE"), ("unknown", "EVIDENCE_INCOMPLETE", "EVIDENCE_INCOMPLETE")):
            with self.subTest(verdict=verdict):
                self.trend.unlink(missing_ok=True)
                p = self.run_baseline(validator=verdict)
                self.assertEqual(p.returncode, EXIT["LEG_FAILED"], p.stdout + p.stderr)
                rows = self.trend_rows()
                self.assertEqual(len(rows), 4, rows)
                for r in rows:
                    self.assertEqual((r["status"], r["outcome"]), (status, "INVALID"), r)
                    self.assertTrue(str(r["failure"]).startswith(token), r)
                    self.assertTrue(r["fps"] is None and r["drops"] is None and r["stall"] is None, r)
                self.assertTrue(len(self.validator_calls()) >= 4, self.validator_calls())

    def test_the_real_validator_refuses_the_stub_receipts_so_no_figures_reach_the_trend(self) -> None:
        # no -ValidatorScript: the evidence-bearing validator itself runs (with the repo root), and a stub receipt has no admission or hashed evidence
        p = self.run_baseline(stub_validator=False)
        self.assertEqual(p.returncode, EXIT["LEG_FAILED"], p.stdout + p.stderr)
        rows = self.trend_rows()
        self.assertEqual(len(rows), 4, rows)
        for r in rows:
            self.assertIn(r["status"], ("EVIDENCE_INVALID", "EVIDENCE_INCOMPLETE"), r)
            self.assertNotEqual(r["status"], "RAN", r)
            self.assertTrue(r["fps"] is None and r["drops"] is None and r["stall"] is None, r)
            self.assertIn(r["receiptVerification"]["status"], ("INVALID", "INCOMPLETE"), r)

    # ---------------------------------------------------------------- r6b B1-R: a receipt that is not a PASS/FAIL measurement yields no figures
    def assert_typed_no_figure_rows(self, rows: list[dict], token: str, outcome: str) -> None:
        self.assertEqual(len(rows), 4, rows)
        for r in rows:
            self.assertNotEqual(r["status"], "RAN", r)
            self.assertTrue(str(r["failure"]).startswith(token), r)
            self.assertEqual(r["outcome"], outcome, r)      # the receipt's own outcome, not a rewritten one
            self.assertTrue(r["fps"] is None and r["drops"] is None and r["stall"] is None, r)

    def test_a_writer_refused_receipt_with_metrics_reads_no_signal_and_yields_no_figures(self) -> None:
        # exit-0 chain, RAN legs, receipt outcome INVALID (the tracked writer rewrote a PASS/FAIL it refuses) with its metrics kept, and the read-side validator
        # returns NO_SIGNAL valid=true for any non-PASS/FAIL outcome (DualVenueRunner.psm1 Test-DvReceiptValid). NO_SIGNAL must not carry the refused run's figures.
        p = self.run_baseline(validator="nosignal", outcome="INVALID")
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)      # an unmeasured run still exits 0 (BASELINE-EXIT-NO-MEASUREMENT-1 owns that code), but its reason is NO_MEASUREMENT, never OK (test_i3_*)
        rows = self.trend_rows()
        self.assert_typed_no_figure_rows(rows, "RECEIPT_NO_SIGNAL", "INVALID")
        for r in rows:
            self.assertEqual(r["receiptVerification"]["status"], "NO_SIGNAL", r)

    def test_a_no_signal_verdict_yields_no_figures_even_on_a_pass_outcome(self) -> None:
        self.assert_typed_no_figure_rows(self.run_baseline_rows(validator="nosignal", outcome="PASS"), "RECEIPT_NO_SIGNAL", "PASS")

    def test_a_non_pass_fail_outcome_yields_no_figures_whatever_the_verdict(self) -> None:
        for verdict in ("advisory", "nosignal"):
            with self.subTest(verdict=verdict):
                self.trend.unlink(missing_ok=True)
                rows = self.run_baseline_rows(validator=verdict, outcome="DEVICE_UNAVAILABLE")
                self.assert_typed_no_figure_rows(rows, "RECEIPT_NO_SIGNAL" if verdict == "nosignal" else "RECEIPT_OUTCOME_DEVICE_UNAVAILABLE", "DEVICE_UNAVAILABLE")

    def test_a_fail_outcome_with_an_advisory_verdict_keeps_its_figures(self) -> None:
        rows = self.run_baseline_rows(validator="advisory", outcome="FAIL")
        self.assertEqual(len(rows), 4, rows)
        for r in rows:
            self.assertEqual((r["status"], r["outcome"], r["failure"]), ("RAN", "FAIL", None), r)
            self.assertIsNotNone(r["fps"], r)
            self.assertIsNotNone(r["drops"], r)
            self.assertIsNotNone(r["stall"], r)

    def run_baseline_rows(self, **kw) -> list[dict]:
        p = self.run_baseline(**kw)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        return self.trend_rows()

    # ---------------------------------------------------------------- r5 B2: a non-zero chain exit yields no figures, documented and agreeing or not
    def test_a_documented_nonzero_chain_exit_after_a_ran_leg_yields_no_figures(self) -> None:
        p = self.run_baseline(mode="ranfail")      # leg 1 RAN with a readable receipt, leg 2 died: CHAIN_RESULT exitCode 7 and the process exits 7
        self.assertEqual(p.returncode, EXIT["LEG_FAILED"], p.stdout + p.stderr)
        rows = self.trend_rows()
        self.assertEqual(len(rows), 4, rows)      # both chains ran: a dead leg does not stop the other backend
        ran_legs = [r for r in rows if r["leg"] == LEG_IDS[0]]
        self.assertEqual(len(ran_legs), 2, rows)
        for r in ran_legs:
            self.assertEqual((r["status"], r["outcome"]), ("EVIDENCE_INCOMPLETE", "INVALID"), r)
            self.assertIn("non-zero exit", r["failure"], r)
            self.assertTrue(r["fps"] is None and r["drops"] is None and r["stall"] is None, r)
        for r in rows:
            self.assertNotEqual(r["status"], "RAN", r)
            self.assertTrue(r["fps"] is None and r["drops"] is None and r["stall"] is None, r)
        self.assertEqual(self.validator_calls(), [], "a nonzero chain's receipts are never read")

    def test_a_documented_deadline_exit_after_a_ran_leg_yields_no_figures(self) -> None:
        p = self.run_baseline(mode="randeadline")      # leg 1 RAN with a readable receipt, then the chain hit its deadline: exit 3 on both sides
        self.assertEqual(p.returncode, EXIT["BASELINE_CAP_EXCEEDED"], p.stdout + p.stderr)
        rows = self.trend_rows()
        self.assertEqual(len(rows), 1, rows)
        self.assertEqual((rows[0]["status"], rows[0]["outcome"]), ("EVIDENCE_INCOMPLETE", "INVALID"), rows[0])
        self.assertIn("non-zero exit", rows[0]["failure"], rows[0])
        self.assertTrue(rows[0]["fps"] is None and rows[0]["drops"] is None and rows[0]["stall"] is None, rows[0])
        self.assertEqual(self.validator_calls(), [])

    # ---------------------------------------------------------------- r5 B3: -WhatIf never fetches, and a fetch is bounded by the cap
    def make_fetch_fixture(self, sleep_sec: int) -> dict[str, str]:
        repo = self.case / "repo"
        repo.mkdir()
        git = lambda *a: subprocess.run(["git", "-C", str(repo), *a], capture_output=True, text=True, check=True, stdin=subprocess.DEVNULL).stdout.strip()
        git("init", "-q")
        git("config", "user.email", "unit@example.invalid")
        git("config", "user.name", "unit")
        (repo / "f.txt").write_text("x", encoding="utf-8")
        git("add", "f.txt")
        git("commit", "-q", "-m", "one")
        git("update-ref", "refs/remotes/fork/master", git("rev-parse", "HEAD"))
        stub_ps1 = self.case / "git-stub.ps1"
        stub_ps1.write_text('Add-Content -LiteralPath $env:GIT_STUB_LOG -Value ("FETCH pid=$PID args=" + ($args -join " "))\n'
                            'Start-Sleep -Seconds ([int]$env:GIT_STUB_SLEEP)\n', encoding="utf-8")
        stub_cmd = self.case / "git-stub.cmd"
        stub_cmd.write_text(f'@echo off\r\n"{PWSH}" -NoProfile -NonInteractive -File "{stub_ps1}" %*\r\n', encoding="ascii")
        return {"repo": str(repo), "cmd": str(stub_cmd), "log": str(self.case / "git-stub.log"), "sleep": str(sleep_sec)}

    def fetch_args(self, fx: dict[str, str], *extra: str) -> list[str]:
        return self.args("-RepoRoot", fx["repo"], "-GitExe", fx["cmd"], "-Fetch", *extra, commit=None)

    def fetch_env(self, fx: dict[str, str]) -> dict[str, str]:
        return self.env(FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", GIT_STUB_LOG=fx["log"], GIT_STUB_SLEEP=fx["sleep"])

    def test_whatif_with_fetch_never_invokes_git_fetch(self) -> None:
        fx = self.make_fetch_fixture(sleep_sec=120)
        t0 = time.monotonic()
        p = subprocess.run(self.fetch_args(fx, "-WhatIf"), capture_output=True, text=True, timeout=120, env=self.fetch_env(fx), stdin=subprocess.DEVNULL)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("BASELINE_PLAN", p.stdout)
        self.assertFalse(Path(fx["log"]).exists(), "-WhatIf ran git fetch")
        self.assertLess(time.monotonic() - t0, 30)

    def test_a_fetch_that_outlives_the_cap_is_killed_and_typed(self) -> None:
        fx = self.make_fetch_fixture(sleep_sec=120)
        t0 = time.monotonic()
        p = subprocess.run(self.fetch_args(fx, "-MaxTotalSec", "10", "-KillGraceSec", "0"), capture_output=True, text=True, timeout=120, env=self.fetch_env(fx),
                           stdin=subprocess.DEVNULL)
        elapsed = time.monotonic() - t0
        self.assertEqual(p.returncode, EXIT["FETCH_TIMEOUT"], p.stdout + p.stderr)
        self.assertIn("reason=FETCH_TIMEOUT", p.stdout)
        self.assertLess(elapsed, 30, "the runner waited past its cap for a stalled git fetch (the stub sleeps 120 s)")
        calls = Path(fx["log"]).read_text(encoding="utf-8").splitlines()
        self.assertEqual(len(calls), 1, calls)
        pid = int(re.search(r"pid=(\d+)", calls[0]).group(1))
        deadline = time.monotonic() + 15
        while pid_alive(pid) and time.monotonic() < deadline:
            time.sleep(0.5)
        self.assertFalse(pid_alive(pid), "the fetch process outlived the cap")
        self.assertEqual(self.chain_calls(), [])
        self.assertFalse(self.trend.exists())

    def test_a_fetch_that_returns_in_time_is_run_once_and_the_baseline_proceeds(self) -> None:
        fx = self.make_fetch_fixture(sleep_sec=0)
        p = subprocess.run(self.fetch_args(fx, "-BuildManifestSha256", "c" * 64), capture_output=True, text=True, timeout=240, env=self.fetch_env(fx), stdin=subprocess.DEVNULL)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(len(Path(fx["log"]).read_text(encoding="utf-8").splitlines()), 1)
        self.assertIn("fetch --quiet fork master", Path(fx["log"]).read_text(encoding="utf-8"))
        self.assertEqual(len(self.chain_calls()), 2)

    # ---------------------------------------------------------------- typed refusals
    def test_busy_agent_exits_typed_and_never_calls_the_chain(self) -> None:
        self.claims.mkdir(parents=True)
        expires = datetime.now(timezone.utc) + timedelta(hours=3)
        (self.claims / "ultra-magnus.claim.json").write_text(json.dumps({
            "schema": "mlv-app/venue-claim/v1", "venue": "ultra-magnus", "ownerPid": os.getpid(), "ownerCreatedUtc": process_start_iso(os.getpid()),
            "host": os.environ.get("COMPUTERNAME", ""), "runDir": "C:\\elsewhere\\lane-OTHER", "purpose": "fixture", "claimedUtc": utc_iso(datetime.now(timezone.utc)),
            "expiresUtc": utc_iso(expires), "nonce": "fixture-nonce"}), encoding="utf-8")
        p = self.run_baseline()
        self.assertEqual(p.returncode, EXIT["AGENT_BUSY"], p.stdout + p.stderr)
        self.assertIn("reason=AGENT_BUSY", p.stdout)
        self.assertEqual(self.chain_calls(), [])
        self.assertFalse(self.trend.exists())
        self.assertEqual(self.result_file()["reason"], "AGENT_BUSY")

    def test_a_stale_claim_is_not_busy(self) -> None:
        self.claims.mkdir(parents=True)
        (self.claims / "ultra-magnus.claim.json").write_text(json.dumps({
            "schema": "mlv-app/venue-claim/v1", "venue": "ultra-magnus", "ownerPid": 999999, "ownerCreatedUtc": "2026-01-01T00:00:00.0000000Z",
            "host": os.environ.get("COMPUTERNAME", ""), "runDir": "C:\\elsewhere\\lane-DEAD", "purpose": "fixture", "claimedUtc": "2026-01-01T00:00:00.0000000Z",
            "expiresUtc": utc_iso(datetime.now(timezone.utc) + timedelta(hours=3)), "nonce": "dead"}), encoding="utf-8")
        p = self.run_baseline()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)

    def test_unreachable_share_exits_typed(self) -> None:
        p = self.run_baseline(share=self.case / "no-such-share")
        self.assertEqual(p.returncode, EXIT["SHARE_UNREACHABLE"], p.stdout + p.stderr)
        self.assertIn("reason=SHARE_UNREACHABLE", p.stdout)
        self.assertEqual(self.chain_calls(), [])

    def test_unstaged_build_exits_typed_and_a_given_manifest_skips_the_lookup(self) -> None:
        (self.share / "cache" / f"playback-attr-3-cuda-{SHORT}-build.json").unlink()
        p = self.run_baseline()
        self.assertEqual(p.returncode, EXIT["BUILD_NOT_STAGED"], p.stdout + p.stderr)
        self.assertIn("reason=BUILD_NOT_STAGED", p.stdout)
        self.assertEqual(self.chain_calls(), [])
        given = "c" * 64
        p2 = self.run_baseline("-BuildManifestSha256", given)
        self.assertEqual(p2.returncode, 0, p2.stdout + p2.stderr)
        self.assertTrue(all(f"manifest={given}" in c for c in self.chain_calls()))

    def test_r12_a_build_of_another_commit_at_the_12_hex_name_is_never_pinned(self) -> None:
        # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r12 (r10's OPEN, Invoke-VenueBaseline.ps1:292-296): the cache name carries only the sha's first 12 hex, and the
        # lookup pinned whatever manifest stood there by its hash without reading its sourceCommit, so another commit's build (same 12 hex) was handed to both
        # chains as this commit's. It is BUILD_NOT_STAGED (exit 22), no chain is called; the commit is read from the same bytes that are hashed.
        bj = self.share / "cache" / f"playback-attr-3-cuda-{SHORT}-build.json"
        for label, payload in (("another commit, same 12 hex", b'{"sourceCommit": "' + (SHA[:12] + "1" * 28).encode() + b'"}\n'),
                               ("no sourceCommit", b'{"x": 1}\n'), ("not JSON", b"{ not json")):
            with self.subTest(case=label):
                bj.write_bytes(payload)
                before = len(self.chain_calls())
                p = self.run_baseline()
                self.assertEqual(p.returncode, EXIT["BUILD_NOT_STAGED"], p.stdout + p.stderr)
                self.assertIn("reason=BUILD_NOT_STAGED", p.stdout)
                self.assertEqual(len(self.chain_calls()), before, "a chain ran on another commit's build")
        # the case of the declared commit is the leg job's own (Assert-AttrCudaBuildManifest compares with -ne): an upper-case declaration is this commit
        bj.write_bytes(b'{"sourceCommit": "' + SHA.upper().encode() + b'"}\n')
        p = self.run_baseline()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)

    def test_r13_g19_a_manifest_that_exists_but_cannot_be_read_is_share_unreachable(self) -> None:
        # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r13 (Grok G19 on #814): the r12 read worker ran under the runspace's default Continue, so a manifest a writer held
        # open (FileShare.None) failed its byte read silently, the worker returned nothing, and the baseline reported BUILD_NOT_STAGED (22): a staged build it never
        # looked at. A read that fails is SHARE_UNREACHABLE (21) with the read's own error, as VenueChain.psm1's canonical read (EAP Stop) reports it; no chain runs.
        import ctypes
        from ctypes import wintypes
        bj = self.share / "cache" / f"playback-attr-3-cuda-{SHORT}-build.json"
        self.assertTrue(bj.is_file())
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.CreateFileW.restype = wintypes.HANDLE
        k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
        k32.CloseHandle.argtypes = [wintypes.HANDLE]
        h = k32.CreateFileW(str(bj), 0x80000000 | 0x40000000, 0, None, 3, 0x80, None)   # GENERIC_READ|GENERIC_WRITE, share none, OPEN_EXISTING
        self.assertNotEqual(h, wintypes.HANDLE(-1).value, f"CreateFileW failed: {ctypes.get_last_error()}")
        try:
            p = self.run_baseline()
        finally:
            k32.CloseHandle(h)
        self.assertEqual(p.returncode, EXIT["SHARE_UNREACHABLE"], p.stdout + p.stderr)
        self.assertIn("reason=SHARE_UNREACHABLE", p.stdout)
        self.assertNotIn("reason=BUILD_NOT_STAGED", p.stdout)
        # the read's own error is in the message (the .NET sharing-violation text names the file is used by another process)
        self.assertRegex(p.stdout, r"reading '[^']*-build\.json' failed: .*(being used by another process|another process)", p.stdout)
        self.assertEqual(self.chain_calls(), [])

    def test_gate_refusal_exits_typed_and_stops_before_the_second_backend(self) -> None:
        p = self.run_baseline(mode="gate")
        self.assertEqual(p.returncode, EXIT["GATE_REFUSED"], p.stdout + p.stderr)
        self.assertIn("reason=GATE_REFUSED", p.stdout)
        self.assertEqual(len(self.chain_calls()), 1)
        self.assertFalse(self.trend.exists())

    def test_venue_never_quiet_with_no_leg_run_is_busy(self) -> None:
        p = self.run_baseline(mode="deadline")
        self.assertEqual(p.returncode, EXIT["AGENT_BUSY"], p.stdout + p.stderr)
        self.assertEqual(len(self.chain_calls()), 1)
        self.assertFalse(self.trend.exists())

    def test_chain_with_no_result_is_chain_failed(self) -> None:
        p = self.run_baseline(mode="noresult")
        self.assertEqual(p.returncode, EXIT["CHAIN_FAILED"], p.stdout + p.stderr)
        self.assertIn("reason=CHAIN_FAILED", p.stdout)

    def test_trend_file_outside_claude_state_is_refused(self) -> None:
        outside = self.case / "elsewhere" / "trend.jsonl"
        a = self.args()
        a[a.index("-TrendFile") + 1] = str(outside)
        p = subprocess.run(a, capture_output=True, text=True, timeout=120, env=self.env(), stdin=subprocess.DEVNULL)
        self.assertEqual(p.returncode, EXIT["USAGE"], p.stdout + p.stderr)
        self.assertIn(".claude-state", p.stdout)
        self.assertEqual(self.chain_calls(), [])

    def test_lease_batch_receipt_root_1_adv_a1_a_trend_file_whose_leaf_is_the_marker_is_refused(self) -> None:
        # LEASE-BATCH-RECEIPT-ROOT-1-ADV-A1 (review-adversary-LEASE-BATCH-RECEIPT-ROOT-1-r11-316f5dd2 A1): a FILE-valued output must have a `.claude-state` DIRECTORY ancestor.
        # The leaf name of the file itself is never the marker: `<anywhere>\.claude-state` as -TrendFile has no such ancestor, so the trend rows (which name owner-clip receipts) must not be appended there.
        # -WhatIf: the plan is all that runs, so nothing touches a venue; the refusal is the typed USAGE exit.
        # The directory is a NAME THAT DOES NOT EXIST under the drive root, not a folder of self.case: a host whose TEMP sits under a `.claude-state` directory (a lane sandbox does) would give a tmp-based path
        # a real `.claude-state` ancestor and the case would no longer be the one the card names. -WhatIf creates nothing, and the test asserts that it stays absent.
        # (a unique name per run, so a leftover directory of an earlier run cannot fail the fixture, and the postcondition below covers the PARENT too)
        outside = Path(self.case.anchor) / f"dv-adv-a1-{uuid.uuid4().hex[:12]}"
        self.assertFalse(outside.exists())
        self.addCleanup(lambda: shutil.rmtree(outside, ignore_errors=True))
        spellings = {
            "leaf-is-marker": str(outside / ".claude-state"),
            "leaf-reached-through-dotdot": str(outside / "x" / ".." / ".claude-state"),
            "leaf-is-marker-forward-slashes": str(outside).replace("\\", "/") + "/.claude-state",
        }
        for label, spelling in spellings.items():
            with self.subTest(label):
                a = self.args("-WhatIf")
                a[a.index("-TrendFile") + 1] = spelling
                p = subprocess.run(a, capture_output=True, text=True, timeout=120, env=self.env(), stdin=subprocess.DEVNULL)
                self.assertEqual(p.returncode, EXIT["USAGE"], p.stdout + p.stderr)
                self.assertIn(".claude-state", p.stdout)
                self.assertNotIn("BASELINE_PLAN", p.stdout)
                self.assertEqual(self.chain_calls(), [])
                self.assertFalse(outside.exists())   # neither the leaf nor its parent was created

    def test_lease_batch_receipt_root_1_adv_a1_a_marker_that_is_an_ordinary_file_is_not_a_directory_ancestor(self) -> None:
        # adversary pass 2 A2: the locality helper walks THROUGH an existing ordinary file named `.claude-state` and certifies the path below it, so the parent certificate alone admitted
        # `<dir>\.claude-state` (a FILE) as the "directory" above the trend file; the append would then fail below a file. An existing ancestor that is a regular file is refused.
        holder = self.case / "file-marker"
        holder.mkdir()
        (holder / ".claude-state").write_text("old trend\n", encoding="utf-8")
        a = self.args("-WhatIf")
        a[a.index("-TrendFile") + 1] = str(holder / ".claude-state" / "child" / "trend.jsonl")
        p = subprocess.run(a, capture_output=True, text=True, timeout=120, env=self.env(), stdin=subprocess.DEVNULL)
        self.assertEqual(p.returncode, EXIT["USAGE"], p.stdout + p.stderr)
        self.assertNotIn("BASELINE_PLAN", p.stdout)
        self.assertEqual((holder / ".claude-state").read_text(encoding="utf-8"), "old trend\n")

    def test_lease_batch_receipt_root_1_adv_a1_a_trend_file_under_a_marker_directory_still_plans(self) -> None:
        # the guard of the test above must not over-refuse: a file whose PARENT chain holds a `.claude-state` directory is the supported shape (the default), a name that merely CONTAINS the marker is not it
        for label, spelling in {
            "file-under-marker-dir": str(self.state / "trend.jsonl"),
            "marker-is-a-middle-directory": str(self.state / "dual-venue" / "baseline-trend.jsonl"),
            "marker-dir-then-marker-named-file": str(self.state / ".claude-state"),
        }.items():
            with self.subTest(label):
                a = self.args("-WhatIf")
                a[a.index("-TrendFile") + 1] = spelling
                p = subprocess.run(a, capture_output=True, text=True, timeout=120, env=self.env(), stdin=subprocess.DEVNULL)
                self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
                self.assertIn("BASELINE_PLAN", p.stdout)

    def test_lease_batch_receipt_root_1_adv_a1_r2_an_ancestor_that_cannot_be_judged_is_refused_not_read_as_absent(self) -> None:
        # adversary r1 pass 3 A1 (introduced, major): the ancestor walk read `[IO.File]::Exists`, which answers $false for an access-denied probe, so an ordinary FILE named `.claude-state` whose directory listing and
        # attributes were denied counted as "no ancestor file" and the plan was admitted. The walk fails CLOSED: only "not found" is absence; an ancestor whose attributes cannot be read refuses.
        restricted = self.case / "restricted"
        restricted.mkdir()
        marker = restricted / ".claude-state"
        marker.write_text("old trend\n", encoding="utf-8")
        user = os.environ.get("USERNAME", "")
        if not user:
            self.skipTest("no USERNAME to build a deny entry for")
        # the marker FILE gets its own deny entry (attribute read) and stops inheriting, and its directory is denied a listing: the two routes to its attributes are both closed
        # (cleanups run last-in first-out: the directory's deny is lifted first, so the marker can be reached to lift its own)
        self.addCleanup(lambda: subprocess.run(["icacls", str(marker), "/remove:d", user], capture_output=True, text=True))
        self.addCleanup(lambda: subprocess.run(["icacls", str(restricted), "/remove:d", user], capture_output=True, text=True))
        made =[subprocess.run(["icacls", str(marker), "/inheritance:d"], capture_output=True, text=True),
                subprocess.run(["icacls", str(marker), "/deny", f"{user}:(RD,RA)"], capture_output=True, text=True),
                subprocess.run(["icacls", str(restricted), "/deny", f"{user}:(RD,RA)"], capture_output=True, text=True)]
        if any(r.returncode != 0 for r in made):
            self.skipTest("cannot deny access to the marker: " + " ".join(r.stdout + r.stderr for r in made))
        # the precondition is judged by the probe the script uses (os.stat answers through another route and succeeds): .NET must see an access-denied error, not a missing file
        probe = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
                                f"try {{ [void][IO.File]::GetAttributes('{psq(marker)}'); 'READABLE' }} catch {{ $e = $_.Exception.InnerException; if ($null -eq $e) {{ $e = $_.Exception }}; $e.GetType().Name }}"],
                               capture_output=True, text=True, timeout=120, stdin=subprocess.DEVNULL)
        if probe.stdout.strip() != "UnauthorizedAccessException":
            self.skipTest("the deny entry does not make the marker unreadable on this host: " + probe.stdout.strip())
        a = self.args("-WhatIf")
        a[a.index("-TrendFile") + 1] = str(marker / "child" / "trend.jsonl")
        p = subprocess.run(a, capture_output=True, text=True, timeout=120, env=self.env(), stdin=subprocess.DEVNULL)
        self.assertEqual(p.returncode, EXIT["USAGE"], p.stdout + p.stderr)
        self.assertIn("cannot be judged", p.stdout)
        self.assertNotIn("BASELINE_PLAN", p.stdout)

    def trend_admission(self, a_dir: Path, answers: dict, on_call: dict | None = None) -> subprocess.CompletedProcess:
        """Run the script's OWN trend admission block (from `$trendCert = Test-DvLocalReceiptRoot` to its `$TrendFile = ...` assignment) with -TrendFile `<a_dir>\\trend.jsonl` against a locality helper that
        answers as `answers` says (path -> the certificate it returns; any other path certifies as itself), so a directory swapped between the script's certificates can be driven deterministically.
        `on_call` (path -> PowerShell statements) runs those statements when the helper is called with that path, BEFORE it answers: a file-system swap lands between two of the script's steps.
        Prints `RETAINED <the path the script keeps>`; Stop-Baseline throws `STOP <reason> <detail>`."""
        m = re.search(r"(?s)\$trendCert = Test-DvLocalReceiptRoot.*?\$TrendFile = [^\r\n]*", BASELINE.read_text(encoding="utf-8"))
        self.assertIsNotNone(m, "the trend admission block was not found")
        hooks = "".join(f"if ($Path -ceq '{psq(k)}') {{ {v} }}; " for k, v in (on_call or {}).items())
        cases = "".join(f"if ($Path -ceq '{psq(k)}') {{ return '{psq(v)}' }}; " for k, v in answers.items())
        # r6 (adversary r6 pass 7 A8, introduced, minor): the RETAINED line is compared exactly, so it travels as UTF-8 both ways; under a console code page such as IBM437 a U+2019 in the temp root came back
        # as an ASCII apostrophe and the comparison failed on a path that was retained correctly.
        script = (
            "[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)\n"
            "function Stop-Baseline { param($Reason, $Detail) throw ('STOP ' + $Reason + ' ' + $Detail) }\n"
            f"function Test-DvLocalReceiptRoot {{ param($Path) {hooks}{cases}return $Path }}\n"
            "function Test-DvUnderClaudeState { $true }\n"
            f"$TrendFile = '{psq(a_dir / 'trend.jsonl')}'; $RunDir = '{psq(self.run_dir)}'\n"
            + m.group(0) + "\n"
            "'RETAINED ' + $TrendFile\n"
        )
        return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8", timeout=120, stdin=subprocess.DEVNULL)

    def test_lease_batch_receipt_root_1_adv_a1_r2_the_retained_trend_path_is_built_from_the_parent_that_was_certified_and_probed(self) -> None:
        # adversary r1 pass 3 A2 (introduced, major): the parent that is certified and probed for an ordinary-file ancestor was not provably the parent of the path RETAINED (`$TrendFile = $trendCert`): the
        # trend file's directory could change between the steps (a junction A -> B, then A replaced by a file) and the script kept `A\trend.jsonl`. The retained path is built FROM the certified parent.
        # The helper answers as the swap would: the full path certifies as A\trend.jsonl, the parent judged afterwards answers B. The directory sits under a name with an apostrophe (adversary r2 A8: a temp path
        # such as C:\Users\O'Neil\Temp must reach PowerShell quoted, not break its parse).
        for label, root in {"plain": self.state, "apostrophe-in-the-temp-path": self.state / "o'neil"}.items():
            with self.subTest(label):
                a_dir = root / "swap-a"
                b_dir = root / "swap-b"
                b_dir.mkdir(parents=True)
                out = self.trend_admission(a_dir, {str(a_dir / "trend.jsonl"): str(a_dir / "trend.jsonl"), str(a_dir): str(b_dir)})
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                self.assertEqual(out.stdout.strip(), f"RETAINED {b_dir}\\trend.jsonl")

    def test_lease_batch_receipt_root_1_adv_a1_r2_the_assembled_trend_path_is_certified_as_a_whole_and_keeps_its_probed_parent(self) -> None:
        # adversary r2 pass 4 A2 (introduced, major): the path built from the probed parent (B) had a leaf that was only ever examined under A, and was never certified itself: with B\trend.jsonl a FILE symlink to
        # C\trend.jsonl the append followed it into C, a directory nobody probed. The assembled path is certified as a whole, and a certificate whose parent is not the probed parent (a link followed away) refuses.
        a_dir = self.state / "swap-a"
        b_dir = self.state / "swap-b"
        c_dir = self.state / "swap-c"
        b_dir.mkdir(parents=True)
        out = self.trend_admission(a_dir, {str(a_dir / "trend.jsonl"): str(a_dir / "trend.jsonl"), str(a_dir): str(b_dir), str(b_dir / "trend.jsonl"): str(c_dir / "trend.jsonl")})
        self.assertNotEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertIn("STOP USAGE", out.stdout + out.stderr)
        self.assertNotIn("RETAINED", out.stdout)
        # a certificate that stays in the probed parent is kept as the retained path
        out = self.trend_admission(a_dir, {str(a_dir / "trend.jsonl"): str(a_dir / "trend.jsonl"), str(a_dir): str(b_dir)})
        self.assertEqual(out.stdout.strip(), f"RETAINED {b_dir}\\trend.jsonl", out.stdout + out.stderr)

    def test_lease_batch_receipt_root_1_adv_a1_r5_psq_round_trips_every_powershell_single_quote(self) -> None:
        # adversary r5 pass 6 A7 (introduced, minor): psq doubled only the ASCII apostrophe, and PowerShell also ends a single-quoted literal at U+2018, U+2019, U+201A and U+201B, so a temp root such as
        # C:\Users\O\u2019Neil\Temp broke the generated command. Every quote character, alone, doubled and mixed with the others, must come back from PowerShell unchanged (the oracle is the Python string).
        quotes = ["'", "\u2018", "\u2019", "\u201a", "\u201b"]
        samples = [f"C:\\Users\\O{q}Neil\\Temp" for q in quotes] + [q + q for q in quotes] + ["".join(quotes), "a" + "".join(reversed(quotes)) + "b", "plain"]
        script = "; ".join(f"[Console]::Out.Write([Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes('{psq(s)}')) + [char]10)" for s in samples)
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120, stdin=subprocess.DEVNULL)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual([base64.b64decode(line).decode("utf-8") for line in out.stdout.split()], samples)

    def test_lease_batch_receipt_root_1_adv_a1_r5_the_final_certificate_must_keep_the_probed_parent_spelled_exactly(self) -> None:
        # adversary r5 pass 6 A2 (introduced, major): the parent match was case-INSENSITIVE. On a case-sensitive NTFS directory `P` and `p` are distinct children, so a final certificate that a link moved
        # from P\trend.jsonl into p\trend.jsonl was accepted and the rows were appended under p, a directory nobody probed. The match is ordinal.
        a_dir = self.state / "swap-a"
        upper = self.state / "case-P"
        lower = self.state / "case-p"
        upper.mkdir(parents=True)
        out = self.trend_admission(a_dir, {str(a_dir / "trend.jsonl"): str(a_dir / "trend.jsonl"), str(a_dir): str(upper), str(upper / "trend.jsonl"): str(lower / "trend.jsonl")})
        self.assertNotEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertIn("STOP USAGE", out.stdout + out.stderr)
        self.assertNotIn("RETAINED", out.stdout)

    def test_lease_batch_receipt_root_1_adv_a1_r5_a_parent_replaced_by_a_file_before_the_final_certificate_is_refused(self) -> None:
        # adversary r5 pass 6 A3 (introduced, major): the ordinary-file walk ran on the parent BEFORE the final certificate; the parent was then replaced by an ordinary file, and the final read took the
        # missing child for absence, so a trend file below an ordinary file was admitted. The walk runs last, over the retained path. The helper performs the swap when the script certifies the assembled
        # path (the step after the old walk), so the race is driven deterministically.
        parent = self.state / "swapped-parent"
        parent.mkdir(parents=True)
        a_dir = self.state / "swap-a"
        swap = f"Remove-Item -LiteralPath '{psq(parent)}' -Recurse -Force; [IO.File]::WriteAllText('{psq(parent)}', 'not a directory')"
        out = self.trend_admission(a_dir, {str(a_dir / "trend.jsonl"): str(a_dir / "trend.jsonl"), str(a_dir): str(parent)}, on_call={str(parent / "trend.jsonl"): swap})
        self.assertTrue(parent.is_file(), "the swap did not happen: " + out.stdout + out.stderr)
        self.assertNotEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertIn("ordinary FILE for an ancestor", out.stdout + out.stderr)
        self.assertNotIn("RETAINED", out.stdout)

    def test_lease_batch_receipt_root_1_adv_a1_r2_a_path_on_a_drive_that_is_not_there_is_planned_not_a_raw_powershell_error(self) -> None:
        # adversary r2 pass 4 A1 (introduced, major): Join-Path resolves the PowerShell DRIVE of its first argument and throws DriveNotFound for a drive letter that has no volume, while the locality helper admits such a
        # path (it rejects only a network drive): the trend admission ended in a raw terminating error before BASELINE_EXIT / BASELINE_PLAN. The base reached the plan with the same input.
        # (-RunDir on such a drive had the same raw error at the plan's own `Join-Path $RunDir "chain-$b"`: the r3 test below pins that sibling.)
        letter = next((c for c in "ZYXWVUTSRQPONM" if not os.path.exists(f"{c}:\\")), None)
        if letter is None:
            self.skipTest("every probe drive letter is in use")
        a = self.args("-WhatIf")
        a[a.index("-TrendFile") + 1] = f"{letter}:\\receipt-fixture\\.claude-state\\trend.jsonl"
        p = subprocess.run(a, capture_output=True, text=True, timeout=120, env=self.env(), stdin=subprocess.DEVNULL)
        # r5 (adversary r5 pass 6 A6): the admitted input produces a COMPLETE plan (exit 0, both chain commands), not merely any typed outcome: a typed refusal must not pass this regression
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("BASELINE_PLAN", p.stdout)
        self.assertEqual(sorted(re.findall(r"BASELINE_CMD backend=(cuda|cpu) ", p.stdout)), ["cpu", "cuda"], p.stdout)
        self.assertNotIn("DriveNotFound", p.stdout + p.stderr)
        self.assertNotIn("Cannot find drive", p.stdout + p.stderr)

    def test_lease_batch_receipt_root_1_adv_a1_r3_a_run_dir_on_a_drive_that_is_not_there_is_planned_not_a_raw_powershell_error(self) -> None:
        # r3 (sibling of the r2 pass 4 A1 class, hub ruling D6): the run-dir sites joined with Join-Path, which resolves the PowerShell DRIVE of its first argument and throws DriveNotFound for a drive letter with no
        # volume, while the locality helper admits such a path. The plan's chain command (Join-Path $RunDir "chain-$b") ended in a raw terminating error before BASELINE_PLAN; the base has the same defect.
        letter = next((c for c in "ZYXWVUTSRQPONM" if not os.path.exists(f"{c}:\\")), None)
        if letter is None:
            self.skipTest("every probe drive letter is in use")
        a = self.args("-WhatIf")
        a[a.index("-RunDir") + 1] = f"{letter}:\\receipt-fixture\\.claude-state\\run"
        p = subprocess.run(a, capture_output=True, text=True, timeout=120, env=self.env(), stdin=subprocess.DEVNULL)
        # r5 (adversary r5 pass 6 A6): a COMPLETE plan (exit 0, both chain commands under the run dir), not merely any typed outcome
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("BASELINE_PLAN", p.stdout)
        self.assertEqual(sorted(re.findall(r"BASELINE_CMD backend=(cuda|cpu) ", p.stdout)), ["cpu", "cuda"], p.stdout)
        self.assertIn(f"{letter}:\\receipt-fixture\\.claude-state\\run\\chain-cuda", p.stdout)
        self.assertNotIn("DriveNotFound", p.stdout + p.stderr)
        self.assertNotIn("Cannot find drive", p.stdout + p.stderr)

    def test_lease_batch_receipt_root_1_adv_a1_r5_a_trend_file_that_names_a_directory_is_refused(self) -> None:
        # adversary r4b pass 5 A1 (introduced, major): the "must name a file" refusal ran on the CERTIFIED path, and the locality helper trims the trailing separator before it returns
        # (DualVenueRunner.psm1 `$final.TrimEnd`), so GetFileName answered the directory's own name and `<state>\ls\` (an existing directory) reached BASELINE_PLAN, exit 0; a measured run then
        # failed opening a directory for append. The spelling is judged on the RAW argument before any normalisation (both separators), and the identity on the certified target (an existing
        # directory refuses, whatever the spelling: `<state>\ls`, `<state>\ls\.`). A path that does not exist yet and ends in a separator refuses by its spelling alone.
        existing = self.state / "ls"
        existing.mkdir(parents=True)
        spellings = {
            "existing-dir-backslash": str(existing) + "\\",
            "existing-dir-forward-slash": str(existing).replace("\\", "/") + "/",
            "existing-dir-mixed-trailing-slash": str(existing) + "/",
            "existing-dir-doubled-separator": str(existing) + "\\\\",
            "existing-dir-no-separator": str(existing),
            "existing-dir-dot-leaf": str(existing) + "\\.",
            "missing-dir-backslash": str(self.state / "not-yet") + "\\",
            "missing-dir-forward-slash": str(self.state / "not-yet").replace("\\", "/") + "/",
            # r5 fix 1 (adversary r5 pass 6 A1, introduced, major): a NAVIGATION last component normalises to the directory above it, so an absent target was planned as a new FILE named `not-yet`
            "missing-dir-dot-leaf": str(self.state / "not-yet") + "\\.",
            "missing-dir-dotdot-leaf": str(self.state / "not-yet" / "child") + "\\..",
            "missing-dir-dot-leaf-forward-slash": str(self.state / "not-yet").replace("\\", "/") + "/.",
            "missing-dir-dotdot-leaf-forward-slash": str(self.state / "not-yet" / "child").replace("\\", "/") + "/..",
            "trailing-dot-windows-trims": str(self.state / "trend.jsonl") + ".",
            "trailing-space-windows-trims": str(self.state / "trend.jsonl") + " ",
            # r6 (adversary r6 pass 7 A1, introduced, major): GetFullPath keeps a VERBATIM `\\?\` spelling as given, so a check against it compared `.` with `.`; the locality helper strips the prefix and
            # resolves the navigation, and `not-yet` was planned as a new FILE. The raw leaf is judged lexically, whatever the prefix.
            "verbatim-missing-dir-dot-leaf": "\\\\?\\" + str(self.state / "not-yet") + "\\.",
            "verbatim-missing-dir-dotdot-leaf": "\\\\?\\" + str(self.state / "not-yet" / "child") + "\\..",
        }
        for label, spelling in spellings.items():
            with self.subTest(label):
                a = self.args("-WhatIf")
                a[a.index("-TrendFile") + 1] = spelling
                p = subprocess.run(a, capture_output=True, text=True, timeout=120, env=self.env(), stdin=subprocess.DEVNULL)
                self.assertEqual(p.returncode, EXIT["USAGE"], p.stdout + p.stderr)
                self.assertIn("must name a file", p.stdout)
                self.assertNotIn("BASELINE_PLAN", p.stdout)
                self.assertEqual(self.chain_calls(), [])
        self.assertFalse((self.state / "not-yet").exists())   # -WhatIf created nothing
        # the guard does not over-refuse: a file (existing or not) beside that directory still plans
        (self.state / "present.jsonl").write_text("", encoding="utf-8")
        for label, spelling in {"existing-file": str(self.state / "present.jsonl"), "new-file-in-existing-dir": str(existing / "trend.jsonl")}.items():
            with self.subTest(label):
                a = self.args("-WhatIf")
                a[a.index("-TrendFile") + 1] = spelling
                p = subprocess.run(a, capture_output=True, text=True, timeout=120, env=self.env(), stdin=subprocess.DEVNULL)
                self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
                self.assertIn("BASELINE_PLAN", p.stdout)

    def raw_leaf_block(self) -> str:
        """The script's raw -TrendFile spelling judgement: from `$rawTrendLeaf =` up to (not including) the first locality certificate `$trendCert = Test-DvLocalReceiptRoot`."""
        m = re.search(r"(?s)\$rawTrendLeaf = .*?(?=\$trendCert = Test-DvLocalReceiptRoot)", BASELINE.read_text(encoding="utf-8"))
        self.assertIsNotNone(m, "the raw trend-leaf block was not found")
        return m.group(0)

    def test_lease_batch_receipt_root_1_adv_a1_r6_the_raw_leaf_judgement_touches_no_file_system(self) -> None:
        # adversary r6 pass 7 A2 and A3 (introduced, major): the raw-leaf check called [IO.Path]::GetFullPath on the RAW argument, BEFORE the locality refusal. On Windows that expands an 8.3 alias (a `~` in
        # the text) with GetLongPathNameW, so a UNC `\\host\share\.claude-state\TREND~1.JSL` reached the share before it was refused, and a relative value was resolved against the PROCESS directory (not the
        # PowerShell location the helper uses) and an unrelated alias there was expanded. The raw spelling is judged by its text alone: no path API, no file-system or location read in that block.
        block = self.raw_leaf_block()
        for api in ("GetFullPath", "GetLongPath", "GetShortPath", "[IO.File]", "[IO.Directory]", "FileInfo", "DirectoryInfo", "Test-Path", "Get-Item", "Resolve-Path", "Get-Location", "Convert-Path", "Join-Path"):
            self.assertNotIn(api, block, f"the raw-leaf judgement must be lexical, it calls {api}")

    def test_lease_batch_receipt_root_1_adv_a1_r6_raw_leaf_judgement_matches_the_lexical_oracle_on_generated_spellings(self) -> None:
        # r6 (adversary r6 pass 7 A1/A2/A3, differential test per FIX-ROUND-CLASS-SWEEP-1 item 4): every generated spelling (prefix x leaf) is run through the script's OWN raw-leaf block and compared with an
        # independent Python oracle of the rule: the last component (split on both separators) is refused when it is empty, `.`, `..`, or ends in a dot or a space (Win32 trims those, so the name is an alias).
        prefixes = ["C:\\dv\\.claude-state\\", "C:/dv/.claude-state/", "C:\\dv/.claude-state\\", "\\\\?\\C:\\dv\\.claude-state\\", "\\\\?\\C:\\dv\\.claude-state\\sub\\", "rel\\", "rel/", "", "\\\\localhost\\fixture\\.claude-state\\"]
        leaves = ["trend.jsonl", "", ".", "..", "...", "trend.jsonl.", "trend.jsonl ", "trend.jsonl. ", "trend.jsonl .", "a..b", ".hidden", " lead", "TREND~1.JSL", "SY5D3C~1.DLL", "x.y.", "trend\u2019s.jsonl", "COM1x", "t",
                  # r6 fix 1 (adversary r6 pass 8 A1): a culture-aware comparison ignores zero-width characters, so `.` + U+200B matched `.`; Windows keeps that name as spelled, and the oracle is ordinal
                  ".\u200b", "..\u200b", "\u200b.", "\u200b", ".\u00ad", "trend.jsonl\u200b"]
        samples = [p + l for p in prefixes for l in leaves if not (p.startswith("\\\\localhost") and "~" in l)]
        def oracle(s: str) -> str:
            leaf = re.split(r"[\\/]", s)[-1]
            return "REFUSE" if leaf in ("", ".", "..") or leaf.endswith((".", " ")) else "ACCEPT"
        block = self.raw_leaf_block()
        # the block is run ONCE per sample inside one loop (a per-sample copy of the block overflows the 32K command line)
        script = (
            "function Stop-Baseline { param($Reason, $Detail) throw ('STOP ' + $Reason + ' ' + $Detail) }\n"
            "$samples = @(" + ", ".join("'" + psq(s) + "'" for s in samples) + ")\n"
            "foreach ($sample in $samples) {\n"
            "try { $TrendFile = $sample\n" + block + "\n[Console]::Out.Write('ACCEPT' + [char]10) } catch { [Console]::Out.Write($(if ($_.Exception.Message -like 'STOP USAGE*') { 'REFUSE' } else { 'ERROR ' + $_.Exception.Message }) + [char]10) }\n"
            "}\n"
        )
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8", timeout=300, stdin=subprocess.DEVNULL)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        got = out.stdout.splitlines()
        self.assertEqual(len(got), len(samples), out.stdout + out.stderr)
        mismatches = [(s, g, oracle(s)) for s, g in zip(samples, got) if g != oracle(s)]
        self.assertEqual(mismatches, [], "script vs oracle (spelling, script, oracle)")

    def test_lease_batch_receipt_root_1_adv_a1_r6_a_drive_that_is_not_ready_is_absence_other_unreadable_answers_refuse(self) -> None:
        # adversary r6 pass 8 A2 (introduced, major): the shape walk read attributes of every component and refused any error that was not FileNotFound/DirectoryNotFound, so a trend file on a local drive letter
        # whose device is NOT READY (an empty card reader: IOException HRESULT 0x80070015) ended in USAGE where the base planned. The script's OWN admission block runs with its attribute read replaced by a
        # stub that throws the given exception for every component; not-ready is absence (RETAINED), and the fail-closed answers (access denied, a sharing violation) still refuse.
        m = re.search(r"(?s)\$trendCert = Test-DvLocalReceiptRoot.*?\$TrendFile = [^\r\n]*", BASELINE.read_text(encoding="utf-8"))
        self.assertIsNotNone(m, "the trend admission block was not found")
        block = m.group(0)
        self.assertEqual(block.count("[IO.File]::GetAttributes($anc)"), 1, "the walk's attribute read was not found exactly once")
        block = block.replace("[IO.File]::GetAttributes($anc)", "(Get-AncAttr $anc)")
        trend = "Z:\\receipt-fixture\\.claude-state\\trend.jsonl"
        cases = {
            "not-ready": ("[IO.IOException]::new('The device is not ready.', -2147024875)", True),
            "access-denied": ("[UnauthorizedAccessException]::new('Access is denied.')", False),
            "sharing-violation": ("[IO.IOException]::new('in use', -2147024864)", False),
            "plain-io-error": ("[IO.IOException]::new('I/O error')", False),
        }
        for label, (exc, admitted) in cases.items():
            with self.subTest(label):
                script = (
                    "[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)\n"
                    "function Stop-Baseline { param($Reason, $Detail) throw ('STOP ' + $Reason + ' ' + $Detail) }\n"
                    "function Test-DvLocalReceiptRoot { param($Path) return $Path }\n"
                    "function Test-DvUnderClaudeState { $true }\n"
                    f"function Get-AncAttr {{ param($p) throw {exc} }}\n"
                    f"$TrendFile = '{psq(trend)}'; $RunDir = '{psq(self.run_dir)}'\n"
                    + block + "\n'RETAINED ' + $TrendFile\n"
                )
                out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8", timeout=120, stdin=subprocess.DEVNULL)
                if admitted:
                    self.assertEqual(out.stdout.strip(), f"RETAINED {trend}", out.stdout + out.stderr)
                else:
                    self.assertNotEqual(out.returncode, 0, out.stdout + out.stderr)
                    self.assertIn("cannot be judged", out.stdout + out.stderr)
                    self.assertNotIn("RETAINED", out.stdout)

    # r7 (adversary r6 pass 9 A1, introduced major): the walk is run with a PER-PATH attribute stub. Components, leaf first: the trend file, its .claude-state marker, receipt-fixture, the drive root.
    R7_TREND = "Z:\\receipt-fixture\\.claude-state\\trend.jsonl"
    R7_COMPONENTS = ["Z:\\receipt-fixture\\.claude-state\\trend.jsonl", "Z:\\receipt-fixture\\.claude-state", "Z:\\receipt-fixture", "Z:\\"]

    def r7_walk_script(self, combos: list) -> str:
        """The script's OWN admission block, with its attribute read replaced by a per-path stub, run once per combo (a tuple of answers NR/NF/D/F for R7_COMPONENTS); one line per combo: RETAINED or REFUSE."""
        m = re.search(r"(?s)\$trendCert = Test-DvLocalReceiptRoot.*?\$TrendFile = [^\r\n]*", BASELINE.read_text(encoding="utf-8"))
        self.assertIsNotNone(m, "the trend admission block was not found")
        block = m.group(0)
        self.assertEqual(block.count("[IO.File]::GetAttributes($anc)"), 1, "the walk's attribute read was not found exactly once")
        block = block.replace("[IO.File]::GetAttributes($anc)", "(Get-AncAttr $anc)")
        rows = ", ".join("'" + ",".join(c) + "'" for c in combos)
        return (
            "[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)\n"
            "function Stop-Baseline { param($Reason, $Detail) throw ('STOP ' + $Reason + ' ' + $Detail) }\n"
            "function Test-DvLocalReceiptRoot { param($Path) return $Path }\n"
            "function Test-DvUnderClaudeState { $true }\n"
            "$components = @(" + ", ".join("'" + psq(c) + "'" for c in self.R7_COMPONENTS) + ")\n"
            "function Get-AncAttr { param($p)\n"
            "  switch ($global:answers[$p]) { 'NR' { throw [IO.IOException]::new('The device is not ready.', -2147024875) } 'NF' { throw [IO.FileNotFoundException]::new('not found') }\n"
            "    'D' { return [IO.FileAttributes]::Directory } 'F' { return [IO.FileAttributes]::Archive } default { throw ('UNEXPECTED PATH ' + $p) } } }\n"
            f"$RunDir = '{psq(self.run_dir)}'\n"
            "foreach ($row in @(" + rows + ")) {\n"
            "  $parts = $row -split ','; $global:answers = @{}; for ($i = 0; $i -lt $components.Count; $i++) { $global:answers[$components[$i]] = $parts[$i] }\n"
            f"  $TrendFile = '{psq(self.R7_TREND)}'\n"
            "  try {\n" + block + "\n[Console]::Out.Write('RETAINED' + [char]10) } catch { [Console]::Out.Write($(if ($_.Exception.Message -like 'STOP USAGE*') { 'REFUSE' } else { 'ERROR ' + $_.Exception.Message }) + [char]10) }\n"
            "}\n"
        )

    def r7_run(self, combos: list) -> list:
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", self.r7_walk_script(combos)], capture_output=True, text=True, encoding="utf-8", timeout=300, stdin=subprocess.DEVNULL)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        got = out.stdout.splitlines()
        self.assertEqual(len(got), len(combos), out.stdout + out.stderr)
        return got

    def test_lease_batch_receipt_root_1_adv_a1_r7_a_device_that_turns_ready_during_the_walk_refuses(self) -> None:
        # adversary r6 pass 9 A1 (introduced, major): a not-ready answer at the leaf was taken as absence; when the medium turned ready before the parent probe, the parent and the root read as directories and the
        # leaf was never re-probed, so a DIRECTORY named trend.jsonl could be retained as the file output. Sibling: the marker answering not-ready while an outer ancestor proves the drive ready (the marker could be
        # an ordinary file). The pass-8 regression stubbed one uniform answer. Not-ready is absence only when EVERY component answers not-ready; any mix with a readable answer means the device changed state.
        rows = {
            "leaf not-ready, then parent and root directories (pass 9 A1)": (("NR", "D", "D", "D"), "REFUSE"),
            "leaf not-ready, then parent not-ready, then outer directories": (("NR", "NR", "D", "D"), "REFUSE"),
            "leaf absent, marker not-ready, then outer directory (sibling)": (("NF", "NR", "D", "D"), "REFUSE"),
            "leaf not-ready, marker absent, then root directory": (("NR", "NF", "NF", "D"), "REFUSE"),
            "a file at the leaf, then the medium is ejected": (("F", "NR", "NR", "NR"), "REFUSE"),
            "control: every component not-ready (an empty card reader)": (("NR", "NR", "NR", "NR"), "RETAINED"),
            "control: a ready drive, leaf absent": (("NF", "D", "D", "D"), "RETAINED"),
            "control: a ready drive, leaf an existing file": (("F", "D", "D", "D"), "RETAINED"),
            "control: a ready drive, nothing below the root": (("NF", "NF", "NF", "D"), "RETAINED"),
        }
        got = self.r7_run([c for c, _ in rows.values()])
        for (label, (_, want)), g in zip(rows.items(), got):
            with self.subTest(label):
                self.assertEqual(g, want, label)

    def test_lease_batch_receipt_root_1_adv_a1_r7_shape_walk_matches_the_oracle_on_every_answer_combination(self) -> None:
        # r7 (FIX-ROUND-CLASS-SWEEP-1 item 4): every combination of answers (not-ready, not-found, directory, file) for the four components, 4^4 = 256, is run through the script's OWN walk and compared with an
        # independent oracle: refuse when the leaf is a directory, any ancestor is an ordinary file, or a not-ready answer is mixed with any readable or not-found answer; otherwise retain.
        import itertools
        combos = list(itertools.product(("NR", "NF", "D", "F"), repeat=len(self.R7_COMPONENTS)))
        def oracle(c: tuple) -> str:
            if c[0] == "D" or "F" in c[1:]:
                return "REFUSE"
            if "NR" in c and any(a != "NR" for a in c):
                return "REFUSE"
            return "RETAINED"
        got = self.r7_run(combos)
        mismatches = [(",".join(c), g, oracle(c)) for c, g in zip(combos, got) if g != oracle(c)]
        self.assertEqual(mismatches, [], "script vs oracle (answers leaf..root, script, oracle)")

    def test_lease_batch_receipt_root_1_adv_a1_r6_an_existing_trend_file_named_by_its_8dot3_alias_still_plans(self) -> None:
        # adversary r6 pass 7 A3 (introduced, major): the raw-leaf check expanded an 8.3 alias with GetLongPathNameW and refused because the expanded leaf differed from the text. A valid file named by its alias
        # is the same file (the locality helper's own GetFullPath expands it the same way), so it must still plan. Needs 8.3 names on the fixture volume; skipped where the volume has none.
        import ctypes
        target = self.state / "baseline-trend-longname-r6.jsonl"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text("", encoding="utf-8")
        buf = ctypes.create_unicode_buffer(1024)
        n = ctypes.windll.kernel32.GetShortPathNameW(str(target), buf, 1024)
        alias = Path(buf.value).name if n else ""
        if not alias or alias == target.name:
            self.skipTest("the fixture volume has no 8.3 alias for the trend file")
        a = self.args("-WhatIf")
        a[a.index("-TrendFile") + 1] = str(self.state / alias)
        p = subprocess.run(a, capture_output=True, text=True, timeout=120, env=self.env(), stdin=subprocess.DEVNULL)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("BASELINE_PLAN", p.stdout)
        self.assertNotIn("must name a file", p.stdout)

    # ---------------------------------------------------------------- the cap
    def test_total_wall_clock_cap_kills_a_chain_that_never_returns(self) -> None:
        t0 = time.monotonic()
        p = self.run_baseline("-MaxTotalSec", "10", "-KillGraceSec", "0", mode="sleep", timeout=120)
        elapsed = time.monotonic() - t0
        self.assertEqual(p.returncode, EXIT["BASELINE_CAP_EXCEEDED"], p.stdout + p.stderr)
        self.assertIn("reason=BASELINE_CAP_EXCEEDED", p.stdout)
        self.assertLess(elapsed, 90, "the runner waited past its cap; the stub chain sleeps 300 s")
        calls = self.chain_calls()
        self.assertEqual(len(calls), 1, calls)     # the cap also ends the plan: the cpu chain never started
        pid = int(re.search(r"pid=(\d+)", calls[0]).group(1))
        deadline = time.monotonic() + 15
        while pid_alive(pid) and time.monotonic() < deadline:
            time.sleep(0.5)
        self.assertFalse(pid_alive(pid), "the chain process outlived the cap")
        self.assertFalse(self.trend.exists())

    # ---------------------------------------------------------------- UM-REGULAR-BASELINE-HARDENING-1 (Dot's #506 record: I1, I2, I3, F, nit)
    def write_process_probe(self, verdict: str) -> Path:
        probe = self.case / "fake-process-probe.ps1"
        probe.write_text(f"param([int]$ProcessId, [string]$StartUtc = '')\n'{verdict}'\n", encoding="utf-8")
        return probe

    def run_with_env(self, args: list[str], timeout: int = 240, **env: str) -> subprocess.CompletedProcess:
        return subprocess.run(args, capture_output=True, text=True, timeout=timeout, env=self.env(**env), stdin=subprocess.DEVNULL)

    # I1: the CIM / counter / validator reads are bounded, and the output states what is not.
    def test_i1_a_hub_load_sample_that_never_returns_is_bounded_and_recorded_as_unknown(self) -> None:
        self.hub.write_text("Start-Sleep -Seconds 45\n", encoding="utf-8")      # both samples (start and end) would sleep 45 s if unbounded
        t0 = time.monotonic()
        p = self.run_baseline("-ProbeTimeoutSec", "2", timeout=200)
        elapsed = time.monotonic() - t0
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertLess(elapsed, 40, "the hub-load samples were not bounded by -ProbeTimeoutSec (the stub sleeps 45 s per sample)")
        rows = self.trend_rows()
        self.assertEqual(len(rows), 4, rows)
        for r in rows:
            for end in ("start", "end"):
                self.assertEqual((r["hubLoad"][end]["commitGiB"], r["hubLoad"][end]["cpuPercent"]), (None, None), r["hubLoad"])      # unknown, never zero

    def test_i1_a_validator_that_never_returns_is_bounded_and_the_row_is_typed(self) -> None:
        t0 = time.monotonic()
        p = self.run_baseline("-ProbeTimeoutSec", "2", validator="hang", timeout=300)      # 4 receipts x 30 s if unbounded
        elapsed = time.monotonic() - t0
        self.assertEqual(p.returncode, EXIT["LEG_FAILED"], p.stdout + p.stderr)
        self.assertLess(elapsed, 75, "the receipt validator read was not bounded by -ProbeTimeoutSec")
        self.assert_no_ran_row_and_no_figures(self.trend_rows(), 4)

    def test_i1_the_wall_clock_promise_is_qualified_in_the_help_and_the_output(self) -> None:
        self.assertIn("BASELINE_BOUND", BASELINE.read_text(encoding="utf-8"))
        p = self.run_baseline()
        self.assertTrue([l for l in p.stdout.splitlines() if l.startswith("BASELINE_BOUND ")], p.stdout)
        self.assertIn("wallClockBound", self.result(p.stdout))

    # I2: an attempted kill is not a confirmed termination.
    def test_i2_a_killed_chain_reports_a_confirmed_termination_separately(self) -> None:
        p = self.run_baseline("-MaxTotalSec", "10", "-KillGraceSec", "0", mode="sleep", timeout=120)
        self.assertEqual(p.returncode, EXIT["BASELINE_CAP_EXCEEDED"], p.stdout + p.stderr)
        chain = self.result(p.stdout)["chains"][0]
        self.assertEqual((chain["killAttempted"], chain["terminationConfirmed"]), (True, True), chain)
        self.assertIn("termination confirmed", p.stdout)

    def test_i2_a_kill_that_cannot_be_confirmed_is_not_reported_as_a_termination(self) -> None:
        probe = self.write_process_probe("ALIVE")
        p = self.run_baseline("-MaxTotalSec", "10", "-KillGraceSec", "0", "-ProcessProbeScript", str(probe), mode="sleep", timeout=120)
        self.assertEqual(p.returncode, EXIT["BASELINE_CAP_EXCEEDED"], p.stdout + p.stderr)      # the typed exit is unchanged
        chain = self.result(p.stdout)["chains"][0]
        self.assertEqual((chain["killAttempted"], chain["terminationConfirmed"]), (True, False), chain)
        self.assertIn("termination NOT confirmed", p.stdout)
        self.assertNotIn("termination confirmed", p.stdout)

    def test_i2_a_chain_that_ends_on_its_own_reports_no_kill(self) -> None:
        chain = self.result(self.run_baseline().stdout)["chains"][0]
        self.assertEqual((chain["killAttempted"], chain["terminationConfirmed"]), (False, None), chain)

    def test_i2_a_killed_fetch_reports_confirmed_and_unconfirmed_terminations(self) -> None:
        fx = self.make_fetch_fixture(sleep_sec=120)
        args = self.fetch_args(fx, "-MaxTotalSec", "10", "-KillGraceSec", "0")
        p = subprocess.run(args, capture_output=True, text=True, timeout=120, env=self.fetch_env(fx), stdin=subprocess.DEVNULL)
        self.assertEqual(p.returncode, EXIT["FETCH_TIMEOUT"], p.stdout + p.stderr)
        self.assertIn("termination confirmed", p.stdout)
        probe = self.write_process_probe("ALIVE")
        p2 = subprocess.run(args + ["-ProcessProbeScript", str(probe)], capture_output=True, text=True, timeout=120, env=self.fetch_env(fx), stdin=subprocess.DEVNULL)
        self.assertEqual(p2.returncode, EXIT["FETCH_TIMEOUT"], p2.stdout + p2.stderr)
        self.assertIn("termination NOT confirmed", p2.stdout)

    # I3: an all-unmeasured run never reports OK; the exit code stays 0 (BASELINE-EXIT-NO-MEASUREMENT-1 owns changing it).
    def test_i3_an_all_unmeasured_run_never_reports_ok_and_keeps_exit_zero(self) -> None:
        cases = {"writer-refused": dict(validator="nosignal", outcome="INVALID"), "no-signal-pass": dict(validator="nosignal"),
                 "not-a-measurement": dict(validator="advisory", outcome="DEVICE_UNAVAILABLE"), "no-leg-ran": dict(mode="emptyok")}
        for label, kw in cases.items():
            with self.subTest(case=label):
                self.trend.unlink(missing_ok=True)
                p = self.run_baseline(**kw)
                self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
                self.assertNotIn("reason=OK", p.stdout)
                self.assertIn("reason=NO_MEASUREMENT", p.stdout)
                res = self.result(p.stdout)
                self.assertEqual((res["exitCode"], res["reason"], res["measuredRows"]), (0, "NO_MEASUREMENT", 0), res)
                self.assertEqual(self.result_file()["reason"], "NO_MEASUREMENT")

    def test_i3_a_measured_run_still_reports_ok_with_its_measured_row_count(self) -> None:
        p = self.run_baseline()
        self.assertIn("reason=OK", p.stdout)
        res = self.result(p.stdout)
        self.assertEqual((res["reason"], res["rowsAppended"], res["measuredRows"]), ("OK", 4, 4), res)

    def test_hostload_r3_a_provisional_or_unknown_ran_row_is_never_measured(self) -> None:
        """VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1 r3 (sol r2 B1, its literal): the baseline counted a RAN row with a rate whatever its host load. A row whose hash-bound
        smoke result says CimException (or that binds none) is recorded with hostLoadState / hostLoadProvisional and a REFERENCE_PROVISIONAL line, never measured."""
        for mode in ("cim", "none"):
            with self.subTest(hostload=mode):
                self.trend.unlink(missing_ok=True)
                p = self.run_with_env(self.args(), FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS", FAKE_HOSTLOAD=mode)
                self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
                self.assertIn("reason=NO_MEASUREMENT", p.stdout)
                self.assertIn("REFERENCE_PROVISIONAL leg=rcpt-", p.stdout)
                res = self.result(p.stdout)
                self.assertEqual((res["rowsAppended"], res["measuredRows"]), (4, 0), res)
                rows = [json.loads(l) for l in self.trend.read_text(encoding="utf-8").splitlines() if l.strip()]
                self.assertEqual({(r["status"], r["hostLoadState"], r["hostLoadProvisional"]) for r in rows}, {("RAN", "unknown", True)}, rows)
        # row (c): the quiet control is still counted and says so
        self.trend.unlink(missing_ok=True)
        p = self.run_with_env(self.args(), FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS", FAKE_HOSTLOAD="quiet")
        res = self.result(p.stdout)
        self.assertEqual((res["reason"], res["measuredRows"]), ("OK", 4), res)
        self.assertNotIn("REFERENCE_PROVISIONAL", p.stdout)
        rows = [json.loads(l) for l in self.trend.read_text(encoding="utf-8").splitlines() if l.strip()]
        self.assertEqual({(r["hostLoadState"], r["hostLoadProvisional"]) for r in rows}, {("quiet", False)}, rows)

    def test_hostload_r2_a2_a_chain_row_without_a_published_sha_binds_no_host_load(self) -> None:
        """adversary-7efea617.json A2 (the legacy-row tail), its input: a chain row with NO receiptSha256 member over a quiet, hash-bound smoke result. RED on 7c79d20b: the
        baseline used the sha256 of its own read as the expectation of that read, so the row read quiet and was measured. With no published sha the standing is unknown and
        provisional (never measured); the same chain with the member still reads quiet and is measured."""
        self.trend.unlink(missing_ok=True)
        p = self.run_with_env(self.args(), FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS", FAKE_HOSTLOAD="quiet", FAKE_CHAIN_NO_PUBLISHED_SHA="1")
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("REFERENCE_PROVISIONAL leg=rcpt-", p.stdout)
        res = self.result(p.stdout)
        self.assertEqual((res["reason"], res["rowsAppended"], res["measuredRows"]), ("NO_MEASUREMENT", 4, 0), res)
        rows = [json.loads(l) for l in self.trend.read_text(encoding="utf-8").splitlines() if l.strip()]
        self.assertEqual({(r["status"], r["hostLoadState"], r["hostLoadProvisional"]) for r in rows}, {("RAN", "unknown", True)}, rows)
        self.trend.unlink(missing_ok=True)
        p = self.run_with_env(self.args(), FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS", FAKE_HOSTLOAD="quiet")
        self.assertEqual((self.result(p.stdout)["reason"], self.result(p.stdout)["measuredRows"]), ("OK", 4), p.stdout)

    def test_hostload_mr1_a5_a_receipt_the_row_figures_refused_binds_no_host_load(self) -> None:
        """adversary-55dcf49e.json A5, its input class: a clean zero-exit chain row with a published sha for its receipt and an unchanged quiet, fully collected result.json, but the
        receipt is REFUSED by Get-RowFigures (the validator rejects it, as it does a receipt whose evidence manifest is gone; or its identity is not this run's). RED on 55dcf49e: the
        host-load reader still got that receipt's hash expectations, so the refused row was stamped quiet, provisional=false, collected=true. A refused receipt binds nothing: the row
        reads unknown, provisional and uncollected. The same chain with an accepted receipt (advisory, no signal) still reads quiet."""
        refused = [("validator-invalid", {"FAKE_VALIDATOR_MODE": "invalid"}), ("validator-incomplete", {"FAKE_VALIDATOR_MODE": "incomplete"}),
                   ("validator-unknown-status", {"FAKE_VALIDATOR_MODE": "unknown"}), ("validator-error", {"FAKE_VALIDATOR_MODE": "error"}),
                   ("identity-wrongid", {"FAKE_VALIDATOR_MODE": "advisory", "FAKE_RECEIPT_IDENTITY": "wrongid"}),
                   ("identity-wrongleg", {"FAKE_VALIDATOR_MODE": "advisory", "FAKE_RECEIPT_IDENTITY": "wrongleg"})]
        for label, env in refused:
            with self.subTest(refused=label):
                self.trend.unlink(missing_ok=True)
                p = self.run_with_env(self.args(), FAKE_CHAIN_MODE="ok", FAKE_RECEIPT_OUTCOME="PASS", FAKE_HOSTLOAD="quiet", **env)
                rows = self.trend_rows()
                self.assertEqual(len(rows), 4, p.stdout + p.stderr)
                for r in rows:
                    self.assertEqual((r["hostLoadState"], r["hostLoadProvisional"], r["hostLoadCollected"]), ("unknown", True, False), r)
        for label, validator in (("advisory", "advisory"), ("nosignal", "nosignal")):
            with self.subTest(accepted=label):
                self.trend.unlink(missing_ok=True)
                self.run_with_env(self.args(), FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE=validator, FAKE_RECEIPT_OUTCOME="PASS", FAKE_HOSTLOAD="quiet")
                self.assertEqual({(r["hostLoadState"], r["hostLoadProvisional"], r["hostLoadCollected"]) for r in self.trend_rows()}, {("quiet", False, True)})

    def test_hostload_r4n2_a5_the_chains_host_load_refusal_survives_the_handoff_to_the_baseline_rows(self) -> None:
        """adversary-6596e055.json A5, its input: the chain skipped the host-load read at its deadline (its row: class HOSTLOAD_PROVISIONAL, hostLoadState unknown, hostLoadProvisional
        true, receiptSha256 present) over a clean zero-exit chain, an ADVISORY receipt and a result.json that is still quiet and hash-bound. RED on 077be843: the baseline re-read the
        standing on a fresh 20 s budget, the row became quiet / provisional=false and was counted in measuredRows. The refusal is the chain's to give and the baseline carries it: the rows
        read unknown, provisional and uncollected, none is measured. The same chain without the refusal still reads quiet."""
        self.trend.unlink(missing_ok=True)
        p = self.run_with_env(self.args(), FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS", FAKE_HOSTLOAD="quiet", FAKE_CHAIN_HL_REFUSED="1")
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("REFERENCE_PROVISIONAL leg=rcpt-", p.stdout)
        res = self.result(p.stdout)
        self.assertEqual((res["reason"], res["rowsAppended"], res["measuredRows"]), ("NO_MEASUREMENT", 4, 0), res)
        rows = self.trend_rows()
        self.assertEqual({(r["status"], r["hostLoadState"], r["hostLoadProvisional"], r["hostLoadCollected"]) for r in rows}, {("RAN", "unknown", True, False)}, rows)
        self.trend.unlink(missing_ok=True)
        p = self.run_with_env(self.args(), FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS", FAKE_HOSTLOAD="quiet")
        self.assertEqual((self.result(p.stdout)["reason"], self.result(p.stdout)["measuredRows"]), ("OK", 4), p.stdout)

    # F: the receipt read must be the one this run's leg wrote.
    def test_f_a_receipt_that_is_not_the_one_this_run_wrote_yields_no_figures(self) -> None:
        for ident in ("stale", "wrongid", "wrongleg", "wrongbuild", "wrongvenue"):
            with self.subTest(identity=ident):
                self.trend.unlink(missing_ok=True)
                self.validator_log.unlink(missing_ok=True)
                p = self.run_with_env(self.args(), FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS", FAKE_RECEIPT_IDENTITY=ident)
                self.assertEqual(p.returncode, EXIT["LEG_FAILED"], p.stdout + p.stderr)
                rows = self.trend_rows()
                self.assertEqual(len(rows), 4, rows)
                for r in rows:
                    self.assertEqual((r["status"], r["outcome"]), ("EVIDENCE_INCOMPLETE", "INVALID"), r)
                    self.assertTrue(str(r["failure"]).startswith("EVIDENCE_INCOMPLETE: receipt identity"), r)
                    self.assertTrue(r["fps"] is None and r["drops"] is None and r["stall"] is None, r)
                self.assertEqual(self.validator_calls(), [], "a receipt of another run is never validated, let alone trusted")

    # F r2 (sol blocker): the receipt's subject.backend must be the planned backend, so a CUDA measurement can never land in a CPU-labelled row (or the reverse).
    def test_f_r2_a_receipt_of_the_other_backend_or_naming_none_yields_no_figures(self) -> None:
        for ident in ("wrongbackend", "nobackend"):
            with self.subTest(identity=ident):
                self.trend.unlink(missing_ok=True)
                self.validator_log.unlink(missing_ok=True)
                p = self.run_with_env(self.args(), FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS", FAKE_RECEIPT_IDENTITY=ident)
                self.assertEqual(p.returncode, EXIT["LEG_FAILED"], p.stdout + p.stderr)
                rows = self.trend_rows()
                self.assertEqual(len(rows), 4, rows)
                self.assertEqual({r["backend"] for r in rows}, {"cuda", "cpu"}, rows)    # both directions: a planned-cpu leg with a cuda receipt AND a planned-cuda leg with a cpu one
                for r in rows:
                    self.assertEqual((r["status"], r["outcome"]), ("EVIDENCE_INCOMPLETE", "INVALID"), r)
                    self.assertTrue(str(r["failure"]).startswith("EVIDENCE_INCOMPLETE: receipt identity"), r)
                    self.assertIn("backend", str(r["failure"]), r)
                    self.assertTrue(r["fps"] is None and r["drops"] is None and r["stall"] is None, r)
                self.assertEqual(self.validator_calls(), [], "a receipt of another backend is never validated, let alone trusted")

    def test_f_r2_a_receipt_of_the_planned_backend_keeps_its_figures_whatever_its_case(self) -> None:
        for ident in ("", "upperbackend"):
            with self.subTest(identity=ident):
                self.trend.unlink(missing_ok=True)
                p = self.run_with_env(self.args(), FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS", FAKE_RECEIPT_IDENTITY=ident)
                self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
                rows = self.trend_rows()
                self.assertEqual(len(rows), 4, rows)
                for r in rows:
                    self.assertEqual(r["status"], "RAN", r)
                    self.assertIsNone(r["failure"], r)
                cuda = [r for r in rows if r["backend"] == "cuda"]
                self.assertEqual(len(cuda), 2, rows)
                self.assertTrue(all(r["drops"]["gpuFramesTotal"] == 600 and r["fps"]["presentMonFpsEquivalentMean"] == 59.9 for r in cuda), cuda)

    # F: the trend append is safe under concurrency.
    def test_f_an_appender_holding_the_trend_file_open_does_not_lose_the_rows(self) -> None:
        self.trend.parent.mkdir(parents=True)
        with open(self.trend, "ab") as held:
            held.write(b'{"pre":"existing"}\n')
            held.flush()
            p = self.run_baseline()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        lines = self.trend.read_text(encoding="utf-8").splitlines()
        self.assertEqual(len(lines), 5, lines)
        self.assertEqual(json.loads(lines[0]), {"pre": "existing"})
        self.assertEqual(len({(json.loads(l)["leg"], json.loads(l)["backend"]) for l in lines[1:]}), 4)

    def test_f_two_concurrent_runs_append_whole_lines_to_one_trend_file(self) -> None:
        run2 = self.state / "dual-venue" / "baseline-runs" / "run2"
        args2 = self.args()
        args2[args2.index("-RunDir") + 1] = str(run2)
        env2 = self.env(FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS", FAKE_CHAIN_LOG=str(self.case / "chain-calls-2.log"),
                        FAKE_ROOT=str(self.case / "fake-root-2"), FAKE_HUB_COUNT=str(self.case / "hub-count-2.txt"))
        (self.case / "fake-root-2").mkdir()
        env1 = self.env(FAKE_CHAIN_MODE="ok", FAKE_VALIDATOR_MODE="advisory", FAKE_RECEIPT_OUTCOME="PASS")
        procs = [subprocess.Popen(a, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=e, stdin=subprocess.DEVNULL) for a, e in ((self.args(), env1), (args2, env2))]
        outs = [p.communicate(timeout=300) for p in procs]
        for p, (o, e) in zip(procs, outs):
            self.assertEqual(p.returncode, 0, o + e)
        lines = self.trend.read_text(encoding="utf-8").splitlines()
        self.assertEqual(len(lines), 8, lines)
        parsed = [json.loads(l) for l in lines]      # every line is whole JSON: none interleaved, none truncated
        self.assertEqual(len({(r["runDir"], r["leg"], r["backend"]) for r in parsed}), 8)

    def test_f_the_trend_append_is_serialised_and_shares_the_file(self) -> None:
        text = BASELINE.read_text(encoding="utf-8")
        code = "\n".join(l for l in text.splitlines() if not l.lstrip().startswith("#"))
        self.assertIn("Threading.Mutex", code)
        self.assertNotIn("[IO.FileShare]::Read)", code, "the trend file is opened so that a second appender is refused")

    # nit: NO_SIGNAL is readable but carries no figure.
    def test_nit_no_signal_is_not_listed_among_the_figure_bearing_verdicts(self) -> None:
        text = BASELINE.read_text(encoding="utf-8")
        self.assertNotIn("ADVISORY / NO_SIGNAL / VERIFIED", text)
        self.assertTrue([l for l in text.splitlines() if l.lstrip().startswith("#") and "NO_SIGNAL" in l and "no figure" in l], "no comment says NO_SIGNAL carries no figure")

    # ---------------------------------------------------------------- static guards
    def test_the_runner_never_starts_the_app_or_a_scheduled_task_or_edits_the_autopilot(self) -> None:
        text = BASELINE.read_text(encoding="utf-8")
        code = "\n".join(l for l in text.splitlines() if not l.lstrip().startswith("#"))
        for forbidden in ("MLVApp.exe", "Register-ScheduledTask", "schtasks", "hub-autopilot", "Start-Process"):
            self.assertNotIn(forbidden, code, forbidden)
        self.assertTrue(text.isascii(), "ASCII-only .ps1")
        self.assertIn("-PreferQuietWindows", code)
        self.assertIn("Get-DvVenueRole", code)

    def result_file(self) -> dict:
        return json.loads((self.run_dir / "baseline-result.json").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
