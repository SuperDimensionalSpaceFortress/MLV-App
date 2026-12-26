"""Tests for VENUE-CHAIN-RUNNER-1: the tracked venue chain runner tools/profiling/dual-venue/Invoke-VenueChain.ps1 and its VenueChain.psm1.

WHAT IS PINNED (the three ways the hand-written fleet-runs chains failed on 2026-10-09)
  * MUTUAL WAIT: the old rules are reproduced in a fixture and shown to block each other (FILM-FLAVOR-2 venue-wait-then-chain.ps1:16-34 waits
    while another fleet-runs chain*/leg* process lives; BACKLOG-1 r1c quiet.ps1:27-46 waits while a live lane's prompt names bachelor). Two
    runner chains in the same situation never block each other: the second runs after the first releases its claim.
  * HOLD WHILE WAITING: a chain holds the venue claim only around a leg. Its quiet wait runs with no claim; the re-probe under the claim is one probe.
  * EXIT 6: Wait-VenueQuiet exit 6 (VENUE_QUIET_UNKNOWN = not measured) means the leg is NOT run; -OnUnknown Stop (default) stops the chain.
  * the claim: atomic, a stale claim (dead pid, reused pid, expired) is broken exactly once, a live claim blocks until the deadline.
  * the per-hour QUIET-rate table from gate logs, and -PreferQuietWindows' choice of hour.

Offline only: Wait-VenueQuiet and Invoke-VenueLeg are replaced by fake scripts passed with -QuietScript / -LegScript, and every claim lives in a
temp -ClaimDir. Nothing here reaches a venue, the board's claim path, or a process other than the ones the test starts.
Mutation tests: the guarding statement is taken out of a COPY of the runner and the scenario must change.
Windows-only (PowerShell tools).
"""

from __future__ import annotations

import ast
import glob
import hashlib
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from datetime import datetime, timedelta, timezone
from fractions import Fraction
from pathlib import Path

from tools.repo_hygiene.test_real_root_kill_trials import KillTrial, first_valid_trial, names_the_older_children
from tools.repo_hygiene.venue_fixture_modules import copy_with_siblings, cross_tree_modules, sibling_modules

ROOT = Path(__file__).resolve().parents[2]
DV = ROOT / "tools" / "profiling" / "dual-venue"
RUNNER = DV / "Invoke-VenueChain.ps1"
MODULE = DV / "VenueChain.psm1"
PWSH = shutil.which("pwsh")
requires_windows_pwsh = unittest.skipIf(PWSH is None or sys.platform != "win32", "needs pwsh on Windows")

SHA = "a" * 40
MANIFEST = "b" * 64
# one claim request: a file named by its slot number (VenueChainSupplementaryTests.CLAIM_ATTEMPT_COUNTER, r3) holding the venue it requested; ASCII only and matched
# whole (r3 pass 6 A5: \d took Unicode digits and $ took a trailing LF), and a venue may start with a digit as VenueChain.psm1 allows
CLAIM_ATTEMPT_SLOT = re.compile(r"[0-9]{6}", re.ASCII)
CLAIM_ATTEMPT_VENUE = re.compile(r"[a-z0-9][a-z0-9-]*", re.ASCII)
# VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (EFVLS r3 A8): the chain runs the leg's own spec predicate before CHAIN_START, so a fixture spec is one Invoke-VenueLeg accepts
# (schema, card, legId, backends, the scaleFactor every committed spec carries) -- the shape the lease batch fixtures already use.
VALID_SPEC = {"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": "fx", "backends": ["cuda", "cpu"], "scaleFactor": 1}
SUPP_SPEC_BASE = {"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "backends": ["cpu"], "scaleFactor": 1}

# r4 (adversary pass 6 A1): the job generators whose own parameter ranges the shared preflight must match, and the numeric generatorArgs members
# Invoke-VenueLeg forwards to the playback generator (member -> (generator parameter, the leg's cast)); a test pins both to their sources.
PLAYBACK_GEN = ROOT / "tools" / "profiling" / "bachelor" / "playback-attr-3-cuda-job.ps1"
EXPORT_GEN = ROOT / "tools" / "profiling" / "bachelor" / "export-stage-job.ps1"
PLAYBACK_FORWARDED_NUMERIC_ARGS = {
    "cpuQuiescenceThresholdPercent": ("CpuQuiescenceThresholdPercent", "double"), "swapInterval": ("SwapInterval", "int"),
    "rawPrefetchDecoders": ("RawPrefetchDecoders", "int"), "playbackMaxThreads": ("PlaybackMaxThreads", "int"),
    "cudaLaunchTimingMinMs": ("CudaLaunchTimingMinMs", "double"), "reconOmpThreads": ("ReconOmpThreads", "int"),
    "prepOmpThreads": ("PrepOmpThreads", "int"), "scopeIntervalMs": ("ScopeIntervalMs", "int"),
    "playbackRenderLookaheadFrames": ("PlaybackRenderLookaheadFrames", "int"),
}


def generator_ranges(path: Path) -> dict[str, tuple[str, float | int, float | int]]:
    """A generator's [ValidateRange(lo, hi)] [int|double]$Param declarations (comment lines between them allowed): param -> (cast, lo, hi), each bound as the cast reads it."""
    text = path.read_text(encoding="utf-8")
    out: dict[str, tuple[str, float | int, float | int]] = {}
    for m in re.finditer(r"\[ValidateRange\(\s*([-0-9.]+)\s*,\s*([-0-9.]+)\s*\)\]\s*(?:#[^\n]*\n\s*)*\[(int|double)\]\$(\w+)", text):
        conv = int if m.group(3) == "int" else float
        out[m.group(4)] = (m.group(3), conv(float(m.group(1))), conv(float(m.group(2))))
    return out

# Wait-VenueQuiet stand-in. Mode per call from FAKE_QUIET_MODES (comma list, the last repeats), counted per run dir. Records each call with whether
# THIS run's claim was held at that moment (the claim file exists and names this run dir).
FAKE_QUIET = r"""
param([string]$Venue, [string]$WorkDir, [string]$GateLog, [double]$ThresholdPercent = 20, [int]$MaxWaitSec = 1800, [int]$RecheckSec = 90, [int]$MaxAdmissionWaitSec = 0)
$runDir = Split-Path -Parent $WorkDir
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
$countFile = Join-Path $runDir 'fake-quiet-count.txt'
$n = $(if (Test-Path -LiteralPath $countFile) { [int](Get-Content -LiteralPath $countFile) } else { 0 })
Set-Content -LiteralPath $countFile -Value ($n + 1)
$modes = @(([string]$env:FAKE_QUIET_MODES) -split ',' | Where-Object { $_ })
if ($modes.Count -eq 0) { $modes = @('QUIET') }
$mode = $modes[[Math]::Min($n, $modes.Count - 1)]
if ($MaxWaitSec -gt 0 -and $env:FAKE_QUIET_SLEEP_PRE) { Start-Sleep -Milliseconds ([int]([double]$env:FAKE_QUIET_SLEEP_PRE * 1000)) }
$held = $false
if ($env:FAKE_CLAIM_PATH -and (Test-Path -LiteralPath $env:FAKE_CLAIM_PATH)) {
    try { $c = Get-Content -LiteralPath $env:FAKE_CLAIM_PATH -Raw | ConvertFrom-Json; $held = ([string]$c.runDir -eq $runDir) } catch { $held = $false }
}
if ($env:FAKE_QUIET_LOG) { Add-Content -LiteralPath $env:FAKE_QUIET_LOG -Value ("{0} {1} maxWait={2} ownClaimHeld={3} mode={4}" -f [DateTime]::UtcNow.Ticks, (Split-Path -Leaf $runDir), $MaxWaitSec, $held, $mode) }
switch ($mode) {
    'QUIET' { 'PROBE venue-quiet-probe-x bachelor samples=5.0/5.0/5.0 mean=5.0% state=QUIET'; "QUIET mean=5.0% threshold=$ThresholdPercent% waitedSec=1"; exit 0 }
    'COOLDOWN' { "COOLDOWN_UNMET mean=32.0% threshold=$ThresholdPercent% waitedSec=544"; exit 0 }
    'FOREIGN' { 'FOREIGN_FLOOR owners=explorer:17204,textinputhost:23596,bloody7:21612 floorMean=32.0% waitedSec=180 probes=3'; "COOLDOWN_UNMET mean=32.0% threshold=$ThresholdPercent% waitedSec=180"; exit 0 }
    'UNKNOWN' { "VENUE_QUIET_UNKNOWN mean=UNKNOWN threshold=$ThresholdPercent% waitedSec=1 reason=probe-failed note=fake"; exit 6 }
    'NOVERDICT' { 'GATE quiet-probe bachelor queued=0 running=0'; exit 0 }
    'BUSY' { 'GATE_BUSY quiet-probe waitedSec=1'; exit 3 }
    'UNREADABLE' { 'GATE_UNREADABLE quiet-probe bachelor'; 'DECISION UNKNOWN mean=UNKNOWN'; exit 4 }
    'ODD' { 'something'; exit 9 }
}
"""

# Invoke-VenueLeg stand-in: records START/END (UTC ticks) to FAKE_LEG_LOG, sleeps FAKE_LEG_SLEEP, and lays out a receipt path + run summary like
# Invoke-VenueLeg does when FAKE_LEG_PRELOADS (comma list, one per call) is set.
FAKE_LEG = r"""
param([string]$Venue, [string]$LegSpec, [string]$SourceCommit, [string]$BuildManifestSha256, [string]$Backend = '', [string]$SheetCopyDir = '')
$leaf = Split-Path -Leaf $LegSpec
if ($env:FAKE_LEG_LOG) { Add-Content -LiteralPath $env:FAKE_LEG_LOG -Value ("START {0} {1} {2}" -f [DateTime]::UtcNow.Ticks, $leaf, $PID) }
if ($env:FAKE_LEG_SLEEP) { Start-Sleep -Milliseconds ([int]([double]$env:FAKE_LEG_SLEEP * 1000)) }
# r1 (VENUE-CHAIN-UNHEALTHY-STREAK-STOP-1): FAKE_LEG_OUTCOMES = comma list of OUTCOME or OUTCOME:DETAIL, one per call (the last repeats), counted in FAKE_LEG_ROOT;
# the leg prints DVE_OUTCOME / DVE_DETAIL / DVE_RECEIPT_PATH (<root>\receipts\CARD-1\<leg>\<venue>\rcpt-<n>.json) as Invoke-VenueLeg does. FAKE_LEG_DELETE_PATH is
# removed by the leg (a file vanishing under a live chain).
if ($env:FAKE_LEG_DELETE_PATH) { Remove-Item -LiteralPath $env:FAKE_LEG_DELETE_PATH -Force -ErrorAction SilentlyContinue }
if ($env:FAKE_LEG_OUTCOMES) {
    $oc = Join-Path $env:FAKE_LEG_ROOT 'fake-leg-outcome-count.txt'
    $k = $(if (Test-Path -LiteralPath $oc) { [int](Get-Content -LiteralPath $oc) } else { 0 })
    Set-Content -LiteralPath $oc -Value ($k + 1)
    $items = @($env:FAKE_LEG_OUTCOMES -split ',')
    $parts = ($items[[Math]::Min($k, $items.Count - 1)] -split ':', 2)
    "DVE_OUTCOME=$($parts[0])"
    if ($parts.Count -gt 1) { "DVE_DETAIL=$($parts[1])" }
    "DVE_RECEIPT_PATH=$(Join-Path $env:FAKE_LEG_ROOT ('receipts\CARD-1\' + [IO.Path]::GetFileNameWithoutExtension($leaf) + '\' + $Venue + '\rcpt-' + ($k + 1) + '.json'))"
} else { 'DVE_OUTCOME=PASS' }
if ($env:FAKE_LEG_PRELOADS) {
    $root = $env:FAKE_LEG_ROOT
    $countFile = Join-Path $root 'fake-leg-count.txt'
    $n = $(if (Test-Path -LiteralPath $countFile) { [int](Get-Content -LiteralPath $countFile) } else { 0 })
    Set-Content -LiteralPath $countFile -Value ($n + 1)
    $vals = @($env:FAKE_LEG_PRELOADS -split ',')
    $id = [guid]::NewGuid().ToString()
    $rdir = Join-Path $root "receipts\CARD-1\$([IO.Path]::GetFileNameWithoutExtension($leaf))\$Venue"
    New-Item -ItemType Directory -Force -Path $rdir | Out-Null
    $rp = Join-Path $rdir "$id.json"; Set-Content -LiteralPath $rp -Value '{}'
    $edir = Join-Path $root "evidence\$id"; New-Item -ItemType Directory -Force -Path $edir | Out-Null
    $v = $vals[[Math]::Min($n, $vals.Count - 1)]
    if ($v -ne 'none') { Set-Content -LiteralPath (Join-Path $edir 'summary.json') -Value ('{"cpuQuiescence":{"timeMeanPercent":' + $v + '}}') }
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1: FAKE_LEG_HOSTLOADS per call = the smoke result.json's hostLoad: quiet (default) | cim (collected=false CimException) | none
    $hls = @(([string]$env:FAKE_LEG_HOSTLOADS) -split ',' | Where-Object { $_ }); $hl = $(if ($hls.Count -gt 0) { $hls[[Math]::Min($n, $hls.Count - 1)] } else { 'quiet' })
    # r6 (sol r5 B2): expshape = a CIM-failed result.json and, in the receipt slot, a receipt shaped like an export receipt that binds nothing
    $hlBlock = $(if ($hl -eq 'cim' -or $hl -eq 'expshape') { '{"before":{"collected":false,"error":"collection failed: CimException"},"after":{"collected":false,"error":"collection failed: CimException"},"state":"unknown","provisional":true}' } else { '{"before":{"collected":true},"after":{"collected":true},"state":"quiet","provisional":false}' })
    if ($hl -ne 'none') {
        $resPath = Join-Path $edir 'result.json'; Set-Content -LiteralPath $resPath -Value ('{"hostLoad":' + $hlBlock + '}')
        # like the real leg, the receipt binds the smoke result (evidence.resultJsonSha256; adversary-b0c05520.json A1)
        Set-Content -LiteralPath $rp -Value ('{"evidence":{"resultJsonSha256":"' + (Get-FileHash -LiteralPath $resPath -Algorithm SHA256).Hash.ToLowerInvariant() + '"}}')
    }
    if ($hl -eq 'expshape') { Set-Content -LiteralPath $rp -Value ('{"schema":"mlv-app/dual-venue-receipt/v1","scale":null,"display":null,"evidence":{},"export":{"format":"prores","receiptSha256":"' + ('0' * 64) + '","verdict":null}}') }
    "DVE_RECEIPT_PATH=$rp"
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (A5): like the real leg, the sha256 of the receipt bytes it wrote. FAKE_LEG_SWAP_RECEIPT=1 then swaps in a quiet
    # receipt + result.json pair that binds itself (the adversary's input): the chain must read it unknown.
    "DVE_RECEIPT_SHA256=$((Get-FileHash -LiteralPath $rp -Algorithm SHA256).Hash)"
    if ($env:FAKE_LEG_SWAP_RECEIPT -eq '1') {
        $swapRes = Join-Path $edir 'result.json'; Set-Content -LiteralPath $swapRes -Value '{"hostLoad":{"state":"quiet","provisional":false,"before":{"collected":true},"after":{"collected":true}}}'
        Set-Content -LiteralPath $rp -Value ('{"evidence":{"resultJsonSha256":"' + (Get-FileHash -LiteralPath $swapRes -Algorithm SHA256).Hash.ToLowerInvariant() + '"}}')
    }
}
if ($env:FAKE_LEG_LOG) { Add-Content -LiteralPath $env:FAKE_LEG_LOG -Value ("END {0} {1} {2}" -f [DateTime]::UtcNow.Ticks, $leaf, $PID) }
# r2: the leg whose spec file name equals FAKE_LEG_FAIL_LEAF dies with FAKE_LEG_FAIL_CODE AFTER printing DVE_OUTCOME=PASS (a crash that leaves a stale verdict line).
if ($env:FAKE_LEG_FAIL_LEAF -and $env:FAKE_LEG_FAIL_LEAF -eq $leaf) { exit ([int]$env:FAKE_LEG_FAIL_CODE) }
exit 0
"""

# The OLD rules, reproduced as fixtures scoped to a temp fleet-runs root (so no real process on this machine can satisfy them).
# A = FILM-FLAVOR-2 venue-wait-then-chain.ps1:16-22 + 29-34: wait while any OTHER fleet-runs chain*/leg*/run-leg* .ps1 process is alive.
OLD_WAITER_A = r"""
param([string]$Root, [string]$Self, [int]$MaxSec = 10)
$lane = Join-Path $Root "fleet-runs\$Self"
$me = Get-Process -Id $PID
@{ state = 'running'; containment = @{ runnerPid = $PID; runnerCreatedUtc = $me.StartTime.ToUniversalTime().ToString('o') } } | ConvertTo-Json | Set-Content (Join-Path $lane 'opus-001.receipt.json')
Set-Content (Join-Path $Root "$Self.started") 'x'
while (@(Get-ChildItem $Root -Filter '*.started').Count -lt 2) { Start-Sleep -Milliseconds 200 }
function Other-Chains {
    @(Get-CimInstance Win32_Process -Filter "Name='pwsh.exe' OR Name='powershell.exe'" -ErrorAction SilentlyContinue | Where-Object {
        $c = [string]$_.CommandLine
        $c -and $c.Contains($Root) -and $c -notmatch [regex]::Escape($Self) -and
        ($c -match '\\fleet-runs\\[^"]*\\(chain[^\\"]*|leg[^\\"]*|run-leg[^\\"]*)\.ps1' -or $c -match 'Invoke-VenueLeg\.ps1')
    })
}
$t0 = Get-Date
while (((Get-Date) - $t0).TotalSeconds -lt $MaxSec) {
    $o = Other-Chains
    if ($o.Count -gt 0) { "OTHER_CHAIN_LIVE " + (($o | ForEach-Object { "pid=$($_.ProcessId)" }) -join ' '); Start-Sleep -Seconds 1; continue }
    'LEG_RAN'; exit 0
}
"OLD_RULE_TIMEOUT blockedSec=$([int]((Get-Date) - $t0).TotalSeconds)"
exit 9
"""

# B = BACKLOG-1 r1c quiet.ps1:19-49 (Test-AliveAt + Get-LaneScan) and 65-76: wait while any OTHER live lane (receipt state=running, pid alive at its
# created time) has a prompt naming bachelor.
OLD_WAITER_B = r"""
param([string]$Root, [string]$Self, [int]$MaxSec = 10)
$lane = Join-Path $Root "fleet-runs\$Self"
$me = Get-Process -Id $PID
@{ state = 'running'; containment = @{ runnerPid = $PID; runnerCreatedUtc = $me.StartTime.ToUniversalTime().ToString('o') } } | ConvertTo-Json | Set-Content (Join-Path $lane 'opus-001.receipt.json')
Set-Content (Join-Path $Root "$Self.started") 'x'
while (@(Get-ChildItem $Root -Filter '*.started').Count -lt 2) { Start-Sleep -Milliseconds 200 }
function Test-AliveAt([object]$ProcId, [object]$CreatedUtc) {
    if (-not $ProcId -or -not $CreatedUtc) { return $false }
    $p = Get-Process -Id ([int]$ProcId) -EA SilentlyContinue
    if (-not $p) { return $false }
    try { $c = ([DateTime]$CreatedUtc).ToUniversalTime() } catch { return $false }
    [Math]::Abs(($p.StartTime.ToUniversalTime() - $c).TotalSeconds) -lt 10
}
function Get-LaneScan {
    $rows = @()
    foreach ($d in Get-ChildItem (Join-Path $Root 'fleet-runs') -Directory -Filter 'lane-*') {
        if ($d.Name -eq $Self) { continue }
        foreach ($rc in Get-ChildItem $d.FullName -Filter '*.receipt.json' -EA SilentlyContinue) {
            try { $j = Get-Content $rc.FullName -Raw | ConvertFrom-Json } catch { continue }
            if ($j.state -ne 'running') { continue }
            if (-not (Test-AliveAt $j.containment.runnerPid $j.containment.runnerCreatedUtc)) { continue }
            $pf = Get-ChildItem $d.FullName -Filter 'prompt.md' -EA SilentlyContinue | Select-Object -First 1
            $names = $pf -and ((Get-Content $pf.FullName -Raw) -match '(?i)bachelor')
            $rows += [pscustomobject]@{ lane = $d.Name; blocking = [bool]$names }
        }
    }
    $rows
}
$t0 = Get-Date
while (((Get-Date) - $t0).TotalSeconds -lt $MaxSec) {
    $lb = @(Get-LaneScan | Where-Object blocking).Count
    if ($lb -gt 0) { "LANES blocking=$lb"; Start-Sleep -Seconds 1; continue }
    'LEG_RAN'; exit 0
}
"OLD_RULE_TIMEOUT blockedSec=$([int]((Get-Date) - $t0).TotalSeconds)"
exit 9
"""


def utc_iso(dt: datetime) -> str:
    return dt.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def pwsh_text(command: str) -> str:
    return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command], capture_output=True, text=True, timeout=60, check=True).stdout.strip()


def process_start_iso(pid: int) -> str:
    return pwsh_text(f"(Get-Process -Id {pid}).StartTime.ToUniversalTime().ToString('o')")


def chain_result(stdout: str) -> dict:
    lines = [l for l in stdout.splitlines() if l.startswith("CHAIN_RESULT=")]
    if not lines:
        raise AssertionError("no CHAIN_RESULT line in:\n" + stdout)
    return json.loads(lines[-1][len("CHAIN_RESULT="):])


# CI-FLAKE-VENUE-CHAIN-STALLED-CACHE-BOUND-1: the two output lines of the stalled-cache-read test, checked by ONE helper that the real test and the forced-timing rows
# share. Each line is `UNREACHABLE [] no answer in <X> s[ (the call's end cut the 5 s bound short)] inside=<n>`: X is the wait the module gave the read (what was left of
# the 2 s bound on the call's clock) and n is the whole call's wall time floored to seconds.
STALLED_READ_LINE_CAPPED = re.compile(r"UNREACHABLE \[\] no answer in ([0-9]+(?:\.[0-9]{1,2})?) s \(the call's end cut the 5 s bound short\) inside=(0|[1-9][0-9]{0,8})")
STALLED_READ_LINE_PLAIN = re.compile(r"UNREACHABLE \[\] no answer in ([0-9]+(?:\.[0-9]{1,2})?) s inside=(0|[1-9][0-9]{0,8})")


def stalled_read_line_problem(line: str, capped: bool) -> "str | None":
    """None when the line is a bounded stall, else why not. capped: the -TimeoutSec 5 -CallCapSec 2 line (X in [1.0, 2.0)); plain: the -TimeoutSec 2 line (X in [1.0, 2.0])."""
    m = (STALLED_READ_LINE_CAPPED if capped else STALLED_READ_LINE_PLAIN).fullmatch(line)
    if m is None:
        return f"not the {'capped' if capped else 'plain'} stalled-read line: {line!r}"
    waited, inside = float(m.group(1)), int(m.group(2))
    if not (1.0 <= waited and (waited < 2.0 if capped else waited <= 2.0)):
        return f"the read waited {waited} s, outside its 2 s bound: {line!r}"
    # inside is the whole call's wall time floored to seconds, and the wait X (what was left of the 2 s bound on the call's clock) is at most that call's time, so a call
    # that returns under 2.000 s floors to 1 while X still prints 1.0-2.0 (r9: `no answer in 2 s inside=1`). The lower bound is therefore 1, not 2, whatever X is in
    # its accepted range. The upper bound stays tight: 4 and up means the read outlived its 2 s bound by more than a second of slack (a 20 s stall prints inside=20).
    if not 1 <= inside <= 3:
        return f"inside={inside} is not within 1..3 for a read bounded at 2 s (waited {waited} s): {line!r}"
    return None


@requires_windows_pwsh
class VenueFixtureModuleCopyTests(unittest.TestCase):
    """BACHELOR-THERMAL-GATE-WAIT-1 r14 (CI-B1): the scratch copies the mutation fixtures run must carry every sibling module VenueChain.psm1 imports."""

    def import_copy(self, folder: Path) -> subprocess.CompletedProcess:
        script = (f"$ErrorActionPreference = 'Stop'; Import-Module '{folder / MODULE.name}' -Force -DisableNameChecking\n"
                  "& (Get-Module VenueChain) { (Get-Command ConvertFrom-VenueJsonRawIdentity).Module.Path }")
        return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120, stdin=subprocess.DEVNULL)

    def test_ci_b1_the_derived_sibling_set_names_the_raw_json_module(self) -> None:
        self.assertIn("VenueRawJson.psm1", [p.name for p in sibling_modules(MODULE)])

    def test_ci_b1_a_scratch_copy_with_its_siblings_imports_and_resolves_them_from_the_scratch_dir(self) -> None:
        with tempfile.TemporaryDirectory(prefix="ci-b1-") as tmp:
            # a dir of its own: copy_with_siblings also writes the neighbouring-folder modules beside it (..\bachelor)
            folder = Path(os.path.realpath(tmp)) / "dual-venue"
            copy_with_siblings(MODULE, folder)
            r = self.import_copy(folder)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertEqual(Path(r.stdout.strip()), folder / "VenueRawJson.psm1")

    def test_r5_ci_the_derived_cross_tree_set_names_the_claim_shape_predicates_module(self) -> None:
        # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r5 (hosted Tests run 43580040634): VenueChain.psm1 reads ..\bachelor\AttrCudaArtifacts.psm1 as text (Get-VenueClaimShapeSource)
        self.assertIn("..\\bachelor\\AttrCudaArtifacts.psm1", cross_tree_modules(MODULE))

    def test_r5_ci_a_scratch_copy_reads_the_claim_shape_predicate_from_its_own_scratch_tree(self) -> None:
        # the staged-manifest read takes the predicate's text from <module dir>\..\bachelor; a scratch copy must find the scratch tree's copy, never the repo's
        with tempfile.TemporaryDirectory(prefix="ci-r5-") as tmp:
            folder = Path(os.path.realpath(tmp)) / "dual-venue"
            copy_with_siblings(MODULE, folder)
            scratch = folder.parent / "bachelor" / "AttrCudaArtifacts.psm1"
            self.assertTrue(scratch.is_file(), "the neighbouring-folder module was not copied beside the scratch dir")
            marker = "# r5-ci scratch marker"
            scratch.write_text(scratch.read_text(encoding="utf-8").replace("function Get-AttrCudaBuildManifestClaimSha256 {", "function Get-AttrCudaBuildManifestClaimSha256 {\n" + marker, 1), encoding="utf-8")
            script = (f"$ErrorActionPreference = 'Stop'; Import-Module '{folder / MODULE.name}' -Force -DisableNameChecking\n"
                      "& (Get-Module VenueChain) { Get-VenueClaimShapeSource }")
            r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120, stdin=subprocess.DEVNULL)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn(marker, r.stdout, "the scratch module read the predicate from somewhere other than its own scratch tree")

    def test_r5_ci_control_a_scratch_copy_without_the_neighbouring_module_is_a_typed_refusal(self) -> None:
        # the failure the hosted run hit, now typed: with no ..\bachelor beside the copy, the predicate read says which file it could not read
        with tempfile.TemporaryDirectory(prefix="ci-r5-") as tmp:
            folder = Path(os.path.realpath(tmp)) / "dual-venue"
            folder.mkdir()
            for sibling in sibling_modules(MODULE):
                shutil.copy2(sibling, folder / sibling.name)
            shutil.copy2(MODULE, folder / MODULE.name)
            script = (f"$ErrorActionPreference = 'Stop'; Import-Module '{folder / MODULE.name}' -Force -DisableNameChecking\n"
                      "& (Get-Module VenueChain) { Get-VenueClaimShapeSource }")
            r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120, stdin=subprocess.DEVNULL)
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("VENUE_CLAIM_PREDICATE_UNREADABLE", r.stdout + r.stderr)
            self.assertIn("AttrCudaArtifacts.psm1", r.stdout + r.stderr)

    def test_ci_b1_control_a_scratch_copy_without_its_siblings_stops_on_the_import(self) -> None:
        # the failure the hosted run hit: with only the module copied, the import stops before any mutation under test
        with tempfile.TemporaryDirectory(prefix="ci-b1-") as tmp:
            folder = Path(os.path.realpath(tmp))
            shutil.copy2(MODULE, folder / MODULE.name)
            r = self.import_copy(folder)
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("VenueRawJson.psm1", r.stdout + r.stderr)


def runner_relative_data_folders() -> list[str]:
    """The data folders the runner reads beside itself (`Join-Path $here "<folder>\\..."`: today legs and legsets), derived from its text."""
    return sorted(set(re.findall(r'Join-Path \$here "([\w-]+)\\', RUNNER.read_text(encoding="utf-8"))))


def copy_runner_for_test(dest_dir: Path) -> Path:
    """copy_with_siblings(RUNNER, dest_dir) plus every runner-relative data folder (r3, adversary pass 5 A4), so the copy plans a bare leg name or a -LegSet as the real runner does.
    Every test copy of the runner in this file is made here."""
    copy = copy_with_siblings(RUNNER, dest_dir)
    for folder in runner_relative_data_folders():
        shutil.copytree(RUNNER.parent / folder, dest_dir / folder, dirs_exist_ok=True)
    return copy


def assert_plan_inputs_copied(tc: unittest.TestCase, runner_copy: Path) -> None:
    """VENUE-CHAIN-SUPP-REREAD-TIMEOUT-CLASS-1 r3 (adversary pass 5 A4): a test copy of the runner holds every runner-relative data folder, file for file, so a bare leg name
    and a -LegSet resolve on it as on the real runner (and never exit 2 on a missing folder)."""
    # r4 (adversary pass 7 A5): file for file means name AND bytes: a copy whose legsets\display-matrix.json was emptied to {} kept every name and still refused -LegSet
    def files(root: Path) -> dict[str, str]:
        return {p.relative_to(root).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest() for p in root.rglob("*") if p.is_file()} if root.is_dir() else {}
    folders = runner_relative_data_folders()
    tc.assertEqual(folders, ["legs", "legsets"], "the runner's runner-relative data folders changed: re-check every test copy of the runner")
    for folder in folders:
        tc.assertEqual(files(runner_copy.parent / folder), files(RUNNER.parent / folder), f"the test copy {runner_copy} lacks the runner's {folder}\\ tree, or holds other bytes in it")


def refuse_empty_claim_counter(env: dict) -> dict:
    """r4 (adversary pass 6 A3, second input): an env whose VC_TEST_CLAIM_ATTEMPTS is set to '' turns the claim-attempt counter off (its guard is the value's truthiness),
    so a "no claim" row would read an empty list after a real request. Both classes' env() refuse it."""
    if "VC_TEST_CLAIM_ATTEMPTS" in env and not env["VC_TEST_CLAIM_ATTEMPTS"]:
        raise AssertionError("VC_TEST_CLAIM_ATTEMPTS='' turns the claim-attempt counter off: pass a counter folder")
    return env


@requires_windows_pwsh   # (r3 pass 6 A1: the r3 helpers go ABOVE this decorator, never between it and the class)
class VenueChainRunnerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = Path(tempfile.mkdtemp(prefix="venue-chain-"))
        cls.fake_quiet = cls.tmp / "fake-quiet.ps1"
        cls.fake_quiet.write_text(FAKE_QUIET, encoding="utf-8")
        cls.fake_leg = cls.tmp / "fake-leg.ps1"
        cls.fake_leg.write_text(FAKE_LEG, encoding="utf-8")
        cls.specs = []
        for name in ("fx-a", "fx-b", "fx-c"):
            p = cls.tmp / f"{name}.json"
            p.write_text(json.dumps({**VALID_SPEC, "legId": name}), encoding="utf-8")
            cls.specs.append(p)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def setUp(self) -> None:
        self.case = Path(tempfile.mkdtemp(prefix="case-", dir=self.tmp))
        self.claims = self.case / "claims"
        self.claim_path = self.claims / "bachelor.claim.json"
        self.quiet_log = self.case / "quiet-calls.log"
        self.leg_log = self.case / "leg-calls.log"
        self.attempts_dir = self.case / "claim-attempts"   # r2: one file per claim request (VenueChainSupplementaryTests.CLAIM_ATTEMPT_COUNTER)
        self.attempts_dir.mkdir()

    # ---------------------------------------------------------------- helpers
    def env(self, **extra: str) -> dict:
        e = dict(os.environ)
        e.update({"FAKE_QUIET_LOG": str(self.quiet_log), "FAKE_LEG_LOG": str(self.leg_log), "FAKE_CLAIM_PATH": str(self.claim_path), "FAKE_LEG_ROOT": str(self.case),
                  "VC_TEST_CLAIM_ATTEMPTS": str(self.attempts_dir)})
        e.update(extra)
        return refuse_empty_claim_counter(e)

    def claim_attempts(self) -> list[str]:
        """The venue of every claim request the chain made, in order (chain_args' instrumented copy and every mutated copy count them)."""
        return VenueChainSupplementaryTests.read_claim_attempts(self.attempts_dir)

    def chain_args(self, run_dir: Path, specs: list[Path], *extra: str, runner: Path = RUNNER, deadline_sec: int = 120, quiet: Path | None = None) -> list[str]:
        # r2 (adversary pass 3 A2): a row that runs the real runner runs it beside an instrumented VenueChain.psm1 copy, so its "no claim" checks count claim attempts too
        # (unchanged otherwise: copy_with_siblings carries every module and data file the runner reads, as each mutated row's copy does)
        if runner == RUNNER:
            runner = self.instrumented_runner()
        return [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(runner), "-Venue", "bachelor",
                "-LegSpec", ",".join(str(s) for s in specs), "-RunDir", str(run_dir), "-SourceCommit", SHA, "-BuildManifestSha256", MANIFEST,
                "-ClaimDir", str(self.claims), "-QuietScript", str(quiet or self.fake_quiet), "-LegScript", str(self.fake_leg),
                "-CooldownSec", "0", "-ClaimPollSec", "1", "-DeadlineUtc", utc_iso(datetime.now(timezone.utc) + timedelta(seconds=deadline_sec)), *extra]

    def run_chain(self, run_dir: Path, specs: list[Path], *extra: str, env: dict | None = None, runner: Path = RUNNER, deadline_sec: int = 120, quiet: Path | None = None) -> subprocess.CompletedProcess:
        return subprocess.run(self.chain_args(run_dir, specs, *extra, runner=runner, deadline_sec=deadline_sec, quiet=quiet), capture_output=True, text=True, timeout=300, env=env or self.env())

    def instrumented_runner(self) -> Path:
        """The real runner, unmutated, beside a VenueChain.psm1 copy that counts every claim attempt (one copy per class run)."""
        cls = type(self)
        if cls.__dict__.get("_instrumented") is None or not cls._instrumented.exists():
            d = Path(tempfile.mkdtemp(prefix="instr-", dir=cls.tmp))
            copy_runner_for_test(d)   # r3 (pass 5 A4): with the legs\ and legsets\ trees
            vc = d / "VenueChain.psm1"
            vtext = vc.read_text(encoding="utf-8")
            anchor, counter = VenueChainSupplementaryTests.CLAIM_ATTEMPT_ANCHOR, VenueChainSupplementaryTests.CLAIM_ATTEMPT_COUNTER
            self.assertEqual(vtext.count(anchor), 1, "the claim-attempt counter's anchor in VenueChain.psm1 changed")
            vc.write_text(vtext.replace(anchor, anchor + counter), encoding="utf-8")
            cls._instrumented = d / RUNNER.name
        return cls._instrumented

    def leg_calls(self) -> list[str]:
        return self.leg_log.read_text(encoding="utf-8").splitlines() if self.leg_log.exists() else []

    def quiet_calls(self) -> list[str]:
        return self.quiet_log.read_text(encoding="utf-8").splitlines() if self.quiet_log.exists() else []

    def chain_log(self, run_dir: Path) -> list[str]:
        return (run_dir / "chain.log").read_text(encoding="utf-8").splitlines()

    def mutated_runner(self, old: str, new: str, count: int | None = None) -> Path:
        d = Path(tempfile.mkdtemp(prefix="mut-", dir=self.case))
        text = RUNNER.read_text(encoding="utf-8")
        found = text.count(old)
        self.assertGreater(found, 0, f"mutation anchor not in the runner: {old!r}")
        if count is not None:
            self.assertEqual(found, count, f"mutation anchor count changed: {old!r}")
        copy_runner_for_test(d)   # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (r3 pass 5 A4: and the legs\ and legsets\ trees): the runner's own siblings (VenueLegSpecPreflight.psm1, DualVenueRunner.psm1), then the mutated text over the copy
        (d / RUNNER.name).write_text(text.replace(old, new), encoding="utf-8")
        # VENUE-CHAIN-SUPP-REREAD-TIMEOUT-CLASS-1 r2 (adversary pass 2 A6 siblings): the copied VenueChain.psm1 counts every claim attempt, so "no claim" also sees one taken and
        # released before the end state is read (the supplementary rows' counter, VenueChainSupplementaryTests.CLAIM_ATTEMPT_*)
        vc = d / "VenueChain.psm1"
        vtext = vc.read_text(encoding="utf-8")
        anchor, counter = VenueChainSupplementaryTests.CLAIM_ATTEMPT_ANCHOR, VenueChainSupplementaryTests.CLAIM_ATTEMPT_COUNTER
        self.assertEqual(vtext.count(anchor), 1, "the claim-attempt counter's anchor in VenueChain.psm1 changed")
        vc.write_text(vtext.replace(anchor, anchor + counter), encoding="utf-8")
        return d / RUNNER.name

    def test_r3_a4_the_instrumented_and_mutated_runner_copies_carry_the_runner_relative_plan_inputs(self) -> None:
        """Adversary pass 5 A4 (introduced minor): the instrumented default runner copy (and each mutated copy) had no legs\\ or legsets\\ tree, so a row passing a bare leg
        name or -LegSet would exit 2 on the copy where the real runner plans. Structure: both copies hold the runner's data folders file for file. Behaviour: a bare leg name
        is resolved on the instrumented copy (never 'no leg spec at') and ends as the real runner does on it."""
        assert_plan_inputs_copied(self, self.instrumented_runner())
        assert_plan_inputs_copied(self, self.mutated_runner("\n$suppSpecReadCapSec = 30.0 ", "\n$suppSpecReadCapSec = 30.0 ", count=1))
        bare = sorted(p.name for p in (RUNNER.parent / "legs").glob("*.json"))[0]
        outcomes = []
        for label, real in (("instrumented", False), ("real", True)):
            self.setUp()
            args = self.chain_args(self.case / f"lane-BARE-{label}", [Path(bare)], "-NoSupplementary")
            if real:
                args[args.index(str(self.instrumented_runner()))] = str(RUNNER)
            r = subprocess.run(args, capture_output=True, text=True, timeout=300, env=self.env(), cwd=str(self.case))
            self.assertNotIn("no leg spec at", r.stdout + r.stderr, f"{label}: the bare leg name {bare} did not resolve: {r.stdout}{r.stderr}")
            outcomes.append(r.returncode)
        self.assertEqual(outcomes[0], outcomes[1], f"the instrumented copy ended {outcomes[0]} where the real runner ended {outcomes[1]} on the bare leg name {bare}")

    def test_r4_pass6_a3_the_runner_env_refuses_an_empty_counter_folder_value(self) -> None:
        """Adversary pass 6 A3 (second input, introduced minor), this class's env(): VC_TEST_CLAIM_ATTEMPTS='' turned the counter off, so a "no claim" row read an empty
        list after a real request. env() now refuses it; its default still names this case's counter folder."""
        with self.assertRaises(AssertionError, msg="VenueChainRunnerTests.env took VC_TEST_CLAIM_ATTEMPTS=''"):
            self.env(VC_TEST_CLAIM_ATTEMPTS="")
        self.assertEqual(self.env()["VC_TEST_CLAIM_ATTEMPTS"], str(self.attempts_dir))

    def write_claim(self, pid: int, created_iso: str, expires: datetime, run_dir: str = "C:\\elsewhere\\lane-OTHER") -> str:
        self.claims.mkdir(parents=True, exist_ok=True)
        text = json.dumps({"schema": "mlv-app/venue-claim/v1", "venue": "bachelor", "ownerPid": pid, "ownerCreatedUtc": created_iso, "host": os.environ.get("COMPUTERNAME", ""),
                           "runDir": run_dir, "purpose": "fixture", "claimedUtc": utc_iso(datetime.now(timezone.utc)), "expiresUtc": utc_iso(expires), "nonce": "fixture-nonce"})
        self.claim_path.write_text(text, encoding="utf-8")
        return text

    # ---------------------------------------------------------------- MUTUAL WAIT
    def test_old_mutual_wait_rules_block_each_other_RED_fixture(self) -> None:
        root = self.case / "old"
        for lane in ("lane-A", "lane-B"):
            (root / "fleet-runs" / lane / "tools").mkdir(parents=True)
            (root / "fleet-runs" / lane / "prompt.md").write_text("run the legs on Bachelor", encoding="utf-8")
        a = root / "fleet-runs" / "lane-A" / "tools" / "venue-wait-then-chain.ps1"
        a.write_text(OLD_WAITER_A, encoding="utf-8")
        b = root / "fleet-runs" / "lane-B" / "tools" / "chain-b.ps1"   # a chain*.ps1 under fleet-runs: what waiter A's scan matches
        b.write_text(OLD_WAITER_B, encoding="utf-8")
        base = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File"]
        pa = subprocess.Popen([*base, str(a), "-Root", str(root), "-Self", "lane-A", "-MaxSec", "10"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        pb = subprocess.Popen([*base, str(b), "-Root", str(root), "-Self", "lane-B", "-MaxSec", "10"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        out_a, _ = pa.communicate(timeout=120)
        out_b, _ = pb.communicate(timeout=120)
        # each saw the other as the venue owner, and neither ever ran its leg
        self.assertEqual((pa.returncode, pb.returncode), (9, 9), out_a + "\n----\n" + out_b)
        self.assertIn("OTHER_CHAIN_LIVE", out_a)
        self.assertIn("LANES blocking=1", out_b)
        self.assertNotIn("LEG_RAN", out_a + out_b)

    def test_two_concurrent_chains_never_deadlock_and_the_second_runs_after_the_first_releases(self) -> None:
        rd_a, rd_b = self.case / "lane-A", self.case / "lane-B"
        env = self.env(FAKE_QUIET_SLEEP_PRE="1", FAKE_LEG_SLEEP="5")
        pa = subprocess.Popen(self.chain_args(rd_a, [self.specs[0]]), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
        pb = subprocess.Popen(self.chain_args(rd_b, [self.specs[1]]), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
        out_a, _ = pa.communicate(timeout=240)
        out_b, _ = pb.communicate(timeout=240)
        self.assertEqual((pa.returncode, pb.returncode), (0, 0), out_a + "\n----\n" + out_b)
        for out in (out_a, out_b):
            r = chain_result(out)
            self.assertEqual([l["status"] for l in r["legs"]], ["RAN"])
        calls = self.leg_calls()
        spans = {}
        for line in calls:
            kind, ticks, leaf, _pid = line.split()
            spans.setdefault(leaf, {})[kind] = int(ticks)
        self.assertEqual(set(spans), {"fx-a.json", "fx-b.json"}, calls)
        first, second = sorted(spans.values(), key=lambda s: s["START"])
        self.assertGreaterEqual(second["START"], first["END"], "the two legs overlapped: the claim did not serialise them")
        logs = self.chain_log(rd_a) + self.chain_log(rd_b)
        self.assertTrue(any(" CLAIM_HELD " in l and "(no claim held)" in l for l in logs), "the later chain never waited on the earlier one's claim")
        self.assertFalse(self.claim_path.exists(), "a claim was left behind")

    def test_a_waiting_chain_holds_no_claim_and_reprobes_once_under_it(self) -> None:
        rd = self.case / "lane-W"
        r = self.run_chain(rd, [self.specs[0], self.specs[1]], env=self.env(FAKE_QUIET_SLEEP_PRE="0.5"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        calls = self.quiet_calls()
        self.assertEqual(len(calls), 4, calls)   # per leg: one pre-claim wait, one re-probe
        pre = [c for c in calls if "maxWait=600" in c]
        under = [c for c in calls if "maxWait=0" in c]
        self.assertEqual(len(pre), 2); self.assertEqual(len(under), 2)
        self.assertTrue(all("ownClaimHeld=False" in c for c in pre), pre)
        self.assertTrue(all("ownClaimHeld=True" in c for c in under), under)
        log = self.chain_log(rd)
        order = [l.split(" ", 2)[1] for l in log if not l.startswith("CHAIN_RESULT=")]
        first_leg = order[order.index("QUIET"):order.index("CLAIM_RELEASED") + 1]
        self.assertEqual(first_leg, ["QUIET", "TICKET_TAKEN", "CLAIM_TAKEN", "QUIET", "TICKET_ENDED", "LEG", "LEG", "CLAIM_RELEASED"], order)   # VENUE-CLAIM-FIFO-1: the ticket brackets the claim

    def test_mutation_claim_taken_before_the_quiet_wait_is_caught(self) -> None:
        mut = self.mutated_runner("        # (b) the quiet wait, WITHOUT the claim\n",
                                  "        $hold = Request-VenueClaim -Venue $Venue -RunDir $RunDir -Purpose 'mutant' -ClaimDir $ClaimDir\n", count=1)
        rd = self.case / "lane-M"
        self.run_chain(rd, [self.specs[0]], runner=mut, deadline_sec=8)
        pre = [c for c in self.quiet_calls() if "maxWait=600" in c]
        self.assertTrue(pre and all("ownClaimHeld=True" in c for c in pre), pre)

    # ---------------------------------------------------------------- VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (EFVLS r3 A1/A6/A8/A9, r1 A2)
    def assert_refused_before_any_venue_work(self, r: subprocess.CompletedProcess, rd: Path, code: str, spec: Path) -> None:
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn(code, r.stderr, r.stdout + r.stderr)
        self.assertIn(spec.name, r.stderr)
        self.assertEqual(self.quiet_calls(), [], "no quiet probe may run before the leg's own spec check")
        self.assertEqual(self.leg_calls(), [], "no leg may start (not even the good first one)")
        self.assertFalse(self.claim_path.exists(), "no claim may be taken")
        self.assertEqual(self.claim_attempts(), [], "no claim may even be attempted (r2 A6: one taken and released leaves no file)")
        self.assertFalse((rd / "chain.log").exists() and "CHAIN_START" in (rd / "chain.log").read_text(encoding="utf-8"), "refused before CHAIN_START")

    def test_efvls_r3_a8_r1_a2_a_spec_the_leg_refuses_is_refused_before_any_probe_or_claim(self) -> None:
        """EFVLS r3 A8 / r1 A2: the chain probed, claimed and re-probed, and only then did Invoke-VenueLeg throw DVE_LEG_SPEC_INVALID on a spec it refuses (a schema it does not
        know, a backend the spec does not list, a visualCapture opt-out without its reason). The leg's own predicate (the shared Get-VenueLegSpecRefusal, the one the lease batch's
        preflight calls) now runs on every plan spec before CHAIN_START: exit 2, the typed code, no probe, no leg, no claim."""
        cases = {
            "schema-v0": ({**VALID_SPEC, "schema": "mlv-app/dual-venue-leg/v0"}, (), "LEG_SPEC_INVALID"),
            "backend-not-listed": ({**VALID_SPEC, "backends": ["cpu"]}, ("-Backend", "cuda"), "BAD_BACKEND"),
            "opt-out-without-reason": ({**VALID_SPEC, "visualCapture": False}, (), "LEG_SPEC_INVALID"),
            "no-card": ({k: v for k, v in VALID_SPEC.items() if k != "card"}, (), "LEG_SPEC_INVALID"),
        }
        for label, (spec, extra, code) in cases.items():
            with self.subTest(label):
                bad = self.case / f"bad-{label}.json"
                bad.write_text(json.dumps({**spec, "legId": f"bad-{label}"}), encoding="utf-8")
                rd = self.case / f"lane-A8-{label}"
                r = self.run_chain(rd, [self.specs[0], bad], *extra)
                self.assert_refused_before_any_venue_work(r, rd, code, bad)

    def test_efvls_r3_a1_a_stalled_spec_read_ends_at_the_deadline_with_exit_3(self) -> None:
        """EFVLS r3 A1: the -LegSpec read was a synchronous ReadAllBytes with no bound, so a share that stopped answering held the chain past -DeadlineUtc. The read is now the
        shared bounded read: with the deadline 6 s out and a read that would take 60 s, the chain ends well inside the read's stall, through the existing deadline guard
        (exit 3, CHAIN_RESULT NOT_RUN DEADLINE), with no probe and no claim."""
        rd = self.case / "lane-A1-stall"
        t0 = time.monotonic()
        r = self.run_chain(rd, [self.specs[0]], "-TestSpecReadDelaySec", "60", deadline_sec=6)
        took = time.monotonic() - t0
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertLess(took, 40.0, f"the stalled read held the chain {took:.1f} s")
        res = chain_result(r.stdout)
        self.assertEqual([(l["status"], l["verdict"]) for l in res["legs"]], [("NOT_RUN", "DEADLINE")])
        self.assertEqual(self.quiet_calls(), [])
        self.assertFalse(self.claim_path.exists())
        self.assertEqual(self.claim_attempts(), [], "no claim may even be attempted (r2 pass 3 A2)")

    def test_efvls_r3_a1_a_stalled_spec_read_with_room_left_is_typed_spec_read_timeout(self) -> None:
        """EFVLS r3 A1 (the read's own cap): a read that does not answer within its cap while the deadline is still far is the typed SPEC_READ_TIMEOUT (exit 2) before any probe
        or claim. The 120 s cap is cut to 2 s in a copy of the runner so the row does not wait two minutes."""
        mut = self.mutated_runner("$specReadCapSec = 120.0\n", "$specReadCapSec = 2.0\n", count=1)
        rd = self.case / "lane-A1-cap"
        t0 = time.monotonic()
        r = self.run_chain(rd, [self.specs[0]], "-TestSpecReadDelaySec", "60", runner=mut, deadline_sec=300)
        self.assertLess(time.monotonic() - t0, 40.0)
        self.assert_refused_before_any_venue_work(r, rd, "SPEC_READ_TIMEOUT", self.specs[0])

    # VENUE-CHAIN-SUPP-REREAD-TIMEOUT-CLASS-1 adversary A1 (sibling sweep of the supplementary re-read): a wall clock that crosses -DeadlineUtc during a bounded read ends the native
    # wait early (-NotAfterUtc); if it steps back before the room check, "full cap and room left" read the cut as the typed SPEC_READ_TIMEOUT. Whether the read waited its whole bound
    # is now measured on a monotonic clock, so such a cut is the deadline's (exit 3, NOT_RUN DEADLINE), never a usage refusal.
    PLAN_READ_LINE = ("    $planRead = Read-VenueLegSpecBytesWithin -Path $Path -BoundSec $bound -DelayMs ([int][Math]::Round($TestSpecReadDelaySec * 1000.0)) "
                      "-NotAfterUtc $deadline\n")

    def assert_deadline_fall_through(self, r: subprocess.CompletedProcess) -> None:
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertNotIn("SPEC_READ_TIMEOUT", r.stdout + r.stderr)
        self.assertEqual([(l["status"], l["verdict"]) for l in chain_result(r.stdout)["legs"]], [("NOT_RUN", "DEADLINE")])
        self.assertEqual(self.quiet_calls(), [])
        self.assertFalse(self.claim_path.exists())
        self.assertEqual(self.claim_attempts(), [], "no claim may even be attempted (r2 A6: one taken and released leaves no file)")

    def test_reread_class_r2_a6_the_claim_attempt_counter_is_wired_and_sees_a_silent_claim(self) -> None:
        """Adversary pass 2 A6 siblings (control for the rows above): a mutated runner's claim-attempt counter records the Bachelor leg's own claim on a normal run, and a
        ticketless claim taken and released at once inside the plan read's TIMEOUT branch, which leaves no claim file, is still seen."""
        rd = self.case / "lane-A6-control"
        r = self.run_chain(rd, [self.specs[0]])   # r2 pass 3 A2: the DEFAULT runner path is counted too (run_chain's instrumented copy), not only mutated rows
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.claim_attempts(), ["bachelor"], "the counter did not see exactly the leg's own claim on the default runner path")
        for f in self.attempts_dir.iterdir():
            f.unlink()
        branch = "    if ($planRead.state -ceq 'TIMEOUT') {\n"
        silent = (branch + "        $q6 = Request-VenueClaim -Venue 'bachelor' -RunDir $RunDir -TtlSec 60 -ClaimDir $ClaimDir; "
                  "if ($q6.granted) { $null = Release-VenueClaim -Venue 'bachelor' -Nonce $q6.claim.nonce -ClaimDir $ClaimDir }\n")
        rd = self.case / "lane-A6-silent"
        mut = self.mutated_runner(self.PLAN_READ_LINE, "    $dvSaved = $deadline; $deadline = [DateTime]::UtcNow.AddSeconds(1.0)\n" + self.PLAN_READ_LINE
                                  + "    $deadline = $dvSaved\n", count=1)
        text = mut.read_text(encoding="utf-8")
        self.assertEqual(text.count(branch), 1, "the plan read's TIMEOUT branch anchor changed")
        mut.write_text(text.replace(branch, silent), encoding="utf-8")
        r = self.run_chain(rd, [self.specs[0]], "-TestSpecReadDelaySec", "60", runner=mut, deadline_sec=300)
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertFalse(self.claim_path.exists(), "the silent claim was released: the end state cannot see it")
        self.assertIn("bachelor", self.claim_attempts(), "the counter missed a claim taken and released inside the TIMEOUT branch")

    def test_reread_class_a1_a_plan_read_cut_by_a_clock_that_stepped_back_is_the_deadlines(self) -> None:
        """Read-PlanSpec: the function-local deadline is 1 s out for the read (the wall clock jumped toward -DeadlineUtc) and back to ~300 s before the room check."""
        mut = self.mutated_runner(self.PLAN_READ_LINE, "    $dvSaved = $deadline; $deadline = [DateTime]::UtcNow.AddSeconds(1.0)\n" + self.PLAN_READ_LINE
                                  + "    $deadline = $dvSaved\n", count=1)
        rd = self.case / "lane-A1-plan-rollback"
        r = self.run_chain(rd, [self.specs[0]], "-TestSpecReadDelaySec", "60", runner=mut, deadline_sec=300)
        self.assert_deadline_fall_through(r)

    def test_reread_class_a1_a_census_timeout_before_its_bound_is_the_deadlines(self) -> None:
        """The identity census: a TIMEOUT answered long before its 30 s bound elapsed (the absolute end cut the pass, the clock then stepped back) is the deadline's."""
        old = "    $og = Get-VenueChainOutputRefusal "
        mut = self.mutated_runner(old, "    $og = [pscustomobject]@{ state = 'TIMEOUT'; reason = 'fixture: the absolute end cut the pass' }; $ogReal = Get-VenueChainOutputRefusal ", count=1)
        rd = self.case / "lane-A1-census-rollback"
        r = self.run_chain(rd, [self.specs[0]], "-NoSupplementary", runner=mut, deadline_sec=300)
        self.assert_deadline_fall_through(r)

    def test_r8_b2_a_plan_that_hit_its_deadline_never_reads_a_gate_log(self) -> None:
        """sol B2 on 564721d9: with -PreferQuietWindows the runner read the gate logs, with no bound, also when the plan had already recorded its deadline (a read or census cut
        by the wall end, the clock then stepped back), so a gate log on a stalled share held the chain past -DeadlineUtc. Such a plan now ends with exit 3 and never opens
        one. Both routes that set $planDeadlineHit are driven. Seam: the copied VenueChain.psm1 leaves a marker and stalls 3 s where it opens a gate log.
        Control: the same copy with no deadline hit does open it, so the marker is wired.
        Adversary A3 on 4d965a0a: the plan and the census finish in time and the deadline passes just before the gate-log read, so $planDeadlineHit is still false; the log then
        holds a record whose stamp is no date (February 30), which threw before CHAIN_RESULT. Adversary A4 on 6c0b222f: the deadline passes while the first log is read. The second
        one is not opened, and a first log that then throws on such a record is the deadline's exit 3 too."""
        same = "\n$suppSpecReadCapSec = 30.0 "
        census = "    $og = Get-VenueChainOutputRefusal "
        at_the_read = "\n$rateTable = $null\n"
        routes = {
            "control": (same, same, (), False),
            "deadline-passed-after-a-good-census": (at_the_read, at_the_read + "$deadline = [DateTime]::UtcNow.AddMilliseconds(-1)\n", (), True),
            "deadline-passes-inside-the-first-log": (at_the_read, at_the_read + "$deadline = [DateTime]::UtcNow.AddSeconds(5)\n", (), True),
            "deadline-passes-inside-a-first-log-that-throws": (at_the_read, at_the_read + "$deadline = [DateTime]::UtcNow.AddSeconds(5)\n", (), True),
            "census": (census, "    $og = [pscustomobject]@{ state = 'TIMEOUT'; reason = 'fixture: the absolute end cut the pass' }; $ogReal = Get-VenueChainOutputRefusal ", (), True),
            "plan-read": (self.PLAN_READ_LINE, "    $dvSaved = $deadline; $deadline = [DateTime]::UtcNow.AddSeconds(1.0)\n" + self.PLAN_READ_LINE + "    $deadline = $dvSaved\n",
                          ("-TestSpecReadDelaySec", "60"), True),
        }
        opens = "        $lines = try { [IO.File]::ReadAllLines($p) } catch { $null = & $ended; throw }\n"
        for route, (old, new, extra, cut) in routes.items():
            with self.subTest(route):
                self.setUp()
                log, marker = self.case / "stalled-gate.log", self.case / "gate-log-opened.marker"
                probe = "PROBE venue-quiet-probe-{} bachelor samples=45/45/45 mean=45.0% state=BUSY x\n"
                good, bad = probe.format("20261008T091512345Z"), probe.format("20260230T100000000Z")
                log.write_text(good if route == "control" else good + bad, encoding="utf-8")
                logs, stall, two = str(log), 3, route.startswith("deadline-passes-inside-")
                if two:   # the first log is opened with 5 s left and stalls 8 s; the marker below is the second one's
                    first = self.case / "first-gate.log"
                    first.write_text(good + bad if route.endswith("-throws") else good, encoding="utf-8")
                    logs, stall = f"{first},{log}", 8
                mut = self.mutated_runner(old, new, count=1)
                vc = mut.parent / "VenueChain.psm1"
                vtext = vc.read_text(encoding="utf-8")
                self.assertEqual(vtext.count(opens), 1, "the gate-log read's anchor in VenueChain.psm1 changed")
                vc.write_text(vtext.replace(opens, f"        if ($p -ceq '{log}') {{ [IO.File]::WriteAllText('{marker}', $p) }} else {{ [IO.File]::WriteAllText('{marker}.first', $p) }}; "
                                                             f"Start-Sleep -Seconds {stall}\n" + opens), encoding="utf-8")
                r = self.run_chain(self.case / f"lane-r8-B2-{route}", [self.specs[0]], "-NoSupplementary", "-PreferQuietWindows", "-GateLogPath", logs, *extra, runner=mut, deadline_sec=300)
                if not cut:
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    self.assertTrue(marker.exists(), "the control never opened the gate log: the marker is not wired")
                    continue
                self.assertFalse(marker.exists(), "a plan that had hit its deadline opened a gate log")
                self.assertEqual((self.case / "gate-log-opened.marker.first").exists(), two, "the first log's seam is not wired")
                self.assert_deadline_fall_through(r)
                self.assertNotIn("QUIET_RATE_TABLE", r.stdout)

    def test_r9_a5_a_deadline_seen_between_the_gate_logs_ends_the_chain_with_exit_3(self) -> None:
        """Adversary A5 on 41fa4fbd, through the whole chain: the clock the gate-log reader sees is an hour ahead once the first log has been read, and back when the reader is left (the
        runner's own looks have 300 s of room). Two good logs, and a first log that throws on a record whose stamp is no date: exit 3, NOT_RUN DEADLINE, no table, no probe, no
        claim. Control: the same copy with the clock never ahead reads both logs and runs. RED on 41fa4fbd: a partial table and a leg that runs; the reader's error thrown."""
        probe = "PROBE venue-quiet-probe-{} bachelor samples=45/45/45 mean=45.0% state=BUSY x\n"
        for route, first, ahead in (("control", probe.format("20261008T091512345Z"), 0), ("ordinary", probe.format("20261008T091512345Z"), 1), ("error", probe.format("20260230T100000000Z"), 1)):
            with self.subTest(route):
                self.setUp()
                logs = [self.case / "first-gate.log", self.case / "second-gate.log"]
                logs[0].write_text(first, encoding="utf-8")
                logs[1].write_text(probe.format("20261009T101512345Z"), encoding="utf-8")
                mut = self.instrumented_copy()
                vc = mut.parent / "VenueChain.psm1"
                text = vc.read_text(encoding="utf-8")
                a, b = text.index("function ConvertFrom-VenueGateLog {"), text.index("function Get-VenueQuietRateTable {")
                fn = text[a:b]
                read = "[IO.File]::ReadAllLines($p)"
                self.assertEqual(fn.count(read), 1, "the gate-log read's anchor in VenueChain.psm1 changed")
                self.assertIn("[DateTime]::UtcNow", fn)
                fn = fn.replace("[DateTime]::UtcNow", f"[DateTime]::UtcNow.AddHours({ahead} * [int]($global:vcOpens -gt 0))").replace(read, "$($global:vcOpens++; [IO.File]::ReadAllLines($p))")
                vc.write_text(text[:a] + fn + text[b:], encoding="utf-8")
                r = self.run_chain(self.case / f"lane-r9-A5-{route}", [self.specs[0]], "-NoSupplementary", "-PreferQuietWindows", "-GateLogPath", ",".join(map(str, logs)), runner=mut, deadline_sec=300)
                log = "\n".join(self.chain_log(self.case / f"lane-r9-A5-{route}"))
                if route == "control":
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    self.assertIn("QUIET_RATE_TABLE logs=2 hours=2", log)
                    continue
                self.assert_deadline_fall_through(r)
                self.assertNotIn("QUIET_RATE_TABLE", log)

    def test_r9_the_gate_log_reader_takes_no_flag_and_an_end_of_any_kind(self) -> None:
        """Adversary A1 and A2 on a73aa2a5. A1: PowerShell binds no $null to a [ref] parameter, a default included, so the exported reader refused every call without -DeadlineSeen. A2: the end was
        compared by its raw ticks, so a Local time was off by the host's UTC offset. Every kind now names the same instant (one with no kind is UTC, as ConvertTo-VenueUtc reads it):
        2 h ahead every record is read, 1 min ago none is and the flag says so. (A2 is RED only on a host whose zone is not UTC.)"""
        log = self.case / "kinds-gate.log"
        log.write_text("PROBE venue-quiet-probe-20261008T091512345Z bachelor samples=45/45/45 mean=45.0% state=BUSY x\n", encoding="utf-8")
        got = pwsh_text(f"$ErrorActionPreference = 'Stop'; Import-Module '{MODULE}' -DisableNameChecking; $a = @{{ Venue = 'bachelor'; Path = '{log}' }}; $o = @(); "
                        "$n = (ConvertFrom-VenueGateLog @a).Count; $o += \"no-end $n\"; $n = (ConvertFrom-VenueGateLog @a -NotAfterUtc ([DateTime]::UtcNow.AddHours(2))).Count; $o += \"no-flag $n\"; "
                        "foreach ($min in 120, -1) { $u = [DateTime]::UtcNow.AddMinutes($min); foreach ($e in $u, $u.ToLocalTime(), [DateTime]::SpecifyKind($u, 'Unspecified')) { "
                        "$f = $false; $n = (ConvertFrom-VenueGateLog @a -NotAfterUtc $e -DeadlineSeen ([ref]$f)).Count; $o += \"$min $($e.Kind) $n $f\" } }; $o -join '; '")
        self.assertEqual(got, "no-end 1; no-flag 1; 120 Utc 1 False; 120 Local 1 False; 120 Unspecified 1 False; -1 Utc 0 True; -1 Local 0 True; -1 Unspecified 0 True")

    def instrumented_copy(self) -> Path:
        """A runner copy of this case's own (unmutated, its claim attempts counted), for a row that edits a module beside it."""
        return self.mutated_runner("\n$suppSpecReadCapSec = 30.0 ", "\n$suppSpecReadCapSec = 30.0 ", count=1)

    def test_efvls_r3_a6_a_chain_output_that_is_the_spec_is_refused_before_chain_start(self) -> None:
        """EFVLS r3 A6: the chain appended CHAIN_START to a -ChainLog that is the spec (or a hard link of it), and redirected a probe's output over a spec placed at a probe
        output name in -RunDir, so the judged bytes changed under the leg. The shared file-identity guard refuses each before CHAIN_START; the spec bytes are untouched."""
        good = self.case / "leg.json"
        good.write_text(json.dumps({**VALID_SPEC, "legId": "fx-leg"}), encoding="utf-8")
        link = self.case / "also.log"
        os.link(good, link)
        run_spec_dir = self.case / "lane-A6-runname"
        run_spec_dir.mkdir()
        in_run = run_spec_dir / "quiet-01-fx-leg-spec-pre-claim.out.txt"
        in_run.write_text(good.read_text(encoding="utf-8"), encoding="utf-8")
        cases = {
            "chainlog-is-the-spec": (good, self.case / "lane-A6-self", ("-ChainLog", str(good))),
            "chainlog-is-a-hard-link-of-the-spec": (good, self.case / "lane-A6-link", ("-ChainLog", str(link))),
            "spec-at-a-probe-output-name": (in_run, run_spec_dir, ()),
        }
        for label, (spec, rd, extra) in cases.items():
            with self.subTest(label):
                before = spec.read_bytes()
                r = self.run_chain(rd, [spec], *extra)
                self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_IS_CHAIN_OUTPUT", spec)
                self.assertEqual(spec.read_bytes(), before, "a chain output wrote into the judged spec")

    def test_r1_adv_a2_an_expired_deadline_never_writes_into_a_chainlog_that_is_the_spec(self) -> None:
        """r1 adversary A2 (55fd8022): a deadline that left no room skipped the identity guard, and CHAIN_START, the deadline line and CHAIN_RESULT were appended to a -ChainLog that IS
        the spec (or a hard link of it). -ChainLog is now written only once the guard cleared it: the spec is untouched, exit 3, CHAIN_RESULT on stdout."""
        spec = self.case / "spec.json"
        spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-a2"}), encoding="utf-8")
        link = self.case / "spec-link.log"
        os.link(spec, link)
        for label, log in (("same-path", spec), ("hard-link", link)):
            with self.subTest(label):
                before = spec.read_bytes()
                rd = self.case / f"lane-A2-{label}"
                r = self.run_chain(rd, [spec], "-ChainLog", str(log), "-NoSupplementary", deadline_sec=-60)
                self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
                self.assertEqual([(l["status"], l["verdict"]) for l in chain_result(r.stdout)["legs"]], [("NOT_RUN", "DEADLINE")])
                self.assertEqual(spec.read_bytes(), before, "the chain wrote into the judged spec through -ChainLog")
                self.assertEqual(self.claim_attempts(), [], "no claim may even be requested (r2 pass 4 A2)")

    def test_r1_adv_a3_a_probe_output_name_that_is_a_symlink_to_the_spec_is_refused(self) -> None:
        """r1 adversary A3: a file symlink at a probe output name in -RunDir pointing at the spec (one link name, its final path outside -RunDir) passed the guard and the probe's
        redirect overwrote the spec. Every existing runner-owned output is now compared by identity."""
        spec = self.case / "spec.json"
        spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx"}), encoding="utf-8")
        rd = self.case / "lane-A3"
        rd.mkdir()
        try:
            os.symlink(spec, rd / "quiet-01-fx-spec-pre-claim.out.txt")
        except OSError as e:
            self.skipTest(f"this host cannot make a file symlink: {e}")
        before = spec.read_bytes()
        r = self.run_chain(rd, [spec])
        self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_IS_CHAIN_OUTPUT", spec)
        self.assertEqual(spec.read_bytes(), before)

    def test_r1_adv_a4_a_case_twin_named_as_chainlog_is_still_guarded(self) -> None:
        """r1 adversary A4: A.json and a.json, two files of a case-sensitive folder, with -ChainLog a.json: the case-insensitive de-dup skipped a.json and CHAIN_START was written into it."""
        d = self.case / "case"
        d.mkdir()
        fs = subprocess.run(["fsutil", "file", "setCaseSensitiveInfo", str(d), "enable"], capture_output=True, text=True)
        (d / "x.txt").write_text("1", encoding="utf-8")
        if fs.returncode != 0 or (d / "X.txt").exists():
            self.skipTest(f"this host cannot make a case-sensitive directory: {(fs.stdout + fs.stderr).strip()}")
        (d / "x.txt").unlink()
        upper, lower = d / "A.json", d / "a.json"
        upper.write_text(json.dumps({**VALID_SPEC, "legId": "fx-upper"}), encoding="utf-8")
        lower.write_text(json.dumps({**VALID_SPEC, "legId": "fx-lower"}), encoding="utf-8")
        before = lower.read_bytes()
        rd = self.case / "lane-A4"
        r = self.run_chain(rd, [upper, lower], "-ChainLog", str(lower))
        self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_IS_CHAIN_OUTPUT", lower)
        self.assertEqual(lower.read_bytes(), before)

    def test_r1_adv_a5_a_spec_at_the_claim_path_is_refused_and_never_deleted(self) -> None:
        """r1 adversary A5: a spec at <ClaimDir>\\bachelor.claim.json is not a claim the module can parse, so the claim request deleted it as stale. The claim files are outputs too."""
        self.claims.mkdir(parents=True, exist_ok=True)
        self.claim_path.write_text(json.dumps({**VALID_SPEC, "legId": "fx-claim"}), encoding="utf-8")
        before = self.claim_path.read_bytes()
        rd = self.case / "lane-A5"
        r = self.run_chain(rd, [self.claim_path], "-NoTicket", "-NoSupplementary")
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr)
        self.assertEqual(self.quiet_calls(), [])
        self.assertTrue(self.claim_path.exists(), "the judged spec was deleted as a stale claim")
        self.assertEqual(self.claim_attempts(), [], "no claim may even be requested (r2 pass 4 A2)")
        self.assertEqual(self.claim_path.read_bytes(), before)

    def test_r1_adv3_a5_a_ticketless_chain_never_judges_the_ticket_folder(self) -> None:
        """r1 adversary pass 3 A5 (8fbc12ff): with -NoTicket the chain never touches <ClaimDir>\\bachelor.tickets (as on base), yet the identity census scanned it and a dangling link
        there refused the run. The ticket folders are outputs only in ticket mode."""
        tickets = self.claims / "bachelor.tickets"
        tickets.mkdir(parents=True, exist_ok=True)
        try:
            os.symlink(self.case / "gone.json", tickets / "stale.json")
        except OSError as e:
            self.skipTest(f"this host cannot make a file symlink: {e}")
        rd = self.case / "lane-A5-3"
        r = self.run_chain(rd, [self.specs[0]], "-NoTicket", "-NoSupplementary")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([l["status"] for l in chain_result(r.stdout)["legs"]], ["RAN"])

    def test_r1_adv_a15_a_provider_qualified_chainlog_that_is_another_file_is_accepted(self) -> None:
        """r1 adversary A15: -ChainLog 'FileSystem::<path>' (which the log writer accepts) failed the guard's .NET path read and a distinct log was refused as the spec."""
        log = self.case / "chain-other.log"
        log.write_text("", encoding="utf-8")
        rd = self.case / "lane-A15"
        r = self.run_chain(rd, [self.specs[0]], "-ChainLog", f"FileSystem::{log}", "-NoSupplementary")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("CHAIN_START", log.read_text(encoding="utf-8"))

    # ---------------------------------------------------------------- VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 r2 (adversary-277301d7.json A1-A5, A7, A11; r1 pass 3 A8, A9)
    def preflight(self, body: str) -> object:
        """Runs `body` with VenueLegSpecPreflight.psm1 imported and returns the JSON it prints last."""
        mod = DV / "VenueLegSpecPreflight.psm1"
        script = f"$ErrorActionPreference='Stop'; Import-Module '{mod}' -DisableNameChecking; " + body
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return json.loads(r.stdout.strip().splitlines()[-1])

    def spec_refusal(self, spec: dict, backend: str = "cpu", planned: str = "playback") -> dict:
        p = self.case / "judged.json"
        p.write_text(json.dumps(spec), encoding="utf-8")
        return self.preflight(f"$b = [IO.File]::ReadAllBytes('{p}'); Get-VenueLegSpecRefusal -Bytes $b -Path '{p}' -Backend '{backend}' -PlannedLegType '{planned}' | Select-Object code, reason | ConvertTo-Json -Compress")

    def test_r2_adv_a1_a_chainlog_relinked_to_the_spec_after_the_guard_is_never_written(self) -> None:
        """r2 adversary A1 (r1 pass 3 A3, blocker): the guard saw <RunDir>\\chain.log as a plain file, then (before the next append) it became a hard link of the spec, and every
        later append wrote into the judged bytes. Every chain-owned write now opens the file, compares the OPEN handle's identity with the specs' and only then writes."""
        spec = self.case / "spec-a1.json"
        spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-a1"}), encoding="utf-8")
        before = spec.read_bytes()
        rd = self.case / "lane-r2-A1"
        relink = self.case / "relink-quiet.ps1"
        log = rd / "chain.log"
        relink.write_text(
            f"$m = '{self.case / 'relinked.txt'}'\n"
            f"if (-not (Test-Path -LiteralPath $m)) {{ [IO.File]::Delete('{log}'); New-Item -ItemType HardLink -Path '{log}' -Target '{spec}' | Out-Null; [IO.File]::WriteAllText($m, '1') }}\n"
            f"& ([Environment]::ProcessPath) -NoProfile -NonInteractive -File '{self.fake_quiet}' @args\nexit $LASTEXITCODE\n", encoding="utf-8")
        r = self.run_chain(rd, [spec], "-NoSupplementary", quiet=relink)
        self.assertTrue((self.case / "relinked.txt").exists(), "the fixture never relinked chain.log")
        self.assertEqual(spec.read_bytes(), before, "a chain-log append wrote into the judged spec through a link made after the guard\n" + r.stdout + r.stderr)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr)
        self.assertIn("CHAIN_RESULT=", r.stdout)

    # ---------------------------------------------------------------- r6 (Grok G4: base-parity regressions A9, A10)
    def test_r6_g4_a9_an_existing_chainlog_is_appended_in_its_own_encoding(self) -> None:
        """G4 A9 (base parity): the base appended every chain-log line with Add-Content, which reads an existing file's byte-order mark and appends in that encoding. The
        identity-checked writer appended UTF-8 bytes into a UTF-16 -ChainLog, so CHAIN_START and CHAIN_RESULT were unreadable there. It now appends in the file's own encoding;
        a new log stays UTF-8 with no BOM."""
        cases = (("utf-16-le-bom", "utf-16-le", b"\xff\xfe"), ("utf-16-be-bom", "utf-16-be", b"\xfe\xff"), ("utf-8-bom", "utf-8", b"\xef\xbb\xbf"), ("utf-8-no-bom", "utf-8", b""))
        for label, codec, bom in cases:
            with self.subTest(label):
                log = self.case / f"chain-{label}.log"
                log.write_bytes(bom + "PRIOR é line\r\n".encode(codec))
                rd = self.case / f"lane-r6-A9-{label}"
                r = self.run_chain(rd, [self.specs[0]], "-ChainLog", str(log), "-NoSupplementary")
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                raw = log.read_bytes()
                self.assertTrue(raw.startswith(bom), raw[:8])
                text = raw[len(bom):].decode(codec, errors="replace")
                lines = text.splitlines()
                self.assertEqual(lines[0], "PRIOR é line", text[:200])
                self.assertTrue(any(" CHAIN_START " in l or l.endswith(" CHAIN_START") for l in lines), text[:400])
                self.assertEqual([l["status"] for l in chain_result(text)["legs"]], ["RAN"], text[-400:])
        rd = self.case / "lane-r6-A9-new"
        r = self.run_chain(rd, [self.specs[0]], "-NoSupplementary")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertFalse((rd / "chain.log").read_bytes().startswith(b"\xef\xbb\xbf"), "a new chain log gained a BOM")

    def test_r6_g4_a9_write_checked_appends_exactly_as_add_content_differential(self) -> None:
        """G4 A9 differential: for every byte-order mark .NET's reader detects (and none, and an empty file) and generated texts (ASCII, Latin-1, BMP, astral, CR/LF), the
        identity-checked append writes the SAME bytes Add-Content (the base's writer) writes, and the Python codec oracle reads back prior + new text exactly."""
        boms = {"none": ("utf-8", b""), "empty": ("utf-8", b""), "utf-8-bom": ("utf-8", b"\xef\xbb\xbf"), "utf-16-le": ("utf-16-le", b"\xff\xfe"),
                "utf-16-be": ("utf-16-be", b"\xfe\xff"), "utf-32-le": ("utf-32-le", b"\xff\xfe\x00\x00"), "utf-32-be": ("utf-32-be", b"\x00\x00\xfe\xff")}
        alphabet = ["a", "Z", "0", " ", "é", "ü", "€", "中", "\U0001f600", "\r\n", "\n", "="]
        rng = random.Random(6006)
        texts = ["CHAIN_RESULT={\"legs\":[]}\r\n"] + ["".join(rng.choice(alphabet) for _ in range(rng.randint(1, 24))) for _ in range(5)]
        d = self.case / "a9-diff"
        d.mkdir()
        rows = []
        for label, (codec, bom) in boms.items():
            for k, t in enumerate(texts):
                prior = "" if label == "empty" else f"prior-{label} é\r\n"
                seed = bom + prior.encode(codec)
                ours, base = d / f"ours-{label}-{k}.log", d / f"base-{label}-{k}.log"
                ours.write_bytes(seed); base.write_bytes(seed)
                tf = d / f"text-{label}-{k}.txt"
                tf.write_text(t, encoding="utf-8", newline="")
                rows.append((label, codec, bom, prior, t, ours, base, tf))
        body = "; ".join(f"$t = [IO.File]::ReadAllText('{tf}', [Text.UTF8Encoding]::new($false)); "
                         f"$w = Write-VenueChainOutput -Path '{ours}' -Text $t -Append; if ($w.state -cne 'WRITTEN') {{ throw $w.reason }}; "
                         f"Add-Content -LiteralPath '{base}' -Value $t -NoNewline" for (_l, _c, _b, _p, _t, ours, base, tf) in rows)
        self.preflight(body + "; '{}'")
        for label, codec, bom, prior, t, ours, base, _tf in rows:
            with self.subTest(f"{label}:{t!r}"):
                got = ours.read_bytes()
                self.assertEqual(got, base.read_bytes(), "the identity-checked append differs from Add-Content")
                self.assertTrue(got.startswith(bom))
                self.assertEqual(got[len(bom):].decode(codec), prior + t)

    def test_r6_g4_a10_a_probe_transcript_that_cannot_be_opened_stops_before_the_probe_runs(self) -> None:
        """G4 A10 (base parity): the base opened the probe transcript (`*> $out`) before Wait-VenueQuiet started, so a directory at that name stopped the chain before any probe ran.
        The identity-checked write ran only AFTER the child, so the probe ran (and its result was then lost to the throw). The transcript is now opened, through the identity check,
        before the child starts: no probe, no claim, no leg."""
        rd = self.case / "lane-r6-A10"
        (rd / "quiet-01-fx-a-spec-pre-claim.out.txt").mkdir(parents=True)
        r = self.run_chain(rd, [self.specs[0]], "-NoSupplementary")
        self.assertEqual(self.quiet_calls(), [], "the probe ran before its transcript could be opened\n" + r.stdout + r.stderr)
        self.assertEqual(self.leg_calls(), [])
        self.assertFalse(self.claim_path.exists(), "a claim was left behind")
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("quiet-01-fx-a-spec-pre-claim.out.txt", r.stdout + r.stderr)

    def test_r6_pass8_a1_a_reader_holding_the_probe_transcript_never_loses_the_verdict(self) -> None:
        """adversary pass 8 A1 (introduced in r6 cf407b75): the transcript was opened before the probe, CLOSED, and opened again after it, so a reader that opened it with
        FileShare.Read during the probe made the second open fail and threw the observed verdict away. The handle is now held across the probe, as the base's redirect held it."""
        rd = self.case / "lane-r6-p8-A1"
        rd.mkdir()
        out = rd / "quiet-01-fx-a-spec-pre-claim.out.txt"
        marker = self.case / "holder-ready.txt"
        holder = self.case / "holder.ps1"
        holder.write_text(
            "param([string]$P, [string]$M)\n"
            "try { $h = [IO.File]::Open($P, 'Open', 'Read', 'Read'); [IO.File]::WriteAllText($M, 'held'); Start-Sleep -Seconds 8; $h.Dispose() } catch { [IO.File]::WriteAllText($M, 'refused') }\n",
            encoding="utf-8")
        wrap = self.case / "hold-quiet.ps1"
        wrap.write_text(
            f"if (-not (Test-Path -LiteralPath '{marker}')) {{ Start-Process -FilePath ([Environment]::ProcessPath) -WindowStyle Hidden "
            f"-ArgumentList @('-NoProfile', '-NonInteractive', '-File', '\"{holder}\"', '-P', '\"{out}\"', '-M', '\"{marker}\"')\n"
            f"  $t = [DateTime]::UtcNow.AddSeconds(30); while (-not (Test-Path -LiteralPath '{marker}') -and [DateTime]::UtcNow -lt $t) {{ Start-Sleep -Milliseconds 50 }} }}\n"
            f"& ([Environment]::ProcessPath) -NoProfile -NonInteractive -File '{self.fake_quiet}' @args\nexit $LASTEXITCODE\n", encoding="utf-8")
        r = self.run_chain(rd, [self.specs[0]], "-NoSupplementary", quiet=wrap)
        self.assertTrue(marker.exists(), "the holder never ran")
        self.assertEqual(r.returncode, 0, f"holder={marker.read_text(encoding='utf-8')}\n" + r.stdout + r.stderr)
        self.assertEqual([l["status"] for l in chain_result(r.stdout)["legs"]], ["RAN"])
        self.assertIn("QUIET mean=", out.read_text(encoding="utf-8"))

    def test_r6_pass8_a7_every_census_metadata_query_checks_the_bound_itself(self) -> None:
        """adversary pass 8 A7: after a top-level entry's regex match the census called DirPresent (File.GetAttributes) with no bound check, so a worker resumed after its caller
        returned TIMEOUT started one more metadata query. Both census metadata helpers now take the bound and check it FIRST, so no call site can skip it."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        for name in ("DirPresent", "Present"):
            with self.subTest(name):
                m = re.search(r"static bool " + name + r"\(([^)]*)\) \{\s*(?://[^\n]*\n\s*)*([^\n]*)", text)
                self.assertIsNotNone(m, name)
                self.assertIn("Bound cutoff", m.group(1))
                self.assertTrue(m.group(2).strip().startswith("cutoff.Check("), m.group(2))
        self.assertEqual(re.findall(r"\b(?:Dir)?Present\(\w+\)", text), [], "a census metadata query called without its bound")

    def test_r6_pass8_a2_core_partition_combinations_match_the_generator_differential(self) -> None:
        """adversary pass 8 A2 differential: the generator bounds the core-partition members by COMBINATION (Assert-CorePartitionArgs), which the range table cannot hold, so
        partitionLoadThreads 17 with a load mask (or threads without a mask) passed preflight and was refused after admission. Generated generatorArgs (each member absent, null
        or drawn from valid and invalid values) are judged by Get-VenueCorePartitionRefusal and by the generator's OWN functions, lifted from playback-attr-3-cuda-job.ps1 by AST
        and called with the leg's casts (Invoke-VenueLeg.ps1): the refusal text must be identical (empty when both accept). Every shipped leg that sets them is accepted."""
        gen = ROOT / "tools" / "profiling" / "bachelor" / "playback-attr-3-cuda-job.ps1"
        masks = ["0x1", "0x2", "0x3", "0xF0", "0x0", "0x00FFF", "0X10", "zz", "0x123456", "", None]
        threads = [0, 1, 2, 16, 17, -1, None]
        rng = random.Random(8002)
        cases = [{"benchAffinityMask": "0x1", "partitionLoadMask": "0x2", "partitionLoadThreads": 17, "corePartitionTelemetry": True, "corePartitionHelperMask": "0x2"},
                 {"partitionLoadThreads": 1}]
        for _ in range(160):
            c: dict = {}
            for key, pool in (("benchAffinityMask", masks), ("partitionLoadMask", masks), ("partitionLoadThreads", threads),
                              ("corePartitionTelemetry", [True, False, None]), ("corePartitionHelperMask", masks)):
                if rng.random() < 0.7:
                    c[key] = rng.choice(pool)
            cases.append(c)
        for leg in sorted((DV / "legs").glob("*.json")):
            ga = json.loads(leg.read_text(encoding="utf-8-sig")).get("generatorArgs") or {}
            if any(k in ga for k in ("benchAffinityMask", "partitionLoadMask", "partitionLoadThreads", "corePartitionTelemetry", "corePartitionHelperMask")):
                cases.append({**ga, "_shipped": leg.name})
        cf = self.case / "cp-cases.json"
        cf.write_text(json.dumps(cases), encoding="utf-8")
        body = (
            f"$tok = $null; $perr = $null; $ast = [System.Management.Automation.Language.Parser]::ParseFile('{gen}', [ref]$tok, [ref]$perr); "
            "foreach ($n in 'ConvertFrom-CorePartitionMask', 'Assert-CorePartitionArgs') { "
            "$f = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -eq $n }, $true); "
            "if (-not $f) { throw \"$n not in the generator\" }; . ([scriptblock]::Create($f.Extent.Text)) }; "
            f"$cases = [IO.File]::ReadAllText('{cf}') | ConvertFrom-Json -NoEnumerate; "
            "$rows = foreach ($c in $cases) { "
            "$has = { param($k) $null -ne $c.PSObject.Properties[$k] }; "
            "$b = $(if (& $has 'benchAffinityMask') { [string]$c.benchAffinityMask } else { '' }); $l = $(if (& $has 'partitionLoadMask') { [string]$c.partitionLoadMask } else { '' }); "
            "$t = $(if (& $has 'partitionLoadThreads') { [int]$c.partitionLoadThreads } else { 0 }); $tel = ((& $has 'corePartitionTelemetry') -and [bool]$c.corePartitionTelemetry); "
            "$h = $(if (& $has 'corePartitionHelperMask') { [string]$c.corePartitionHelperMask } else { '' }); "
            "$theirs = try { $null = Assert-CorePartitionArgs $b $l $t $tel $h; '' } catch { [string]$_.Exception.Message }; "
            "$mine = Get-VenueCorePartitionRefusal -GeneratorArgs $c; "
            "[pscustomobject]@{ mine = [string]$mine; theirs = [string]$theirs; shipped = $(if (& $has '_shipped') { [string]$c._shipped } else { '' }) } }; "
            "ConvertTo-Json -Compress -Depth 4 -InputObject @($rows)")
        rows = self.preflight(body)
        self.assertEqual(len(rows), len(cases))
        self.assertTrue(rows[0]["theirs"].startswith("CORE_PARTITION_LOAD_THREADS"), rows[0])
        self.assertTrue(rows[1]["theirs"].startswith("CORE_PARTITION_LOAD_THREADS"), rows[1])
        self.assertGreater(sum(1 for r in rows if r["theirs"] == ""), 0, "no generated case was accepted: the differential is one-sided")
        for i, r in enumerate(rows):
            with self.subTest(i=i, case=cases[i]):
                self.assertEqual(r["mine"], r["theirs"])
                if r["shipped"]:
                    self.assertEqual(r["theirs"], "", f"a shipped leg the generator refuses: {r['shipped']}")
        spec = self.case / "spec-p8a2.json"
        spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-p8a2", "generatorArgs": cases[0]}), encoding="utf-8")
        rd = self.case / "lane-r6-p8-A2"
        r = self.run_chain(rd, [spec], "-NoSupplementary")
        self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_INVALID", spec)
        self.assertIn("CORE_PARTITION_LOAD_THREADS", r.stderr)

    def test_r6_pass8_a6_a_deadline_cut_planning_read_stops_every_later_read(self) -> None:
        """adversary pass 8 A6: after the deadline cut the first planning read short, a wall clock stepped back gave the second spec a fresh allowance, and its schema refusal
        (exit 2) pre-empted the recorded deadline (exit 3). The step is simulated in a runner copy by moving -DeadlineUtc 60 s later right after the first read is cut. The deadline
        is now sticky: no later entry is read or judged, and the plan ends exit 3 with every leg NOT_RUN DEADLINE."""
        mut = self.mutated_runner("        if (-not $specJudged) { $planDeadlineHit = $true }\n",
                                  "        if (-not $specJudged) { $planDeadlineHit = $true; $deadline = $deadline.AddSeconds(60) }\n", count=1)
        bad = self.case / "bad-v0.json"
        bad.write_text(json.dumps({**VALID_SPEC, "schema": "mlv-app/dual-venue-leg/v0", "legId": "bad-v0"}), encoding="utf-8")
        rd = self.case / "lane-r6-p8-A6"
        r = self.run_chain(rd, [self.specs[0], bad], "-TestSpecReadDelaySec", "20", runner=mut, deadline_sec=8)
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertNotIn("LEG_SPEC_INVALID", r.stderr)
        self.assertEqual({(l["status"], l["verdict"]) for l in chain_result(r.stdout)["legs"]}, {("NOT_RUN", "DEADLINE")})
        self.assertEqual(self.quiet_calls(), [])
        self.assertEqual(self.claim_attempts(), [], "no claim may even be requested (r2 pass 4 A2)")

    def test_r6_pass8_a4_a_sheet_of_a_longer_leg_id_is_not_this_plans_output(self) -> None:
        """adversary pass 8 A4: the sheet pattern `<legId>-.+` matched sheet-<legId>-teampart-t20-bachelor-cpu-cinematic.png (a LONGER leg id), so a plan of the shorter leg was
        refused for a name its leg never writes. The leaf now follows the leg's exact layout (the venue right after the id); the leg's own names are still refused."""
        cases = {   # (the refused rows first: they assert that no probe ran in this case yet)
            # (r8, pass 12 A1: the leg's backend here is cuda, VALID_SPEC's first listed one, since no -Backend is passed; a cpu name is no output of this run)
            "own-sheet": ("sheet-fx-p8a4-bachelor-cuda-cinematic.png", True),
            "own-strip": ("strip-fx-p8a4-bachelor-cuda-a669e33e-20261204121530.png", True),
            "own-pre-strip": ("strip-fx-p8a4-pre-2-bachelor-cuda-a669e33e-20261204121530.png", True),
            "longer-id-sheet": ("sheet-fx-p8a4-teampart-t20-bachelor-cuda-cinematic.png", False),
            "longer-id-strip": ("strip-fx-p8a4-teampart-t20-bachelor-cuda-a669e33e-20261204121530.png", False),
        }
        for label, (leaf, refused) in cases.items():
            with self.subTest(label):
                spec = self.case / f"spec-p8a4-{label}.json"
                spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-p8a4"}), encoding="utf-8")
                sheets = self.case / f"sheets-p8a4-{label}"
                sheets.mkdir()
                os.link(spec, sheets / leaf)
                rd = self.case / f"lane-p8a4-{label}"
                r = self.run_chain(rd, [spec], "-NoSupplementary", "-SheetCopyDir", str(sheets))
                if refused:
                    self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_IS_CHAIN_OUTPUT", spec)
                else:
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    self.assertNotIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr)

    # ---------------------------------------------------------------- r7 (adversary pass on c329548b: A4, A6, A10)
    def test_r7_a6_a_chainlog_or_sheet_dir_on_another_provider_is_refused(self) -> None:
        """adversary c329548b A6: -ChainLog Env:TEMP resolved through the Environment provider to its internal name TEMP, which the census and the native append then read as
        a file NAME in the process working directory (the chain created a real file there; the base handed Env:TEMP to Add-Content and never retargeted it). A -ChainLog or
        -SheetCopyDir that is not a FileSystem path is now refused before CHAIN_START: exit 2, no probe, no leg, no claim, nothing created in the working directory."""
        for label, extra in (("chainlog", ("-ChainLog", "Env:TEMP")), ("sheetdir", ("-SheetCopyDir", "Env:TEMP"))):
            with self.subTest(label):
                cwd = self.case / f"cwd-r7-a6-{label}"
                cwd.mkdir()
                rd = self.case / f"lane-r7-A6-{label}"
                r = subprocess.run(self.chain_args(rd, [self.specs[0]], *extra, "-NoSupplementary"), capture_output=True, text=True, timeout=300, env=self.env(), cwd=cwd)
                self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
                self.assertIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr)
                self.assertIn("is not a file system path", r.stderr)
                self.assertEqual(sorted(p.name for p in cwd.iterdir()), [], "a file was created in the process working directory")
                self.assertEqual(self.quiet_calls(), [])
                self.assertEqual(self.leg_calls(), [])
                self.assertFalse(self.claim_path.exists())
                self.assertEqual(self.claim_attempts(), [], "no claim may even be attempted (r2 pass 3 A2)")

    def test_r7_p10_a3_a_sheet_named_by_the_specs_own_leg_id_is_refused_when_the_plan_renamed_it(self) -> None:
        """adversary pass 10 (4d728c65) A3: a legId the chain's plan-name rule refuses (_fx) plans under the file name, so the sheet guard looked for sheet-<file stem>-... while
        Invoke-VenueLeg copies the sheet as sheet-<the spec's OWN legId>-... with -Force, through a hard link into the judged spec. The guard now uses the spec's own legId too;
        a legId that is not one plain leaf (a separator) is refused, since its copy would land outside the listed folder."""
        cases = {
            "underscore-sheet": ("_fx-r7a3", "sheet-_fx-r7a3-bachelor-cuda-cinematic.png"),   # (r8: cuda, the blank -Backend's first listed backend)
            "underscore-strip": ("_fx-r7a3", "strip-_fx-r7a3-bachelor-cuda-a669e33e-20261204121530.png"),
            "separator": ("fx-r7a3\\sub", None),
        }
        for label, (leg_id, leaf) in cases.items():
            with self.subTest(label):
                spec = self.case / f"safe-r7a3-{label}.json"
                spec.write_text(json.dumps({**VALID_SPEC, "legId": leg_id}), encoding="utf-8")
                sheets = self.case / f"sheets-r7a3-{label}"
                sheets.mkdir()
                if leaf:
                    os.link(spec, sheets / leaf)
                rd = self.case / f"lane-r7a3-{label}"
                r = self.run_chain(rd, [spec], "-NoSupplementary", "-SheetCopyDir", str(sheets))
                self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_IS_CHAIN_OUTPUT", spec)

    # ---------------------------------------------------------------- r8 (adversary pass 12 on 009c5259: A1)
    def test_r8_p12_a1_a_sheet_of_a_backend_this_run_never_writes_is_not_its_output(self) -> None:
        """adversary pass 12 (009c5259) A1: the sheet / strip leaf matched ANY backend (`[^-]+`), so a spec hard-linked from sheet-<legId>-bachelor-cuda-...png was refused on a
        -Backend cpu run, whose leg (Invoke-VenueLeg.ps1: sheet-<legId>-<venue>-<Backend>-<flavor>.png, a blank -Backend being the spec's first listed backend) never writes that
        name. Each plan entry's ids now pair with its OWN resolved backend; the names the leg does write stay refused, in any letter case (the census matches case-insensitively,
        as NTFS names do)."""
        cases = {   # label: (extra args, leaf, refused) -- VALID_SPEC lists backends cuda, cpu, so a blank -Backend runs cuda
            "cpu-run-own-sheet": (("-Backend", "cpu"), "sheet-fx-p12a1-bachelor-cpu-cinematic.png", True),
            "cpu-run-own-strip-upper": (("-Backend", "cpu"), "STRIP-FX-P12A1-BACHELOR-CPU-a669e33e-20261204121530.PNG", True),
            "blank-run-first-backend-sheet": ((), "sheet-fx-p12a1-bachelor-cuda-cinematic.png", True),
            "cpu-run-cuda-sheet": (("-Backend", "cpu"), "sheet-fx-p12a1-bachelor-cuda-cinematic.png", False),
            "cpu-run-cuda-strip": (("-Backend", "cpu"), "strip-fx-p12a1-bachelor-cuda-a669e33e-20261204121530.png", False),
            "blank-run-second-backend-sheet": ((), "sheet-fx-p12a1-bachelor-cpu-cinematic.png", False),
        }
        for label, (extra, leaf, refused) in cases.items():
            with self.subTest(label):
                spec = self.case / f"spec-p12a1-{label}.json"
                spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-p12a1"}), encoding="utf-8")
                sheets = self.case / f"sheets-p12a1-{label}"
                sheets.mkdir()
                os.link(spec, sheets / leaf)
                rd = self.case / f"lane-p12a1-{label}"
                r = self.run_chain(rd, [spec], "-NoSupplementary", "-SheetCopyDir", str(sheets), *extra)
                if refused:
                    self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_IS_CHAIN_OUTPUT", spec)
                else:
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    self.assertNotIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr)

    # ---------------------------------------------------------------- r10 (adversary pass 13 on 34303364: A2, A3)
    def test_r10_p13_a2_a_gate_log_relinked_to_the_spec_during_the_probe_leaves_the_spec_intact(self) -> None:
        """adversary pass 13 A2 (blocker): the census cleared <RunDir>\\gate.log, then the chain handed that NAME to the probe, whose Write-Gate appends by name
        (Wait-VenueQuiet.ps1:269). A gate.log replaced after the census by a hard link to the judged spec took the append into the spec. The chain now pins the name across
        each probe (created when absent, identity-checked, held without delete sharing), so neither a delete-and-link nor a rename over it can rebind the name, and the
        probe's append reaches the checked log. Both attack shapes run inside the probe itself (the stand-in), with the real append by name."""
        attack = (
            "if ($env:FAKE_QUIET_LINK_SPEC -and $GateLog) {\n"
            "    if ($env:FAKE_QUIET_LINK_MODE -eq 'rename') {\n"
            "        $tmpLink = $GateLog + '.p13a2'\n"
            "        try { New-Item -ItemType HardLink -Path $tmpLink -Target $env:FAKE_QUIET_LINK_SPEC -ErrorAction Stop | Out-Null; Move-Item -LiteralPath $tmpLink -Destination $GateLog -Force -ErrorAction Stop } catch { }\n"
            "        Remove-Item -LiteralPath $tmpLink -Force -ErrorAction SilentlyContinue\n"
            "    } else {\n"
            "        try { Remove-Item -LiteralPath $GateLog -Force -ErrorAction Stop } catch { }\n"
            "        try { New-Item -ItemType HardLink -Path $GateLog -Target $env:FAKE_QUIET_LINK_SPEC -ErrorAction Stop | Out-Null } catch { }\n"
            "    }\n"
            "    try { 'GATE quiet-probe bachelor queued=1 running=1 p13a2' | Add-Content -LiteralPath $GateLog -ErrorAction Stop } catch { }\n"
            "}\n")
        anchor = "$runDir = Split-Path -Parent $WorkDir\n"
        self.assertEqual(FAKE_QUIET.count(anchor), 1)
        quiet = self.case / "fake-quiet-p13a2.ps1"
        quiet.write_text(FAKE_QUIET.replace(anchor, anchor + attack), encoding="utf-8")
        for mode in ("delete-and-link", "rename"):
            with self.subTest(mode):
                spec = self.case / f"spec-p13a2-{mode}.json"
                spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-p13a2"}), encoding="utf-8")
                before = spec.read_bytes()
                rd = self.case / f"lane-p13a2-{mode}"
                r = self.run_chain(rd, [spec], "-NoSupplementary", "-NoTicket", quiet=quiet, env=self.env(FAKE_QUIET_LINK_SPEC=str(spec), FAKE_QUIET_LINK_MODE=mode))
                self.assertEqual(spec.read_bytes(), before, "the probe's append by name reached the judged spec:\n" + r.stdout + r.stderr)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertIn("p13a2", (rd / "gate.log").read_text(encoding="utf-8"), "the probe's append did not reach the pinned gate log")
                self.assertEqual(os.stat(rd / "gate.log").st_nlink, 1, "gate.log became a link")

    def test_r10_p13_a2_the_gate_log_pin_refuses_a_spec_or_link_and_holds_the_name(self) -> None:
        """adversary pass 13 A2, the pin itself (Lock-VenueChainOutputName): a name that is a judged spec's hard link is REFUSED; a fresh name is created and PINNED, and
        while the pin is held the name can be neither deleted nor renamed over, yet a child can still append to it; once disposed, the name is free again."""
        spec = self.case / "spec-p13a2-pin.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        linked = self.case / "gate-linked.log"
        os.link(spec, linked)
        fresh = self.case / "pin-dir" / "gate.log"
        fresh.parent.mkdir()
        other = self.case / "pin-dir" / "other.log"
        other.write_text("x", encoding="utf-8")
        body = (
            f"$k = (Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec 10).identity; "
            f"$a = Lock-VenueChainOutputName -Path '{linked}' -SpecKeys @($k); "
            f"$b = Lock-VenueChainOutputName -Path '{fresh}' -SpecKeys @($k); "
            f"$created = Test-Path -LiteralPath '{fresh}' -PathType Leaf; "
            f"$del = try {{ [IO.File]::Delete('{fresh}'); 'deleted' }} catch {{ 'held' }}; "
            f"$mv = try {{ [IO.File]::Move('{other}', '{fresh}', $true); 'moved' }} catch {{ 'held' }}; "
            f"$app = try {{ [IO.File]::AppendAllText('{fresh}', 'GATE x'); 'appended' }} catch {{ 'blocked' }}; "
            "$b.pin.Dispose(); "
            f"$after = try {{ [IO.File]::Delete('{fresh}'); 'deleted' }} catch {{ 'held' }}; "
            "ConvertTo-Json -Compress -InputObject @([string]$a.state, [string]$b.state, $created, $del, $mv, $app, $after)")
        self.assertEqual(self.preflight(body), ["REFUSED", "PINNED", True, "held", "held", "appended", "deleted"])
        self.assertEqual(json.loads(spec.read_text(encoding="utf-8")), VALID_SPEC)

    def test_r10_p13_a3_the_default_strip_folder_is_in_the_census(self) -> None:
        """adversary pass 13 A3 (blocker): with no -SheetCopyDir the leg still copies its visual strip with -Force, into <its receipt root>\\..\\sheets (Invoke-VenueLeg.ps1
        $stripDir; the receipt root defaults to <main checkout>\\.claude-state\\dual-venue\\receipts), a folder the census never listed, so a spec hard-linked under this plan's
        strip name there was overwritten. The census now lists that folder too (strip names only: no look sheet is copied without -SheetCopyDir). The leg script sits in a
        git-initialised fixture repo, so its main checkout is that repo."""
        repo = self.case / "repo-p13a3"
        leg_dir = repo / "tools" / "profiling" / "dual-venue"
        leg_dir.mkdir(parents=True)
        subprocess.run(["git", "init", "-q", str(repo)], check=True, capture_output=True)
        leg = leg_dir / "fake-leg.ps1"
        leg.write_text(FAKE_LEG, encoding="utf-8")
        sheets = repo / ".claude-state" / "dual-venue" / "sheets"
        sheets.mkdir(parents=True)
        cases = {   # label: (leaf, refused) -- -Backend cpu, so a cpu strip is this run's output
            "own-strip": ("strip-fx-p13a3-bachelor-cpu-a669e33e-20261204121530.png", True),
            "own-pre-strip": ("strip-fx-p13a3-pre-1-bachelor-cpu-a669e33e-20261204121530.png", True),
            "look-sheet-not-copied-without-sheetcopydir": ("sheet-fx-p13a3-bachelor-cpu-cinematic.png", False),
            "other-backend-strip": ("strip-fx-p13a3-bachelor-cuda-a669e33e-20261204121530.png", False),
        }
        for label, (leaf, refused) in cases.items():
            with self.subTest(label):
                for p in sheets.iterdir():
                    p.unlink()
                spec = self.case / f"spec-p13a3-{label}.json"
                spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-p13a3"}), encoding="utf-8")
                os.link(spec, sheets / leaf)
                rd = self.case / f"lane-p13a3-{label}"
                args = self.chain_args(rd, [spec], "-NoSupplementary", "-Backend", "cpu")
                args[args.index("-LegScript") + 1] = str(leg)
                r = subprocess.run(args, capture_output=True, text=True, timeout=300, env=self.env())
                if refused:
                    self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_IS_CHAIN_OUTPUT", spec)
                else:
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    self.assertNotIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr)

    def test_r10_p13_a3_the_default_strip_folder_follows_the_legs_own_rule(self) -> None:
        """adversary pass 13 A3: Get-VenueLegDefaultStripDir is the leg's rule (Invoke-VenueLeg.ps1: -ReceiptRoot's parent \\sheets; its default receipt root is the main
        checkout's .claude-state\\dual-venue\\receipts, the main checkout being the git common dir's parent of <leg folder>\\..\\..\\..). The leg's own lines are pinned too."""
        leg_text = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        self.assertIn("$stripDir = $(if (-not [string]::IsNullOrWhiteSpace($SheetCopyDir)) { $SheetCopyDir } else { Join-Path (Split-Path -Parent $ReceiptRoot) 'sheets' })", leg_text)
        self.assertIn("$ReceiptRoot = Join-Path $mainRoot '.claude-state\\dual-venue\\receipts'", leg_text)
        self.assertIn("$RepoRoot = (Resolve-Path (Join-Path $here '..\\..\\..')).Path", leg_text)
        self.assertIn("rev-parse --path-format=absolute --git-common-dir", leg_text)
        repo = self.case / "repo-p13a3-rule"
        leg_dir = repo / "tools" / "profiling" / "dual-venue"
        leg_dir.mkdir(parents=True)
        subprocess.run(["git", "init", "-q", str(repo)], check=True, capture_output=True)
        leg = leg_dir / "Invoke-VenueLeg.ps1"
        leg.write_text("# fixture", encoding="utf-8")
        rr = self.case / "x" / ".claude-state" / "dv" / "receipts"
        body = (f"$a = Get-VenueLegDefaultStripDir -LegScript '{leg}'; $b = Get-VenueLegDefaultStripDir -LegScript '{leg}' -ReceiptRoot '{rr}'; "
                "ConvertTo-Json -Compress -InputObject @($a, $b)")
        got = self.preflight(body)
        self.assertEqual([os.path.normcase(g) for g in got],
                         [os.path.normcase(str(repo.resolve() / ".claude-state" / "dual-venue" / "sheets")), os.path.normcase(str(self.case.resolve() / "x" / ".claude-state" / "dv" / "sheets"))])

    def _p13a3_junctioned_repo(self, name: str) -> tuple[Path, Path, Path]:
        """A git-initialised fixture repo whose <repo>\\.claude-state\\dual-venue\\receipts is a JUNCTION to <case>\\far-<name>\\.claude-state\\dual-venue\\receipts
        (the leg accepts that layout: its final path is still under .claude-state). Returns (leg folder, the receipts junction, the junction's final target)."""
        repo = self.case / f"repo-{name}"
        leg_dir = repo / "tools" / "profiling" / "dual-venue"
        leg_dir.mkdir(parents=True)
        subprocess.run(["git", "init", "-q", str(repo)], check=True, capture_output=True)
        link = repo / ".claude-state" / "dual-venue" / "receipts"
        link.parent.mkdir(parents=True)
        far = self.case / f"far-{name}" / ".claude-state" / "dual-venue" / "receipts"
        far.mkdir(parents=True)
        made = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(far)], capture_output=True, text=True, timeout=60)
        self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
        return leg_dir, link, far

    def test_r11_b2_a_junctioned_receipts_folder_moves_the_default_strip_folder_with_it(self) -> None:
        """key3 r10 B2 (blocker): the leg certifies its receipt root with Test-DvLocalReceiptRoot (Invoke-VenueLeg.ps1, the FINAL link-resolved path) BEFORE it takes the
        parent's sheets folder, so with a junctioned receipts folder it writes strips beside the junction's TARGET. Get-VenueLegDefaultStripDir follows the same step, for the
        defaulted root and for a given -ReceiptRoot alike; a root the leg refuses (not under .claude-state) derives no folder (''), as the leg throws before any strip."""
        leg_text = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        self.assertIn("Test-DvLocalReceiptRoot -Path $ReceiptRoot })", leg_text)
        self.assertIn("$ReceiptRoot = $rrCert", leg_text)
        leg_dir, link, far = self._p13a3_junctioned_repo("r11b2-rule")
        leg = leg_dir / "Invoke-VenueLeg.ps1"
        leg.write_text("# fixture", encoding="utf-8")
        outside = r"\\fixture-host\share\.claude-state\dual-venue\receipts"   # a UNC root: the leg refuses it (DVE_RECEIPT_ROOT_MUST_STAY_LOCAL) wherever TEMP is
        body = (f"$a = Get-VenueLegDefaultStripDir -LegScript '{leg}'; $b = Get-VenueLegDefaultStripDir -LegScript '{leg}' -ReceiptRoot '{link}'; "
                f"$c = Get-VenueLegDefaultStripDir -LegScript '{leg}' -ReceiptRoot '{outside}'; "
                "ConvertTo-Json -Compress -InputObject @($a, $b, $c)")
        want = os.path.normcase(str(far.resolve().parent / "sheets"))
        got = self.preflight(body)
        self.assertEqual([os.path.normcase(g) for g in got[:2]], [want, want])
        self.assertEqual(got[2], "")

    def test_r11_b2_the_census_lists_the_strip_folder_beside_the_junctions_target(self) -> None:
        """key3 r10 B2, end to end: <repo>\\.claude-state\\dual-venue\\receipts is a junction, so the leg copies its strip into <target>\\..\\sheets. A spec hard-linked under
        this plan's strip name THERE is refused before any venue work. Control: the same name under the spelled <repo>\\.claude-state\\dual-venue\\sheets, which the leg
        never writes, is no chain output and is not refused."""
        leg_dir, _link, far = self._p13a3_junctioned_repo("r11b2-e2e")
        leg = leg_dir / "fake-leg.ps1"
        leg.write_text(FAKE_LEG, encoding="utf-8")
        target_sheets = far.parent / "sheets"
        spelled_sheets = leg_dir.parent.parent.parent / ".claude-state" / "dual-venue" / "sheets"
        target_sheets.mkdir()
        spelled_sheets.mkdir()
        leaf = "strip-fx-r11b2-bachelor-cpu-a669e33e-20261204121530.png"
        for label, folder, refused in (("beside-the-target", target_sheets, True), ("spelled-folder-the-leg-never-writes", spelled_sheets, False)):
            with self.subTest(label):
                for d in (target_sheets, spelled_sheets):
                    for p in d.iterdir():
                        p.unlink()
                spec = self.case / f"spec-r11b2-{label}.json"
                spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-r11b2"}), encoding="utf-8")
                os.link(spec, folder / leaf)
                rd = self.case / f"lane-r11b2-{label}"
                args = self.chain_args(rd, [spec], "-NoSupplementary", "-Backend", "cpu")
                args[args.index("-LegScript") + 1] = str(leg)
                r = subprocess.run(args, capture_output=True, text=True, timeout=300, env=self.env())
                if refused:
                    self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_IS_CHAIN_OUTPUT", spec)
                else:
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    self.assertNotIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr)

    # ---------------------------------------------------------------- r13 (adversary r12 on 002ac875: A1, A2, A3)
    def assert_usage_refused_before_any_venue_work(self, r: subprocess.CompletedProcess, rd: Path, code: str) -> None:
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("CHAIN_USAGE " + code, r.stderr, r.stdout + r.stderr)
        self.assertEqual(self.quiet_calls(), [], "no quiet probe may run")
        self.assertEqual(self.leg_calls(), [], "no leg may start")
        self.assertFalse(self.claim_path.exists(), "no claim may be taken")
        self.assertEqual(self.claim_attempts(), [], "no claim may even be attempted (r2 A6: one taken and released leaves no file)")
        self.assertFalse((rd / "chain.log").exists() and "CHAIN_START" in (rd / "chain.log").read_text(encoding="utf-8"), "refused before CHAIN_START")

    def test_r13_a1_a_sheet_copy_dir_of_only_white_space_is_refused_before_any_venue_work(self) -> None:
        """adversary r12 A1 (blocker): the leg reads a -SheetCopyDir that is only white space (one U+00A0 included) as ABSENT ([string]::IsNullOrWhiteSpace, Invoke-VenueLeg.ps1)
        and copies its strip into its default folder with -Force, but the chain's truthiness test read it as a supplied folder and left that default folder out of the census.
        Such a value is now refused (fail closed) before any probe, claim or leg. Control: an empty -SheetCopyDir is plain absence and still runs."""
        for label, value in (("nbsp", " "), ("space", " "), ("tab", "\t"), ("ideographic-space", "　")):
            with self.subTest(label):
                spec = self.case / f"spec-r13a1-{label}.json"
                spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-r13a1"}), encoding="utf-8")
                rd = self.case / f"lane-r13a1-{label}"
                r = self.run_chain(rd, [spec], "-NoSupplementary", "-SheetCopyDir", value)
                self.assert_usage_refused_before_any_venue_work(r, rd, "SHEET_COPY_DIR_BLANK")
        spec = self.case / "spec-r13a1-empty.json"
        spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-r13a1"}), encoding="utf-8")
        r = self.run_chain(self.case / "lane-r13a1-empty", [spec], "-NoSupplementary", "-SheetCopyDir", "")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertNotIn("SHEET_COPY_DIR_BLANK", r.stderr)

    def test_r13_a2_a_default_strip_folder_that_cannot_be_derived_is_refused_not_dropped(self) -> None:
        """adversary r12 A2 (blocker): Get-VenueLegDefaultStripDir answers '' both for a receipt root it refuses and for one it could not inspect (a venues.json held open, any
        exception), and the chain read '' as "no folder" and left the zone out of the census, while the leg could still certify the root and copy its strip. '' is UNKNOWN now:
        with no -SheetCopyDir the chain refuses before any venue work (fail closed). Input: the leg's receipts folder is a junction to a folder outside every
        .claude-state, so the helper derives ''. The helper's transient answer is the same '' (a venues.json held with no sharing), so it takes the same refusal. Control: -SheetCopyDir still runs."""
        repo = self.case / "repo-r13a2"
        leg_dir = repo / "tools" / "profiling" / "dual-venue"
        leg_dir.mkdir(parents=True)
        subprocess.run(["git", "init", "-q", str(repo)], check=True, capture_output=True)
        link = repo / ".claude-state" / "dual-venue" / "receipts"
        link.parent.mkdir(parents=True)
        # the junction's target is a fresh folder at the drive root, outside every .claude-state (the case folder itself may sit under one); the link is removed (never
        # followed) before the folder, so cleanup cannot reach beyond it
        far = Path(tempfile.mkdtemp(prefix="r13a2-", dir=self.case.anchor)) / "receipts"
        far.mkdir()
        self.addCleanup(shutil.rmtree, far.parent, True)
        made = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(far)], capture_output=True, text=True, timeout=60)
        self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
        self.addCleanup(lambda: os.path.lexists(link) and os.rmdir(link))
        leg = leg_dir / "fake-leg.ps1"
        leg.write_text(FAKE_LEG, encoding="utf-8")
        self.assertEqual(self.preflight(f"ConvertTo-Json -Compress -InputObject @([string](Get-VenueLegDefaultStripDir -LegScript '{leg}'))"), [""])
        spec = self.case / "spec-r13a2.json"
        spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-r13a2"}), encoding="utf-8")
        rd = self.case / "lane-r13a2"
        args = self.chain_args(rd, [spec], "-NoSupplementary", "-Backend", "cpu")
        args[args.index("-LegScript") + 1] = str(leg)
        r = subprocess.run(args, capture_output=True, text=True, timeout=300, env=self.env())
        self.assert_usage_refused_before_any_venue_work(r, rd, "LEG_SPEC_IS_CHAIN_OUTPUT the leg's default strip folder")
        sheets = self.case / "cs-r13a2" / ".claude-state" / "sheets"
        sheets.mkdir(parents=True)
        args = self.chain_args(self.case / "lane-r13a2-ctl", [spec], "-NoSupplementary", "-Backend", "cpu", "-SheetCopyDir", str(sheets))
        args[args.index("-LegScript") + 1] = str(leg)
        r = subprocess.run(args, capture_output=True, text=True, timeout=300, env=self.env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_r13_a3_the_gate_log_pin_refuses_a_name_reached_through_a_junction(self) -> None:
        """adversary r12 A3 (blocker), the pin itself: the handle pinned the FILE it opened, not a junction among its ancestors, so a RunDir junction re-pointed after the pin sent
        the child's append by name to another file. Lock-VenueChainOutputName now REFUSES a name whose final path is not its spelling (a junction on the way). A plain name is
        still PINNED, and while it is held neither its folder nor that folder's parent can be renamed (so no link can take an ancestor's place); disposed, they can."""
        base = self.case / "r13a3-unit"
        real = base / "real"
        (real / "sub").mkdir(parents=True)
        j = base / "j"
        made = subprocess.run(["cmd", "/c", "mklink", "/J", str(j), str(real)], capture_output=True, text=True, timeout=60)
        self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
        body = (
            f"$a = Lock-VenueChainOutputName -Path '{j / 'gate.log'}'; if ($a.pin) {{ $a.pin.Dispose() }}; "
            f"$b = Lock-VenueChainOutputName -Path '{real / 'sub' / 'gate.log'}'; "
            f"$p = try {{ [IO.Directory]::Move('{real / 'sub'}', '{real / 'sub-moved'}'); 'moved' }} catch {{ 'held' }}; "
            f"$g = try {{ [IO.Directory]::Move('{real}', '{base / 'real-moved'}'); 'moved' }} catch {{ 'held' }}; "
            "if ($b.pin) { $b.pin.Dispose() }; "
            f"$after = try {{ [IO.Directory]::Move('{real / 'sub'}', '{real / 'sub-moved'}'); 'moved' }} catch {{ 'held' }}; "
            "ConvertTo-Json -Compress -InputObject @([string]$a.state, [string]$a.reason, [string]$b.state, $p, $g, $after)")
        got = self.preflight(body)
        self.assertEqual(got[0], "REFUSED", got)
        self.assertIn("reached through a link", got[1])
        self.assertEqual(got[2:], ["PINNED", "held", "held", "moved"])

    def test_r13_pass_a1_every_folder_on_the_way_is_checked_for_a_link_whatever_its_letter_case(self) -> None:
        """adversary r13 pass A1 (blocker, on the r13 A3 fix): the final-path comparison ignores case, so in a CASE-SENSITIVE folder a junction 'Run' to its sibling 'run'
        compared equal and the pin was taken. Every folder on the way is now checked by its OWN attributes ([VenueLegSpecNative]::LinkOnTheWay, called by the pin before
        that comparison): a junction anywhere on the way is named, in any letter case of its spelling; a plain path names none. (Per-folder case sensitivity cannot be
        switched on without elevation, so the walk is pinned directly and by its call site.)"""
        base = self.case / "r13pa1"
        real = base / "real"
        (real / "deep").mkdir(parents=True)
        j = base / "Run"
        made = subprocess.run(["cmd", "/c", "mklink", "/J", str(j), str(real)], capture_output=True, text=True, timeout=60)
        self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
        body = (f"$a = [VenueLegSpecNative]::LinkOnTheWay('{j / 'deep' / 'gate.log'}'); "
                f"$b = [VenueLegSpecNative]::LinkOnTheWay('{str(j).upper()}\\DEEP\\gate.log'); "
                f"$c = [VenueLegSpecNative]::LinkOnTheWay('{real / 'deep' / 'gate.log'}'); "
                f"$p = Lock-VenueChainOutputName -Path '{j / 'deep' / 'gate.log'}'; if ($p.pin) {{ $p.pin.Dispose() }}; "
                "ConvertTo-Json -Compress -InputObject @([string]$a, [string]$b, [string]$c, [string]$p.state, [string]$p.reason)")
        got = self.preflight(body)
        self.assertEqual(os.path.normcase(got[0]), os.path.normcase(str(j)))
        self.assertEqual(os.path.normcase(got[1]), os.path.normcase(str(j)))
        self.assertEqual(got[2], "")
        self.assertEqual(got[3], "REFUSED")
        self.assertIn("is a junction or symbolic link", got[4])
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        self.assertLess(text.index("string link = LinkOnTheWay(path);"), text.index("string fin = FinalPath(h, path);"), "the walk runs before the case-blind comparison")

    def test_r13_pass_a3_a_relative_leg_script_is_resolved_from_the_powershell_location(self) -> None:
        """adversary r13 pass A3 (major, on the r13 A2 helper): a relative -LegScript is the script the child runs from the POWERSHELL location, but the helper resolved it
        with GetFullPath, against the process directory that Set-Location does not move, and so derived another checkout's strip folder. It now resolves it from the
        PowerShell location, as the child does."""
        repo = self.case / "repo-r13pa3"
        leg_dir = repo / "tools" / "profiling" / "dual-venue"
        leg_dir.mkdir(parents=True)
        subprocess.run(["git", "init", "-q", str(repo)], check=True, capture_output=True)
        (leg_dir / "Invoke-VenueLeg.ps1").write_text("# fixture", encoding="utf-8")
        # r13 pass 3 A1: the bounded supplementary and lease-batch children resolve the same relative text against the PROCESS directory, so while the two differ the
        # relative script is ambiguous and the answer is UNKNOWN (''), which both callers refuse; once they agree it is the PowerShell location's script
        body = (f"Set-Location -LiteralPath '{repo}'; "
                "$split = [string](Get-VenueLegDefaultStripDir -LegScript '.\\tools\\profiling\\dual-venue\\Invoke-VenueLeg.ps1'); $proc = [Environment]::CurrentDirectory; "
                f"[Environment]::CurrentDirectory = '{repo}'; "
                "$agreed = [string](Get-VenueLegDefaultStripDir -LegScript '.\\tools\\profiling\\dual-venue\\Invoke-VenueLeg.ps1'); "
                "ConvertTo-Json -Compress -InputObject @($split, $proc, $agreed)")
        got = self.preflight(body)
        self.assertNotEqual(os.path.normcase(got[1]), os.path.normcase(str(repo)), "the process directory must differ from the PowerShell location for this row to mean anything")
        self.assertEqual(got[0], "", "a relative leg script the children would resolve in two places is UNKNOWN")
        self.assertEqual(os.path.normcase(got[2]), os.path.normcase(str(repo.resolve() / ".claude-state" / "dual-venue" / "sheets")))

    def test_r13_a3_a_run_dir_junction_re_pointed_during_the_probe_never_takes_the_append_into_the_spec(self) -> None:
        """adversary r12 A3 (blocker), end to end: -RunDir is a junction to folder A; folder B holds gate.log as a hard link to the judged spec. The probe (the stand-in, with the
        real append by name) re-points the RunDir junction to B and then appends to its -GateLog. Before the fix the pin held A\\gate.log only and the append reached the spec;
        now the name is refused as reached through a link, the probe gets no gate log, and the spec is byte-unchanged."""
        attack = (
            "if ($env:FAKE_QUIET_JUNCTION -and $GateLog) {\n"
            "    cmd /c rmdir \"$env:FAKE_QUIET_JUNCTION\" | Out-Null\n"
            "    cmd /c mklink /J \"$env:FAKE_QUIET_JUNCTION\" \"$env:FAKE_QUIET_RETARGET\" | Out-Null\n"
            "    try { 'GATE quiet-probe bachelor queued=1 running=1 r13a3' | Add-Content -LiteralPath $GateLog -ErrorAction Stop } catch { }\n"
            "}\n")
        anchor = "$runDir = Split-Path -Parent $WorkDir\n"
        self.assertEqual(FAKE_QUIET.count(anchor), 1)
        quiet = self.case / "fake-quiet-r13a3.ps1"
        quiet.write_text(FAKE_QUIET.replace(anchor, anchor + attack), encoding="utf-8")
        cs = self.case / "cs-r13a3" / ".claude-state"
        a = cs / "A"
        b = cs / "B"
        a.mkdir(parents=True)
        b.mkdir()
        spec = self.case / "spec-r13a3.json"
        spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-r13a3"}), encoding="utf-8")
        os.link(spec, b / "gate.log")
        before = spec.read_bytes()
        rd = cs / "current"
        made = subprocess.run(["cmd", "/c", "mklink", "/J", str(rd), str(a)], capture_output=True, text=True, timeout=60)
        self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
        r = self.run_chain(rd, [spec], "-NoSupplementary", "-NoTicket", quiet=quiet, env=self.env(FAKE_QUIET_JUNCTION=str(rd), FAKE_QUIET_RETARGET=str(b)))
        self.assertEqual(spec.read_bytes(), before, "the probe's append by name reached the judged spec through the re-pointed junction:\n" + r.stdout + r.stderr)
        self.assertIn("gate log not handed to the probe", r.stderr, r.stdout + r.stderr)
        self.assertIn("reached through a link", r.stderr)

    def test_r7_a10_a_nan_bound_is_a_typed_timeout_never_a_throw(self) -> None:
        """adversary c329548b A10: [double]::NaN as -BoundSec ran through Min/Max/Floor into an [int] cast that threw before the typed answer was built. Both exported bounded
        helpers, and the lease batch's own reader (lifted by AST), now read a NaN bound as no room at all: TIMEOUT, no read started. Control: a finite bound reads OK."""
        spec = self.case / "spec-r7-a10.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        batch = DV / "Invoke-VenueLeaseBatch.ps1"
        body = (
            f"$tok = $null; $perr = $null; $ast = [System.Management.Automation.Language.Parser]::ParseFile('{batch}', [ref]$tok, [ref]$perr); "
            "$f = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Read-SpecBytesWithin' }, $true); "
            "if (-not $f) { throw 'Read-SpecBytesWithin not in the lease batch' }; . ([scriptblock]::Create($f.Extent.Text)); "
            "$rows = foreach ($bs in @([double]::NaN, 5.0)) { "
            f"$a = Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec $bs; "
            f"$b = Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -BoundSec $bs; "
            f"$c = Read-SpecBytesWithin '{spec}' $bs; "
            "@([string]$a.state, [string]$b.state, [string]$c.state) }; "
            "ConvertTo-Json -Compress -InputObject @($rows)")
        self.assertEqual(self.preflight(body), ["TIMEOUT", "TIMEOUT", "TIMEOUT", "OK", "OK", "OK"])

    def test_r7_a4_the_census_identity_checks_the_bound_between_its_open_and_its_query(self) -> None:
        """adversary c329548b A4: Identity opened the file (CreateFileW) and then queried it (GetFileInformationByHandle) with no bound check between them, so an open that
        answered after the census bound still started a metadata query. The census's Identity now takes the bound and checks it after the open, before the query, and every
        census call passes it (no unbounded Identity is left)."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        m = re.search(r"static string Identity\(string path, Bound cutoff\) \{(.*?)\n    \}", text, re.S)
        self.assertIsNotNone(m, "no bounded Identity in the census")
        body = m.group(1)
        i_open, i_query = body.index("CreateFileW("), body.index("GetFileInformationByHandle(")
        self.assertLess(i_open, i_query, body)
        self.assertRegex(body[i_open:i_query], r"cutoff\.Check\(", "no bound check between the open and the metadata query")
        self.assertEqual(re.findall(r"\bIdentity\(\w+\)", text), [], "a census identity read without its bound")
        self.assertGreaterEqual(len(re.findall(r"\bIdentity\(\w+, cutoff\)", text)), 2)

    def test_r3_adv_a1_the_judged_identity_is_protected_after_the_spec_is_replaced_before_the_census(self) -> None:
        """r3 adversary (adversary-95105816.json A1, major): Read-PlanSpec dropped the identity of the handle the planning read went through, so every plan entry kept an empty
        specIdentity and only the census identity was protected. -ChainLog a hard link of the spec; after the planning read the spec is replaced (renamed aside, identical bytes
        written as a new file) before the census: the census sees two different files, and CHAIN_START appended into the original judged file through -ChainLog."""
        for route in ("legspec", "legspec-repeats"):
            with self.subTest(route=route):
                spec = self.case / f"spec-r3a1-{route}.json"
                spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-r3a1"}), encoding="utf-8")
                before = spec.read_bytes()
                aside = self.case / f"spec-r3a1-{route}.judged.json"
                aside.unlink(missing_ok=True)
                chainlog = self.case / f"r3a1-{route}-chain.log"
                chainlog.unlink(missing_ok=True)
                os.link(spec, chainlog)
                seam = ("$chainLogSafe = $false\n"
                        f"[IO.File]::Move('{spec}', '{aside}'); [IO.File]::WriteAllBytes('{spec}', [IO.File]::ReadAllBytes('{aside}'))   # TEST SEAM: replaced after the planning read\n"
                        "if (-not $planDeadlineHit) {")
                runner = self.mutated_runner("$chainLogSafe = $false\nif (-not $planDeadlineHit) {", seam, count=1)
                extra = ["-NoSupplementary", "-ChainLog", str(chainlog)] + (["-Repeats", "2"] if route == "legspec-repeats" else [])
                r = self.run_chain(self.case / f"lane-r3-A1-{route}", [spec], *extra, runner=runner)
                self.assertTrue(aside.exists(), "the fixture never replaced the spec\n" + r.stdout + r.stderr)
                self.assertEqual(aside.read_bytes(), before, "a chain-log append wrote into the JUDGED file (the identity the planning read went through)\n" + r.stdout + r.stderr)
                self.assertIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr, r.stdout + r.stderr)
                # r4 pass 7 A4: the judged identity is compared IN the census, so this is refused BEFORE CHAIN_START (a usage refusal, exit 2, no probe), not late
                self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
                self.assertIn("whose bytes were judged", r.stderr)
                self.assertNotIn("CHAIN_START", chainlog.read_text(encoding="utf-8", errors="replace") + aside.read_text(encoding="utf-8", errors="replace"))
                self.assertEqual(self.quiet_calls(), [])
                self.assertEqual(self.claim_attempts(), [], "no claim may even be requested (r2 pass 4 A2)")

    def test_r3_adv_a1_read_plan_spec_hands_back_the_identity_of_its_read(self) -> None:
        """r3 A1 sibling sweep: every plan route keeps the identity Read-PlanSpec returns (the -LegSet route reads $eRead.identity, the -LegSpec route $specRead.identity), so
        the wrapper must pass the native read's identity through, never drop it."""
        text = RUNNER.read_text(encoding="utf-8")
        body = text[text.index("function Read-PlanSpec("):text.index("function Get-PlanSpecText(")]
        ok_return = [l for l in body.splitlines() if l.strip().startswith("[pscustomobject]@{ state = $planRead.state")]
        self.assertEqual(len(ok_return), 1, body)
        self.assertIn("identity = [string]$planRead.identity", ok_return[0])
        for use in ("[string]$eRead.identity", "[string]$specRead.identity"):
            self.assertIn(use, text)

    def test_r2_adv_a2_an_output_that_is_gone_when_identified_is_skipped_not_a_failed_census(self) -> None:
        """r2 adversary A2: a claim released (or a ticket removed, or a link left dangling) between the listing and the identity read named no existing file, yet the census
        reported FAILED and the chain refused a valid spec. A name that no longer opens as an existing file cannot be a spec: it is skipped. Here: a dangling link in the list."""
        spec = self.case / "spec-a2.json"
        spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-a2"}), encoding="utf-8")
        gone = self.case / "released.claim.json"
        try:
            os.symlink(self.case / "never-there.json", gone)
        except OSError as e:
            self.skipTest(f"this host cannot make a file symlink: {e}")
        res = self.preflight(f"Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -OutputFiles @('{gone}') -BoundSec 30 | Select-Object state, reason | ConvertTo-Json -Compress")
        self.assertEqual(res["state"], "OK", res)

    def test_r2_adv_a3_an_ultra_magnus_ticket_folder_never_refuses_a_bachelor_only_plan(self) -> None:
        """r2 adversary A3: with supplementary offers on, the census scanned <ClaimDir>\\ultra-magnus.tickets (which the chain only reads) and its claim file even when no planned
        spec can be offered there, so a dangling link in that folder refused a plain Bachelor run. Neither is an output of this plan."""
        tickets = self.claims / "ultra-magnus.tickets"
        tickets.mkdir(parents=True, exist_ok=True)
        try:
            os.symlink(self.case / "gone.json", tickets / "stale.json")
        except OSError as e:
            self.skipTest(f"this host cannot make a file symlink: {e}")
        rd = self.case / "lane-r2-A3"
        r = self.run_chain(rd, [self.specs[0]])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([l["status"] for l in chain_result(r.stdout)["legs"]], ["RAN"])

    def test_r2_adv_a4_the_native_reads_give_up_an_answer_that_came_after_their_cutoff(self) -> None:
        """r2 adversary A4: a caller suspended between the launch and the wait computed a fresh relative wait and took an answer that arrived after the cap, and the identity
        worker went on reading after its caller gave up. Structural row (a suspension cannot be scheduled from a test): ONE cutoff is fixed at entry, the worker checks it after
        the read and before every identity read, and the wait is what is left before it."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        read = text[text.index("out byte[] bytes, out string error, out string identity) {"):text.index("static bool Past(")]
        self.assertIn("Bound b = new Bound(timeoutMs, notAfterTicks);", read)
        self.assertRegex(read, r"ms\.Write\(buf, 0, n\);\s*\}\s*b\.Check\(", "an answer after the bound is not given up")
        self.assertIn("b.WaitFor(t)", read)
        collect = text[text.index("public static int CollectWithin("):]
        self.assertIn("Bound cutoff = new Bound(timeoutMs, notAfterTicks);", collect)
        self.assertIn("AddOutput(op, ok, f, cutoff)", collect)
        self.assertIn("cutoff.WaitFor(t)", collect)

    def test_r2_p2_a5_the_cap_is_monotonic_and_the_end_is_rechecked_after_the_wait(self) -> None:
        """r2 adversary pass 2 A5: the cap was counted on the wall clock (a clock step stretched it), and a task that completed before a suspended caller resumed past the absolute
        end was taken after Wait(0). Structural row: the cap is a Stopwatch, and both native passes re-test the bound after the wait before taking the result."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        bound = text[text.index("sealed class Bound {"):text.index("static string HandleKey(")]
        self.assertIn("System.Diagnostics.Stopwatch.StartNew()", bound)
        self.assertIn("long cap = capMs - sw.ElapsedMilliseconds;", bound)   # (SUPP-REREAD-TIMEOUT-CLASS-1 r9: was sw.ElapsedMilliseconds >= capMs)
        read = text[text.index("out byte[] bytes, out string error, out string identity) {"):text.index("static bool Past(")]
        self.assertRegex(read, r"b\.WaitFor\(t\)[^\n]*\n[^\n]*\n\s*if \(b\.Over\(\)\) \{ stop = b\.Cause; return 2; \}")   # (SUPP-REREAD-TIMEOUT-CLASS-1 r8: with its cause)
        collect = text[text.index("public static int CollectWithin("):]
        self.assertRegex(collect, r"cutoff\.WaitFor\(t\)[^\n]*\n[^\n]*\n\s*if \(cutoff\.Over\(\)\) \{ return 2; \}")

    def test_r4_p6_a5_the_wait_re_samples_the_wall_clock_every_slice(self) -> None:
        """adversary pass 6 A5 (a5eb9774): LeftMs sampled UTC ONCE before one full Task.Wait, so a wall-clock step across -NotAfterUtc left the caller waiting for the
        rest of the monotonic cap (about 17 s in the adversary's trace). Structural row (a wall-clock step cannot be scheduled from a test): both native passes wait through
        Bound.WaitFor, which waits in slices of at most WaitSliceMs and recomputes LeftMs (the wall-clock end) before every slice; no bare t.Wait(<LeftMs>) remains."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        native = text[:text.index("'@")]
        self.assertNotRegex(native, r"\.Wait\(\w+\.LeftMs\(\)\)", "a single wait on one UTC sample remains")
        bound = text[text.index("sealed class Bound {"):text.index("static string HandleKey(")]
        m = re.search(r"const int WaitSliceMs = (\d+);", bound)
        self.assertIsNotNone(m, "the wait has no slice")
        self.assertLessEqual(int(m.group(1)), 100)
        wait_for = bound[bound.index("public bool WaitFor("):]
        self.assertRegex(wait_for, r"while \(true\) \{\s*int left = LeftMs\(\);\s*if \(left <= 0\) \{ return false; \}\s*if \(t\.Wait\(Math\.Min\(left, WaitSliceMs\)\)\) \{ return true; \}")
        self.assertEqual(native.count(".WaitFor(t)"), 2, "both native passes (the read and the census) wait through WaitFor")

    def test_r2_p2_a6_the_census_checks_its_bound_before_every_metadata_call_and_matches_by_key(self) -> None:
        """r2 adversary pass 2 A6: Present/DirPresent and the listing ran past the bound, and the match was a specs x outputs scan after the pass."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        collect = text[text.index("public static int CollectWithin("):text.index("'@")]
        # (r6 pass 8 A7: the metadata helpers take the bound themselves; r7: this pin followed it, hosted CI on c329548b had it red)
        self.assertIn("foreach (string f in files) { cutoff.Check(why); if (Present(f, cutoff, why))", collect)
        self.assertRegex(collect, r"for \(int i = 0; i < topDirs\.Length; i\+\+\) \{\s*cutoff\.Check\(why\);")
        self.assertRegex(collect, r"foreach \(string d in deepDirs\) \{\s*cutoff\.Check\(why\);")
        fn = text[text.index("function Get-VenueChainOutputRefusal"):text.index("function Write-VenueChainOutput")]
        self.assertIn("TryGetValue", fn)
        self.assertNotIn("for ($j = 0; $j -lt @($op).Count; $j++) {\n            if ([string]::Equals", fn)

    def test_r4_p6_a7_no_listing_step_or_buffer_read_starts_after_the_bound(self) -> None:
        """adversary pass 6 A7 (a5eb9774): the census checked its bound in the loop BODY only, so the foreach's lazy MoveNext (which lists, and with AllDirectories walks a run of
        empty folders before it yields) and the read's multi-buffer CopyTo could start I/O after the bound. Structural row (a stall inside one advance cannot be scheduled from a
        test): every listing goes through Guarded (bound checked before the listing opens and before every advance), the recursive walk checks it before every descent, and the
        spec read checks it before every buffer read."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        # the C# source only, with its // comments taken out (a comment may name what the code no longer calls)
        native = re.sub(r"//[^\n]*", "", text[text.index("$source = @'"):text.index("'@")])
        for bare in ("Directory.EnumerateFiles(", ".CopyTo(", "SearchOption.AllDirectories"):
            self.assertNotIn(bare, native, f"an unguarded {bare} remains")
        self.assertRegex(native, r"Guarded<T>\(Func<IEnumerable<T>> open, Bound cutoff, string why, bool skipGone\) \{\s*cutoff\.Check\(why\);[\s\S]{0,300}?"
                                 r"while \(true\) \{\s*cutoff\.Check\(why\);\s*if \(!en\.MoveNext\(\)\)")
        self.assertIn("AttributesToSkip = 0, IgnoreInaccessible = false", native)
        self.assertRegex(native, r"while \(true\) \{\s*b\.Check\([^)]*\);\s*int n = fs\.Read\(buf, 0, buf\.Length\);")
        collect = native[native.index("public static int CollectWithin("):]
        self.assertEqual(collect.count("FilesUnder(e, cutoff, why)") + collect.count("FilesUnder(d, cutoff, why)"), 2)
        self.assertIn("Guarded<string>(() => Directory.EnumerateFileSystemEntries(top), cutoff, why, false)", collect)

    def test_r4_p7_a3_a11_one_folder_per_guarded_listing_and_a_sticky_bound(self) -> None:
        """adversary pass 7 (2d0811a0) A3: the built-in recursion ran its recurse predicate at ENQUEUE time, then dequeued and queried the next folder inside one MoveNext after
        the bound; the reader queried the handle's identity after an open that returned late. A11: WaitFor gave up without marking the bound, so a wall clock stepped back
        before the worker's next Check let it start a read its caller had already timed out. Structural rows (neither interleaving can be scheduled from a test): the walk is
        our own stack, one TopDirectoryOnly listing per folder through Guarded; no built-in recursion remains; the reader checks before HandleKey; the bound is sticky."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        native = re.sub(r"//[^\n]*", "", text[text.index("$source = @'"):text.index("'@")])
        for bare in ("RecurseSubdirectories = true", "FileSystemEnumerable<", "ShouldRecursePredicate"):
            self.assertNotIn(bare, native)
        walk = native[native.index("static IEnumerable<string> FilesUnder("):native.index("public static int CollectWithin(")]
        self.assertIn("RecurseSubdirectories = false", walk)
        self.assertRegex(walk, r"while \(dirs\.Count > 0\) \{[\s\S]*Guarded<FileSystemInfo>\(\(\) => new DirectoryInfo\(dir\)\.EnumerateFileSystemInfos\(\"\*\", one\), cutoff, why, skipGone\)")
        self.assertRegex(native, r"new FileStream\(path, FileMode\.Open, FileAccess\.Read, FileShare\.Read\)\) \{\s*b\.Check\([^)]*\);\s*"
                                 r"string key = RuntimeInformation\.IsOSPlatform\(OSPlatform\.Windows\) \? HandleKey\(")
        bound = native[native.index("sealed class Bound {"):native.index("static string HandleKey(")]
        # VENUE-CHAIN-SUPP-REREAD-TIMEOUT-CLASS-1 r9: the sticky flag and the stop cause are one record, published once by the look that finds the bound over (both clocks read
        # once, the wall clock last, no clock read before the record and no loop)
        self.assertRegex(bound, r"bool Ended\(long minTicks, out long left\) \{\s*left = 0;\s*if \(Cause != 0\) \{ return true; \}\s*long cap = capMs - sw\.ElapsedMilliseconds;\s*"
                                r"long end = notAfter > 0 \? notAfter - DateTime\.UtcNow\.Ticks : long\.MaxValue;\s*if \(cap > 0 && end >= minTicks && Cause == 0\) \{[^}]*return false; \}\s*"
                                r"System\.Threading\.Interlocked\.CompareExchange\(ref state, end < TimeSpan\.TicksPerMillisecond \? StopDeadline : StopCap, 0\);\s*return true;\s*\}")
        self.assertRegex(bound, r"public bool Over\(\) \{ long left; return Ended\(1, out left\); \}")
        self.assertRegex(bound, r"public int LeftMs\(\) \{ long left; Ended\(TimeSpan\.TicksPerMillisecond, out left\); return ")
        for once in ("ref state,", "sw.Elapsed", "UtcNow", "while (", "return Ended("):   # one writer, one read of each clock, and the wait's own loop is the only one
            self.assertEqual(bound.count(once), 1, once)
        self.assertNotIn("for (", bound)

    def test_r4_p7_a3_the_own_walk_skips_a_folder_that_vanished_and_follows_nesting(self) -> None:
        """r4 (pass 7 A3 fix) behaviour: the per-folder walk still finds a spec linked five folders down (a subfolder that vanishes before its descent is skipped by
        Guarded's skipGone, pinned structurally above; that race cannot be scheduled from here)."""
        spec = self.case / "spec-p7a3.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        deep = self.case / "deep-p7a3"
        leaf = deep / "1" / "2" / "3" / "4" / "5"
        leaf.mkdir(parents=True)
        os.link(spec, leaf / "y.bin")
        res = self.preflight(f"Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -OutputDeepDirs @('{deep}') -BoundSec 30 | Select-Object state, reason | ConvertTo-Json -Compress")
        self.assertEqual(res["state"], "REFUSED", res)
        self.assertIn("y.bin", res["reason"])

    def test_r4_p7_a1_a_nan_generator_arg_is_refused(self) -> None:
        """adversary pass 7 (2d0811a0) A1: generatorArgs "NaN" casts to a NaN double and both range comparisons are false, so it passed the r4 table while the generator's binder
        refuses it after venue admission. The check is now written as "inside", so NaN (and +/-Infinity) is outside."""
        for member in ("cpuQuiescenceThresholdPercent", "cudaLaunchTimingMinMs"):
            for v in ("NaN", "Infinity", "-Infinity"):
                with self.subTest(member=member, value=v):
                    self.assertNotEqual(self.spec_refusal({**VALID_SPEC, "generatorArgs": {member: v}})["code"], "")

    def test_r4_p7_a4_a_judged_identity_replaced_before_the_census_is_refused_in_the_pass(self) -> None:
        """adversary pass 7 (2d0811a0) A4 (blocker): the census compared outputs with the identities at the spec paths NOW; the judged identity was merged only after it
        returned OK. A spec renamed aside and replaced by identical bytes on a new identity, with RunDir\\gate.log a hard link to the ORIGINAL (judged) file, passed, and the
        probe appended into the judged bytes. -JudgedKeys joins the comparison, so it is REFUSED before CHAIN_START; the chain passes every planned identity."""
        spec = self.case / "spec-p7a4.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rd = self.case / "rd-p7a4"
        rd.mkdir()
        judged = self.preflight(f"(Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec 30).identity | ConvertTo-Json -Compress")
        aside = self.case / "spec-p7a4.aside.json"
        spec.rename(aside)
        spec.write_bytes(aside.read_bytes())
        os.link(aside, rd / "gate.log")
        res = self.preflight(f"Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -OutputTopDirs @('{rd}') -OutputTopPatterns @('^gate\\.log\\z') -BoundSec 30 "
                             f"-JudgedKeys @('{judged}') -JudgedPaths @('{spec}') | Select-Object state, reason, specKeys | ConvertTo-Json -Compress")
        self.assertEqual(res["state"], "REFUSED", res)
        self.assertIn("gate.log", res["reason"])
        self.assertIn("whose bytes were judged", res["reason"])
        res = self.preflight(f"Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -BoundSec 30 -JudgedKeys @('{judged}', '') | Select-Object state, specKeys | ConvertTo-Json -Compress")
        self.assertEqual(res["state"], "OK")
        self.assertIn(judged, res["specKeys"])
        self.assertIn("-JudgedKeys @($plan | ForEach-Object { [string]$_.specIdentity })", RUNNER.read_text(encoding="utf-8"))

    def test_r4_p6_a7_the_guarded_walk_still_finds_every_file_under_a_deep_folder(self) -> None:
        """r4 (A7 fix) behaviour: the guarded recursive walk lists what Directory.EnumerateFiles(AllDirectories) listed -- a spec hard-linked three folders down, under a
        hidden + system subfolder, is still the chain output; a deep tree with no spec in it is OK; a spec read larger than one buffer keeps every byte."""
        spec = self.case / "spec-a7.json"
        spec.write_text(json.dumps(VALID_SPEC) + " " * 200000, encoding="utf-8")   # > 2 x 81920: several buffer reads
        deep = self.case / "deep-a7"
        hidden = deep / "a" / "h"
        (hidden / "c").mkdir(parents=True)
        (deep / "empty1" / "empty2").mkdir(parents=True)
        subprocess.run(["attrib", "+h", "+s", str(hidden)], check=True, capture_output=True)
        os.link(spec, hidden / "c" / "x.bin")
        res = self.preflight(f"$c = Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -OutputDeepDirs @('{deep}') -BoundSec 30; $r = Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec 30; "
                             "@{ state = $c.state; reason = $c.reason; read = $r.state; n = $r.bytes.Length } | ConvertTo-Json -Compress")
        self.assertEqual(res["state"], "REFUSED", res)
        self.assertIn("x.bin", res["reason"])
        self.assertEqual((res["read"], res["n"]), ("OK", spec.stat().st_size))
        (hidden / "c" / "x.bin").unlink()
        res = self.preflight(f"Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -OutputDeepDirs @('{deep}') -BoundSec 30 | Select-Object state | ConvertTo-Json -Compress")
        self.assertEqual(res["state"], "OK")

    def test_r4_p6_a10_a_not_after_that_is_not_a_datetime_is_never_no_end(self) -> None:
        """adversary pass 6 advisory A10 (minor, a5eb9774): -NotAfterUtc is untyped and the converter mapped any non-DateTime (a string) to 0, which the native code reads as
        NO absolute end, so a read or census whose end had passed ran and returned OK. A string is now read as a UTC time (invariant culture), and one that cannot be read is
        an end already passed (TIMEOUT, no read), never no end."""
        spec = self.case / "spec-a10.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        past, future = "2000-01-01T00:00:00Z", "2999-01-01T00:00:00Z"
        res = self.preflight(
            f"$o = [ordered]@{{}}; foreach ($n in @('{past}', 'not-a-time', '{future}')) {{ "
            f"$o['read ' + $n] = (Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec 30 -NotAfterUtc $n).state; "
            f"$o['census ' + $n] = (Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -BoundSec 30 -NotAfterUtc $n).state }}; "
            f"$o['read null'] = (Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec 30 -NotAfterUtc $null).state; $o | ConvertTo-Json -Compress")
        self.assertEqual(res, {f"read {past}": "TIMEOUT", f"census {past}": "TIMEOUT", "read not-a-time": "TIMEOUT", "census not-a-time": "TIMEOUT",
                               f"read {future}": "OK", f"census {future}": "OK", "read null": "OK"})

    def test_r2_p2_a1_names_the_chain_never_writes_are_not_outputs(self) -> None:
        """r2 adversary pass 2 A1: every pattern applied to every folder, so a spec hard-linked to <RunDir>\\chain.log while -ChainLog is elsewhere, to <SheetCopyDir>\\gate.log, or to
        a sheet of a leg this plan does not run was refused, though the chain never writes those names."""
        sheets = self.case / "sheets-p2a1"
        sheets.mkdir()
        for label in ("rundir-chain-log", "sheet-dir-gate-log", "sheet-of-another-leg"):
            with self.subTest(label):
                spec = self.case / f"spec-{label}.json"
                spec.write_text(json.dumps({**VALID_SPEC, "legId": f"fx-{label}"}), encoding="utf-8")
                rd = self.case / f"lane-p2a1-{label}"
                rd.mkdir()
                other = {"rundir-chain-log": rd / "chain.log", "sheet-dir-gate-log": sheets / "gate.log", "sheet-of-another-leg": sheets / "sheet-other-bachelor-cpu-cinematic.png"}[label]
                other.unlink(missing_ok=True)
                os.link(spec, other)
                r = self.run_chain(rd, [spec], "-NoSupplementary", "-ChainLog", str(self.case / f"actual-{label}.log"), "-SheetCopyDir", str(sheets))
                other.unlink()
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertEqual([l["status"] for l in chain_result(r.stdout)["legs"]], ["RAN"])

    def test_r2_p2_a2_a_strip_name_or_a_directory_at_a_sheet_name_that_holds_the_spec_is_refused(self) -> None:
        """r2 adversary pass 2 A2: the census matched files only and only sheet-*.png: a hard link of the spec at strip-<legId>-...png, or inside a DIRECTORY named like the sheet
        (a copy to an existing directory writes inside it), passed and the leg's copy could overwrite the spec."""
        for label in ("strip-name", "directory-at-sheet-name"):
            with self.subTest(label):
                spec = self.case / f"spec-p2a2-{label}.json"
                spec.write_text(json.dumps({**VALID_SPEC, "legId": f"fx-p2a2-{label}"}), encoding="utf-8")
                sheets = self.case / f"sheets-p2a2-{label}"
                sheets.mkdir()
                if label == "strip-name":
                    os.link(spec, sheets / f"strip-fx-p2a2-{label}-bachelor-cuda-a669e33e-20261204121530.png")   # (r8: the blank -Backend runs cuda)
                else:
                    d = sheets / f"sheet-fx-p2a2-{label}-bachelor-cuda-cinematic.png"
                    d.mkdir()
                    os.link(spec, d / "sheet.png")
                before = spec.read_bytes()
                rd = self.case / f"lane-p2a2-{label}"
                r = self.run_chain(rd, [spec], "-NoSupplementary", "-SheetCopyDir", str(sheets))
                self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_IS_CHAIN_OUTPUT", spec)
                self.assertEqual(spec.read_bytes(), before)

    def test_r2_p2_a4_the_read_answers_the_identity_it_read_through(self) -> None:
        """r2 adversary pass 2 A4: the census protected only the identity it saw at the spec's path, not the one whose bytes were judged (a file renamed aside and back between them).
        The read now answers the identity of the handle it read through, and the chain's protected set holds both."""
        spec = self.case / "spec-p2a4.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        res = self.preflight(f"$r = Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec 30; $c = Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -BoundSec 30; "
                             "@{ read = [string]$r.identity; census = [string]@($c.specKeys)[0] } | ConvertTo-Json -Compress")
        self.assertRegex(res["read"], r"^[0-9a-f]{8}:[0-9a-f]{16}$", res)
        self.assertEqual(res["read"], res["census"])
        self.assertIn("@($plan | ForEach-Object { [string]$_.specIdentity })", RUNNER.read_text(encoding="utf-8"))

    def test_r2_p2_a7_scale_and_backend_values_the_generator_refuses_are_refused_in_preflight(self) -> None:
        """r2 adversary pass 2 A7: scaleFactor 0 or 17, acceptedEffectiveScale 17 and a backend outside cuda/cpu passed the shared gate, though the playback generator
        ([ValidateRange(1, 16)] ScaleFactor, [ValidateRange(-1, 16)] ExpectedScaleRequest) and the leg's [ValidateSet('cuda', 'cpu')] refuse them before anything is submitted."""
        cases = (("scale-0", {**VALID_SPEC, "scaleFactor": 0}, "cpu"), ("scale-17", {**VALID_SPEC, "scaleFactor": 17}, "cpu"),
                 ("accepted-17", {**VALID_SPEC, "scaleFactor": 1, "acceptedEffectiveScale": {"cpu": 17}}, "cpu"), ("bogus-backend", {**VALID_SPEC, "backends": ["bogus"]}, ""))
        for label, spec, be in cases:
            with self.subTest(label):
                self.assertNotEqual(self.spec_refusal(spec, be)["code"], "", label)
        for label, spec in (("scale-16", {**VALID_SPEC, "scaleFactor": 16}), ("accepted-minus-1", {**VALID_SPEC, "acceptedEffectiveScale": {"cpu": -1}})):
            with self.subTest(label):
                self.assertEqual(self.spec_refusal(spec)["code"], "", label)

    def test_r2_adv_a5_the_supplementary_digest_check_is_the_last_step_before_the_claim(self) -> None:
        """r2 adversary A5: the re-read and digest compare ran before the idle, share and staged-build reads, so bytes swapped during the staged lookup were claimed and probed for.
        The bounded re-read now sits after every one of those reads, immediately before Request-VenueClaim."""
        text = RUNNER.read_text(encoding="utf-8")
        core = text[text.index("function Invoke-SupplementaryCore("):text.index("function Invoke-Supplementary(")]
        order = [core.index(s) for s in ("Get-VenueSupplementaryIdle -Venue $suppVenue -ClaimDir $ClaimDir\n", "Get-VenueStagedBuildManifest", "$sRead = Read-VenueLegSpecBytesWithin",
                                         "'SPEC_CHANGED_AFTER_PLAN'", "$req = Request-VenueClaim")]
        self.assertEqual(order, sorted(order), "the digest compare is not the last read before the ultra-magnus claim")

    def test_r2_adv_a7_a_schema_that_is_not_one_string_is_refused(self) -> None:
        """r2 adversary A7: `$spec.schema -ne '<v1>'` with a collection on the left filters instead of comparing, so [] and an array of the right string passed the shared gate."""
        for label, schema in (("empty-array", []), ("array-of-v1", ["mlv-app/dual-venue-leg/v1", "mlv-app/dual-venue-leg/v1"]), ("one-v1-in-array", ["mlv-app/dual-venue-leg/v1"])):
            with self.subTest(label):
                self.assertEqual(self.spec_refusal({**VALID_SPEC, "schema": schema})["code"], "LEG_SPEC_INVALID")
        self.assertEqual(self.spec_refusal(VALID_SPEC)["code"], "")

    def test_r1_adv3_a8_a_sheet_copy_destination_that_is_the_spec_is_refused(self) -> None:
        """r1 adversary pass 3 A8: -SheetCopyDir was left out of the identity census, so a sheet destination the look leg copies over with -Force could be the spec."""
        spec = self.case / "spec-a8.json"
        spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-a8"}), encoding="utf-8")
        sheets = self.case / "sheets"
        sheets.mkdir()
        os.link(spec, sheets / "sheet-fx-a8-bachelor-cuda-cinematic.png")   # (r8: the blank -Backend runs cuda, VALID_SPEC's first listed backend)
        before = spec.read_bytes()
        rd = self.case / "lane-r1-A8"
        r = self.run_chain(rd, [spec], "-NoSupplementary", "-SheetCopyDir", str(sheets))
        self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_IS_CHAIN_OUTPUT", spec)
        self.assertEqual(spec.read_bytes(), before)

    def test_r1_adv3_a9_a_play_window_the_leg_refuses_is_refused_in_preflight(self) -> None:
        """r1 adversary pass 3 A9: playSeconds 9 (under the lowest floor any clip admits: Invoke-VenueLeg PLAY_WINDOW_TOO_SHORT) and 3601 (over the generator's 10..3600) passed
        the shared predicate, so a probe, a claim or a lease was spent on a leg that refuses before it generates anything."""
        for ps, code in ((9, "LEG_SPEC_INVALID"), (3601, "LEG_SPEC_INVALID"), (10, ""), (3600, "")):
            with self.subTest(playSeconds=ps):
                self.assertEqual(self.spec_refusal({**VALID_SPEC, "playSeconds": ps})["code"], code)

    # ---------------------------------------------------------------- r4 (adversary pass 6 on a5eb9774, A1, and its sibling sweep)
    def spec_refusals(self, specs: list[tuple[dict, str]], backend: str = "cpu") -> list[str]:
        """One pwsh for many specs: the preflight code of each (spec, planned leg type), in order."""
        paths = []
        for k, (spec, planned) in enumerate(specs):
            p = self.case / f"judged-batch-{k}.json"
            p.write_text(json.dumps(spec), encoding="utf-8")
            paths.append(f"$cs.Add([string[]]@('{p}', '{planned}'))")   # (one Add per case: a lone @(@(a, b)) would unroll to two strings)
        body = ("$cs = [Collections.Generic.List[object]]::new(); " + "; ".join(paths) + "; "
                "$out = [Collections.Generic.List[string]]::new(); foreach ($c in $cs) { $b = [IO.File]::ReadAllBytes($c[0]); "
                f"$out.Add([string](Get-VenueLegSpecRefusal -Bytes $b -Path $c[0] -Backend '{backend}' -PlannedLegType $c[1]).code) }}; ConvertTo-Json -InputObject @($out) -Compress")
        return list(self.preflight(body))

    def test_r4_p6_a1_export_play_window_outside_the_export_generator_range_is_refused(self) -> None:
        """adversary pass 6 A1 (a5eb9774): an export spec skipped the play-window upper bound, so playSeconds 3601 passed preflight and a probe, claim or lease was spent
        before export-stage-job.ps1 ([ValidateRange(10, 3600)] PlaySeconds, which the started leg forwards) refused it. The oracle is the generator's own range, read from source."""
        lo, hi = generator_ranges(EXPORT_GEN)["PlaySeconds"][1:]
        self.assertEqual((lo, hi), (10, 3600), "export-stage-job.ps1 PlaySeconds range moved: re-derive this test's bounds")
        export_spec = json.loads((DV / "legs" / "m16-1243-export-prores.json").read_text(encoding="utf-8"))
        values = (lo - 1, lo, 20, hi, hi + 1, 7200)
        codes = self.spec_refusals([({**export_spec, "playSeconds": v}, "export") for v in values])
        for v, code in zip(values, codes):
            with self.subTest(playSeconds=v):
                self.assertEqual(code != "", not (lo <= v <= hi), f"playSeconds {v}: code {code!r}")

    def test_r4_p6_a1_playback_generator_args_outside_the_generator_range_are_refused(self) -> None:
        """adversary pass 6 A1 (a5eb9774) and its sibling sweep: generatorArgs.cpuQuiescenceThresholdPercent 0.05 (the schema admits > 0) passed preflight, though
        playback-attr-3-cuda-job.ps1 [ValidateRange(0.1, 100.0)] refuses what Invoke-VenueLeg forwards, after the chain spent a probe and a claim. The same held for every
        numeric generatorArgs member the leg forwards whose generator range the shape check does not enforce (swapInterval, rawPrefetchDecoders, playbackMaxThreads,
        cudaLaunchTimingMinMs, scopeIntervalMs, playbackRenderLookaheadFrames). DIFFERENTIAL: generated values against an exact Fraction oracle built from the
        generator's own [ValidateRange] and the leg's own cast; every value the generator refuses must be refused in preflight."""
        ranges = generator_ranges(PLAYBACK_GEN)
        leg = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        rng = random.Random(20261205)
        cases: list[tuple[str, object, bool]] = []
        for member, (param, cast) in PLAYBACK_FORWARDED_NUMERIC_ARGS.items():
            # the leg forwards the member with this cast (the oracle's premise), and the generator bounds the parameter
            self.assertRegex(leg, re.escape(f"$gen['{param}'] = [{cast}]$spec.generatorArgs.{member}"), member)
            ptype, lo, hi = ranges[param]
            self.assertEqual(ptype, cast, member)
            step = Fraction(1) if cast == "int" else Fraction(1, 1000)
            vals: list[object] = [lo - step, lo, hi, hi + step, lo - 7 * step, hi + 7 * step]
            vals += [Fraction(rng.randint(int((lo - 5) * 100), int((hi + 5) * 100)), 100) for _ in range(6)]
            for f in vals:
                v: object = int(f) if cast == "int" and Fraction(f).denominator == 1 else float(f)
                as_cast = Fraction(round(v)) if cast == "int" else Fraction(v)   # PowerShell [int] rounds half to even, as Python round() does
                cases.append((member, v, not (Fraction(lo) <= as_cast <= Fraction(hi))))
        specs = []
        for member, v, _ in cases:
            ga: dict[str, object] = {member: v}
            if member in ("reconOmpThreads", "prepOmpThreads"):
                ga = {"reconOmpThreads": 1, "prepOmpThreads": 1, member: v}   # both or neither (the shape check)
            if member == "playbackRenderLookaheadFrames":
                ga["forceLookAssist"] = True   # the leg forwards it only on a forced-look speed leg
            specs.append(({**VALID_SPEC, "generatorArgs": ga}, "playback"))
        codes = self.spec_refusals(specs)
        for (member, v, gen_refuses), code in zip(cases, codes):
            if gen_refuses:
                with self.subTest(member=member, value=v):
                    self.assertNotEqual(code, "", f"generatorArgs.{member} {v} is refused by the playback generator but passed preflight")
        # values the generator, the schema and the shape check all accept still pass (no over-refusal)
        ok = [({**VALID_SPEC, "generatorArgs": ga}, "playback") for ga in (
            {"cpuQuiescenceThresholdPercent": 0.1}, {"cpuQuiescenceThresholdPercent": 100}, {"swapInterval": 0}, {"swapInterval": 1}, {"rawPrefetchDecoders": 4},
            {"playbackMaxThreads": 20}, {"cudaLaunchTimingMinMs": 10000}, {"scopeIntervalMs": 1000}, {"forceLookAssist": True, "playbackRenderLookaheadFrames": 3},
            {"playbackRenderLookaheadFrames": 9})]   # (no forceLookAssist: the leg does not forward it, so it is not judged here)
        self.assertEqual(self.spec_refusals(ok), [""] * len(ok))
        # an export leg's threshold is judged by ITS generator (export-stage-job.ps1: > 0 and <= 100), so 0.05 still passes there
        export_spec = json.loads((DV / "legs" / "m16-1243-export-prores.json").read_text(encoding="utf-8"))
        self.assertEqual(self.spec_refusals([({**export_spec, "generatorArgs": {"cpuQuiescenceThresholdPercent": 0.05}}, "export")]), [""])

    def test_r4_p6_a1_the_preflight_table_is_the_generator_ranges(self) -> None:
        """r4: the preflight's generator-argument table names exactly the forwarded numeric members, each with the generator's own parameter, cast and bounds."""
        table = self.preflight("& (Get-Module VenueLegSpecPreflight) { $script:VenuePlaybackGeneratorArgRanges.GetEnumerator() | ForEach-Object { "
                               "[pscustomobject]@{ member = $_.Key; param = $_.Value[0]; cast = $_.Value[1]; lo = [string]$_.Value[2]; hi = [string]$_.Value[3] } } } | ConvertTo-Json -Compress")
        ranges = generator_ranges(PLAYBACK_GEN)
        got = {t["member"]: (t["param"], t["cast"], float(t["lo"]), float(t["hi"])) for t in table}
        want = {m: (p, c, float(ranges[p][1]), float(ranges[p][2])) for m, (p, c) in PLAYBACK_FORWARDED_NUMERIC_ARGS.items()}
        self.assertEqual(got, want)

    def test_r2_adv_a11_an_omitted_output_list_is_an_empty_one(self) -> None:
        """r2 adversary A11 (minor): with every output list omitted the census read FAILED (a null list reached the native pass)."""
        spec = self.case / "spec-a11.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        self.assertEqual(self.preflight(f"Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -BoundSec 30 | Select-Object state | ConvertTo-Json -Compress")["state"], "OK")

    def test_efvls_r3_a9_an_expired_deadline_with_a_valid_plan_still_exits_3_with_chain_result(self) -> None:
        """EFVLS r3 A9 (NOT-ON-MASTER; a guard for this card's GOAL): a deadline already past never becomes a usage refusal. With no room to read, the spec is not read and the
        plan falls through to the existing guard: exit 3, CHAIN_RESULT with every leg NOT_RUN DEADLINE, no probe."""
        rd = self.case / "lane-A9"
        r = self.run_chain(rd, [self.specs[0], self.specs[1]], deadline_sec=-60)
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual([(l["status"], l["verdict"]) for l in res["legs"]], [("NOT_RUN", "DEADLINE")] * 2)
        self.assertIn("LEG 01-fx-a-spec NOT_RUN DEADLINE reason=deadline-before-leg", r.stdout)
        self.assertEqual(self.quiet_calls(), [])
        self.assertEqual(self.claim_attempts(), [], "no claim may even be requested (r2 pass 4 A2)")

    # ---------------------------------------------------------------- EXIT 6
    def test_exit6_not_measured_leg_is_not_run_and_the_chain_stops(self) -> None:
        rd = self.case / "lane-U"
        r = self.run_chain(rd, [self.specs[0], self.specs[1]], env=self.env(FAKE_QUIET_MODES="UNKNOWN"))
        self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
        self.assertEqual(self.leg_calls(), [], "a leg ran on a venue that was not measured")
        log = self.chain_log(rd)
        self.assertTrue(any(re.match(r"^\S+Z LEG 01-fx-a-spec NOT_RUN VENUE_QUIET_UNKNOWN reason=probe-failed phase=pre-claim", l) for l in log), log)
        self.assertTrue(any(re.match(r"^\S+Z LEG 02-fx-b-spec NOT_RUN VENUE_QUIET_UNKNOWN reason=chain-stopped", l) for l in log), log)
        res = chain_result(r.stdout)
        self.assertEqual((res["exitCode"], res["stopReason"], res["ran"], res["notRun"]), (6, "VENUE_QUIET_UNKNOWN", 0, 2))
        self.assertFalse(self.claim_path.exists())

    def test_exit6_under_the_claim_and_on_unknown_continue(self) -> None:
        rd = self.case / "lane-C"
        # leg 1: pre-claim QUIET, under-claim UNKNOWN -> NOT_RUN; leg 2: QUIET, QUIET -> RAN; exit stays 6
        r = self.run_chain(rd, [self.specs[0], self.specs[1]], "-OnUnknown", "Continue", env=self.env(FAKE_QUIET_MODES="QUIET,UNKNOWN,QUIET,QUIET"))
        self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual([(l["status"], l["verdict"]) for l in res["legs"]], [("NOT_RUN", "VENUE_QUIET_UNKNOWN"), ("RAN", "QUIET")])
        self.assertEqual([c.split()[2] for c in self.leg_calls() if c.startswith("START")], ["fx-b.json"])
        self.assertTrue(any("LEG 01-fx-a-spec NOT_RUN VENUE_QUIET_UNKNOWN reason=probe-failed phase=under-claim" in l for l in self.chain_log(rd)))
        self.assertFalse(self.claim_path.exists(), "the claim was not released after an under-claim UNKNOWN")

    def test_unmeasured_shapes_other_than_exit6_are_not_run_either(self) -> None:
        for mode, reason in (("NOVERDICT", "exit0-without-verdict"), ("ODD", "undocumented-exit-9")):
            with self.subTest(mode=mode):
                self.leg_log.unlink(missing_ok=True)
                rd = self.case / f"lane-{mode}"
                r = self.run_chain(rd, [self.specs[0]], env=self.env(FAKE_QUIET_MODES=mode))
                self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
                self.assertEqual(self.leg_calls(), [])
                self.assertTrue(any(f"NOT_RUN VENUE_QUIET_UNKNOWN reason={reason}" in l for l in self.chain_log(rd)))

    def test_mutation_exit6_not_honoured_runs_the_leg(self) -> None:
        mut = self.mutated_runner(".verdict -ceq 'VENUE_QUIET_UNKNOWN') {", ".verdict -ceq 'NEVER') {", count=2)
        rd = self.case / "lane-M6"
        self.run_chain(rd, [self.specs[0]], runner=mut, env=self.env(FAKE_QUIET_MODES="UNKNOWN"))
        self.assertTrue(any(c.startswith("START") for c in self.leg_calls()), "the mutant should have run the leg on an unmeasured venue")

    def test_gate_unreadable_stops_with_exit4(self) -> None:
        rd = self.case / "lane-G"
        r = self.run_chain(rd, [self.specs[0]], env=self.env(FAKE_QUIET_MODES="UNREADABLE"))
        self.assertEqual(r.returncode, 4, r.stdout + r.stderr)
        self.assertEqual(self.leg_calls(), [])

    # ---------------------------------------------------------------- COOLDOWN_UNMET + preLoad classification
    def test_cooldown_unmet_still_runs_and_each_leg_line_carries_verdict_and_preload(self) -> None:
        rd = self.case / "lane-P"
        env = self.env(FAKE_QUIET_MODES="COOLDOWN,COOLDOWN,QUIET,QUIET,QUIET,QUIET", FAKE_LEG_PRELOADS="29.6,20.2,43.9")
        r = self.run_chain(rd, self.specs, env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        got = [(l["verdict"], l["preLoadMean"], l["class"]) for l in res["legs"]]
        self.assertEqual(got, [("COOLDOWN_UNMET", 29.6, "COOLDOWN_UNMET"), ("QUIET", 20.2, "QUIET_PRELOAD_OK"), ("QUIET", 43.9, "QUIET_PRELOAD_HIGH")])
        ran = [l for l in self.chain_log(rd) if " RAN " in l]
        self.assertIn("verdict=COOLDOWN_UNMET quietMean=32.0 preLoadMean=29.6 class=COOLDOWN_UNMET", ran[0])

    def test_a_leg_whose_smoke_host_load_is_unknown_is_never_a_counted_class(self) -> None:
        # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1: pre-load 5 % on every leg; the first leg's smoke hostLoad was not collected (CimException). RED: QUIET_PRELOAD_OK.
        rd = self.case / "lane-HL"
        env = self.env(FAKE_QUIET_MODES="QUIET,QUIET,QUIET,QUIET,QUIET,QUIET", FAKE_LEG_PRELOADS="5.0,5.0,5.0", FAKE_LEG_HOSTLOADS="cim,quiet,quiet")
        r = self.run_chain(rd, self.specs, env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        got = [(l["class"], l.get("hostLoadState"), l.get("hostLoadProvisional")) for l in res["legs"]]
        self.assertEqual(got, [("HOSTLOAD_PROVISIONAL", "unknown", True)] + [("QUIET_PRELOAD_OK", "quiet", False)] * 2)
        ran = [l for l in self.chain_log(rd) if " RAN " in l]
        self.assertIn("class=HOSTLOAD_PROVISIONAL hostLoadState=unknown hostLoadProvisional=True", ran[0])
        self.assertIn("class=QUIET_PRELOAD_OK hostLoadState=quiet hostLoadProvisional=False", ran[1])
        rid = Path(res["legs"][0]["receipt"]).stem
        self.assertTrue(any(f"REFERENCE_PROVISIONAL leg={rid} reason=hostload-unknown" in l for l in self.chain_log(rd)), self.chain_log(rd))

    def test_r6_b2_an_export_shaped_receipt_in_a_playback_leg_is_never_a_counted_class(self) -> None:
        # sol r5 B2, its input: a playback leg (its spec plans no export) whose receipt slot holds the production schema shaped as an export receipt
        # (scale/display null, prores, 64 zeroes, verdict null, no identity, no playback hashes), a CIM-failed smoke result and pre-load 5.
        # RED: not-applicable and QUIET_PRELOAD_OK. The exemption now comes only from the planned leg type.
        rd = self.case / "lane-EXPSHAPE"
        env = self.env(FAKE_QUIET_MODES="QUIET,QUIET,QUIET,QUIET,QUIET,QUIET", FAKE_LEG_PRELOADS="5.0,5.0,5.0", FAKE_LEG_HOSTLOADS="expshape,quiet,quiet")
        r = self.run_chain(rd, self.specs, env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        got = [(l["class"], l.get("hostLoadState"), l.get("hostLoadProvisional")) for l in res["legs"]]
        self.assertEqual(got, [("HOSTLOAD_PROVISIONAL", "unknown", True)] + [("QUIET_PRELOAD_OK", "quiet", False)] * 2)
        rid = Path(res["legs"][0]["receipt"]).stem
        self.assertTrue(any(f"REFERENCE_PROVISIONAL leg={rid} reason=hostload-unknown" in l for l in self.chain_log(rd)), self.chain_log(rd))

    def test_residue_r2_a5_a_receipt_and_result_swapped_in_together_after_the_leg_read_unknown(self) -> None:
        # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2, adversary-07b6a932.json A5, its input: a playback leg with pre-load 5 and an uncollected smoke result prints its
        # receipt path; then the receipt and result.json are replaced by a quiet pair that binds itself. RED: QUIET_PRELOAD_OK (the chain read the swapped pair).
        rd = self.case / "lane-SWAP"
        env = self.env(FAKE_QUIET_MODES="QUIET,QUIET,QUIET,QUIET,QUIET,QUIET", FAKE_LEG_PRELOADS="5.0,5.0,5.0", FAKE_LEG_HOSTLOADS="cim,cim,cim", FAKE_LEG_SWAP_RECEIPT="1")
        r = self.run_chain(rd, self.specs, env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        got = [(l["class"], l.get("hostLoadState"), l.get("hostLoadProvisional")) for l in res["legs"]]
        self.assertEqual(got, [("HOSTLOAD_PROVISIONAL", "unknown", True)] * 3)

    def test_mr1_a4_the_host_load_read_gets_what_is_left_before_the_deadline_not_a_fresh_20_seconds(self) -> None:
        # adversary-55dcf49e.json A4, its input class: the final leg ends at or past -DeadlineUtc and its result.json read would have a whole fresh 20 s. RED on 55dcf49e: the chain called
        # Get-VenueLegHostLoad with no -ReadTimeoutSec (the reader's own 20 s default), read the (quiet) result past the deadline and counted the leg QUIET_PRELOAD_OK. Now the read is bounded by
        # what is left before the deadline (the lease batch's rule): none left, so it is not started and the standing is unknown, provisional, never counted. The control (a deadline far
        # off) still reads quiet.
        rd = self.case / "lane-DL"
        env = self.env(FAKE_QUIET_MODES="QUIET,QUIET,QUIET", FAKE_LEG_PRELOADS="5.0", FAKE_LEG_HOSTLOADS="quiet", FAKE_LEG_SLEEP="14")
        r = self.run_chain(rd, self.specs[:1], env=env, deadline_sec=10)
        res = chain_result(r.stdout)
        ran = [l for l in res["legs"] if l.get("status") == "RAN"]
        self.assertEqual(len(ran), 1, r.stdout + r.stderr)
        self.assertEqual((ran[0]["class"], ran[0].get("hostLoadState"), ran[0].get("hostLoadProvisional")), ("HOSTLOAD_PROVISIONAL", "unknown", True), r.stdout)
        chain = (RUNNER).read_text(encoding="utf-8")
        # R4-NARROW-1 r2 (adversary-6596e055.json A4): the reader is handed the absolute UTC deadline, never a remainder sampled before a pause
        self.assertIn("-ExpectReceiptSha256 $receiptSha -ReadTimeoutSec 20.0 -CallDeadlineUtc $deadline", chain)

    # BACHELOR-VENUE-FOREIGN-FLOOR-FAST-FAIL-1: Wait-VenueQuiet's FOREIGN_FLOOR early exit prints a typed line and then the same COOLDOWN_UNMET line; the chain must
    # still classify the leg COOLDOWN_UNMET (contended, never counted), never QUIET_PRELOAD_* and never VENUE_QUIET_UNKNOWN.
    def test_a_foreign_floor_early_exit_is_still_a_cooldown_unmet_leg(self) -> None:
        rd = self.case / "lane-FF"
        env = self.env(FAKE_QUIET_MODES="FOREIGN,FOREIGN,FOREIGN,FOREIGN,FOREIGN,FOREIGN", FAKE_LEG_PRELOADS="5.0,5.0,5.0")
        r = self.run_chain(rd, self.specs, env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        got = [(l["verdict"], l["quietMean"], l["class"]) for l in res["legs"]]
        self.assertEqual(got, [("COOLDOWN_UNMET", 32.0, "COOLDOWN_UNMET")] * 3, "a low preLoad must not promote an early-exit leg to a counted class")
        ran = [l for l in self.chain_log(rd) if " RAN " in l]
        self.assertIn("verdict=COOLDOWN_UNMET quietMean=32.0 preLoadMean=5.0 class=COOLDOWN_UNMET", ran[0])
        self.assertNotIn("VENUE_QUIET_UNKNOWN", r.stdout)

    # r3 (Sol r2 blocker): a PRE-claim FOREIGN_FLOOR keeps the leg contended even when the later under-claim probe reads QUIET. Probe order per leg is pre-claim then under-claim.
    def test_a_pre_claim_foreign_floor_keeps_the_leg_contended_when_the_under_claim_probe_is_quiet(self) -> None:
        rd = self.case / "lane-FFQ"
        env = self.env(FAKE_QUIET_MODES="FOREIGN,QUIET,FOREIGN,QUIET,FOREIGN,QUIET", FAKE_LEG_PRELOADS="5.0,5.0,5.0")
        r = self.run_chain(rd, self.specs, env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        got = [(l["verdict"], bool(l.get("preClaimForeignFloor")), l["class"]) for l in res["legs"]]
        self.assertEqual(got, [("QUIET", True, "COOLDOWN_UNMET")] * 3, "a pre-claim FOREIGN_FLOOR must not be promoted to a counted class by a later QUIET probe")
        ran = [l for l in self.chain_log(rd) if " RAN " in l]
        self.assertIn("verdict=QUIET quietMean=5.0 preLoadMean=5.0 class=COOLDOWN_UNMET", ran[0])
        self.assertIn("preClaimForeignFloor=1", ran[0])

    # r4 (Sol r3 blocker): the FOREIGN_FLOOR marker is sticky across a GATE_BUSY retry of the SAME leg. Probe order: attempt 1 pre-claim FOREIGN, under-claim BUSY (claim
    # released, leg retried); attempt 2 pre-claim QUIET, under-claim QUIET with a low preLoad. The leg stays contended; the next leg starts clean.
    def test_a_foreign_floor_survives_a_gate_busy_retry_of_the_same_leg_and_does_not_leak_to_the_next_leg(self) -> None:
        rd = self.case / "lane-FFB"
        env = self.env(FAKE_QUIET_MODES="FOREIGN,BUSY,QUIET,QUIET,QUIET,QUIET", FAKE_LEG_PRELOADS="5.0,5.0")
        r = self.run_chain(rd, self.specs[:2], env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        got = [(l["verdict"], bool(l.get("preClaimForeignFloor")), l["class"]) for l in res["legs"]]
        self.assertEqual(got, [("QUIET", True, "COOLDOWN_UNMET"), ("QUIET", False, "QUIET_PRELOAD_OK")], "a FOREIGN_FLOOR seen on an attempt that ended GATE_BUSY must keep that leg (and only that leg) contended")
        ran = [l for l in self.chain_log(rd) if " RAN " in l]
        self.assertIn("class=COOLDOWN_UNMET", ran[0])
        self.assertIn("preClaimForeignFloor=1", ran[0])
        self.assertIn("class=QUIET_PRELOAD_OK", ran[1])
        self.assertNotIn("ForeignFloor=1", ran[1])

    def test_a_gate_busy_retry_that_never_saw_a_foreign_floor_is_still_a_counted_leg(self) -> None:
        rd = self.case / "lane-QBQ"
        env = self.env(FAKE_QUIET_MODES="QUIET,BUSY,QUIET,QUIET", FAKE_LEG_PRELOADS="5.0")
        r = self.run_chain(rd, self.specs[:1], env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual([(bool(l.get("preClaimForeignFloor")), l["class"]) for l in res["legs"]], [(False, "QUIET_PRELOAD_OK")])

    def test_a_quiet_pre_claim_and_quiet_under_claim_probe_is_still_a_counted_leg(self) -> None:
        rd = self.case / "lane-QQ"
        env = self.env(FAKE_QUIET_MODES="QUIET,QUIET,QUIET,QUIET,QUIET,QUIET", FAKE_LEG_PRELOADS="5.0,5.0,5.0")
        r = self.run_chain(rd, self.specs, env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual([(bool(l.get("preClaimForeignFloor")), l["class"]) for l in res["legs"]], [(False, "QUIET_PRELOAD_OK")] * 3)
        self.assertNotIn("ForeignFloor=1", "\n".join(self.chain_log(rd)))

    def test_a_plain_pre_claim_cooldown_timeout_without_a_foreign_floor_line_keeps_todays_class(self) -> None:
        rd = self.case / "lane-CQ"
        env = self.env(FAKE_QUIET_MODES="COOLDOWN,QUIET,COOLDOWN,QUIET,COOLDOWN,QUIET", FAKE_LEG_PRELOADS="5.0,5.0,5.0")
        r = self.run_chain(rd, self.specs, env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual([(bool(l.get("preClaimForeignFloor")), l["class"]) for l in res["legs"]], [(False, "QUIET_PRELOAD_OK")] * 3, "no FOREIGN_FLOOR line: no behaviour change")

    # ---------------------------------------------------------------- r2: a leg that exits non-zero is never a successful leg
    def test_a_leg_that_exits_nonzero_is_leg_failed_invalid_never_ran(self) -> None:
        rd = self.case / "lane-F"
        r = self.run_chain(rd, self.specs, env=self.env(FAKE_LEG_FAIL_LEAF="fx-b.json", FAKE_LEG_FAIL_CODE="3"))
        self.assertEqual(r.returncode, 7, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual(res["exitCode"], 7)
        self.assertEqual([l["status"] for l in res["legs"]], ["RAN", "LEG_FAILED", "RAN"])
        bad = res["legs"][1]
        self.assertEqual((bad["outcome"], bad["printedOutcome"], bad["legExit"], bad["receipt"]), ("INVALID", "PASS", 3, None))
        self.assertEqual((res["ran"], res["failed"], res["notRun"]), (2, 1, 0))
        log = self.chain_log(rd)
        self.assertEqual(len([l for l in log if " LEG_FAILED exit=3 outcome=INVALID printedOutcome=PASS " in l]), 1, log)
        self.assertFalse([l for l in log if " RAN " in l and "02-fx-b" in l], "a leg that exited non-zero must never get a RAN line")
        self.assertEqual(len([l for l in self.leg_calls() if l.startswith("START")]), 3, "the chain goes on to the next leg")

    def test_exit_zero_legs_are_unchanged_by_the_leg_exit_rule(self) -> None:
        r = self.run_chain(self.case / "lane-F0", self.specs, env=self.env(FAKE_LEG_FAIL_LEAF="no-such-leaf.json", FAKE_LEG_FAIL_CODE="3"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual(([l["status"] for l in res["legs"]], res["failed"]), (["RAN", "RAN", "RAN"], 0))

    def test_a_failed_leg_does_not_mask_exit_6(self) -> None:
        env = self.env(FAKE_QUIET_MODES="UNKNOWN,QUIET,QUIET", FAKE_LEG_FAIL_LEAF="fx-b.json", FAKE_LEG_FAIL_CODE="2")
        r = self.run_chain(self.case / "lane-F6", self.specs[:2], "-OnUnknown", "Continue", env=env)
        self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
        self.assertEqual([l["status"] for l in chain_result(r.stdout)["legs"]], ["NOT_RUN", "LEG_FAILED"])

    def test_mutation_leg_exit_code_ignored_records_the_dead_leg_as_ran(self) -> None:
        runner = self.mutated_runner("if ($legCode -ne 0) {", "if ($false) {", count=1)
        r = self.run_chain(self.case / "lane-FM", self.specs[:2], runner=runner, env=self.env(FAKE_LEG_FAIL_LEAF="fx-b.json", FAKE_LEG_FAIL_CODE="3"))
        res = chain_result(r.stdout)
        self.assertEqual(r.returncode, 0, "the mutant must reproduce the defect: a dead leg and a clean chain exit")
        self.assertEqual([l["status"] for l in res["legs"]], ["RAN", "RAN"])
        self.assertEqual((res["legs"][1]["outcome"], res["legs"][1]["legExit"]), ("PASS", 3))

    # ---------------------------------------------------------------- the claim
    def _stale_case(self, reason: str, pid: int, created: str, expires: datetime) -> None:
        fixture = self.write_claim(pid, created, expires)
        rd = self.case / f"lane-S-{reason}"
        r = self.run_chain(rd, [self.specs[0]])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        broken = [l for l in self.chain_log(rd) if " CLAIM_STALE_BROKEN " in l]
        self.assertEqual(len(broken), 1, broken)
        self.assertIn(f"reason={reason} ownerPid={pid}", broken[0])
        self.assertEqual(chain_result(r.stdout)["legs"][0]["status"], "RAN")
        self.assertFalse(self.claim_path.exists() and self.claim_path.read_text(encoding="utf-8") == fixture)

    def test_stale_claim_dead_pid_is_broken_once(self) -> None:
        p = subprocess.Popen(["cmd", "/c", "exit", "0"]); p.wait()
        self._stale_case("dead-pid", p.pid, "2026-01-01T00:00:00Z", datetime.now(timezone.utc) + timedelta(hours=3))

    def test_stale_claim_reused_pid_is_broken_once(self) -> None:
        created = datetime.fromisoformat(process_start_iso(os.getpid()).replace("Z", "+00:00")[:26] + "+00:00") - timedelta(minutes=10)
        self._stale_case("pid-reused", os.getpid(), utc_iso(created), datetime.now(timezone.utc) + timedelta(hours=3))

    def test_stale_claim_expired_is_broken_once(self) -> None:
        self._stale_case("expired", os.getpid(), process_start_iso(os.getpid()), datetime.now(timezone.utc) - timedelta(minutes=1))

    def test_live_claim_blocks_until_the_deadline_and_is_not_broken(self) -> None:
        fixture = self.write_claim(os.getpid(), process_start_iso(os.getpid()), datetime.now(timezone.utc) + timedelta(hours=3))
        rd = self.case / "lane-L"
        r = self.run_chain(rd, [self.specs[0]], deadline_sec=8)
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertEqual(self.leg_calls(), [])
        log = self.chain_log(rd)
        self.assertTrue(any(f"CLAIM_HELD leg=01-fx-a-spec state=LIVE holder pid={os.getpid()}" in l for l in log), log)
        self.assertTrue(any("LEG 01-fx-a-spec NOT_RUN DEADLINE reason=claim-held" in l for l in log), log)
        self.assertFalse(any("CLAIM_STALE_BROKEN" in l for l in log))
        self.assertEqual(self.claim_path.read_text(encoding="utf-8"), fixture, "a live claim was touched")

    def test_live_claim_released_by_its_owner_lets_the_waiter_run(self) -> None:
        self.write_claim(os.getpid(), process_start_iso(os.getpid()), datetime.now(timezone.utc) + timedelta(hours=3))
        rd = self.case / "lane-R"
        p = subprocess.Popen(self.chain_args(rd, [self.specs[0]], deadline_sec=90), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=self.env())
        t0 = time.time()
        while time.time() - t0 < 60 and not ((rd / "chain.log").exists() and "CLAIM_HELD" in (rd / "chain.log").read_text(encoding="utf-8")):
            time.sleep(0.25)
        self.claim_path.unlink()   # the owner releases
        out, _ = p.communicate(timeout=120)
        self.assertEqual(p.returncode, 0, out)
        self.assertEqual(chain_result(out)["legs"][0]["status"], "RAN")

    def test_claim_module_is_atomic_and_release_checks_the_nonce(self) -> None:
        d = self.case / "mod"
        out = pwsh_text(
            f"Import-Module '{MODULE}' -Force -DisableNameChecking; $d='{d}'; "
            "$a = Request-VenueClaim -Venue bachelor -RunDir 'A' -ClaimDir $d; $b = Request-VenueClaim -Venue bachelor -RunDir 'B' -ClaimDir $d; "
            "\"$($a.granted) $($b.granted) $($b.state) $((Get-VenueClaim -Venue bachelor -ClaimDir $d).state) "
            "$(Release-VenueClaim -Venue bachelor -Nonce 'other' -ClaimDir $d) $(Release-VenueClaim -Venue bachelor -Nonce $a.claim.nonce -ClaimDir $d) "
            "$((Get-VenueClaim -Venue bachelor -ClaimDir $d).state)\"")
        self.assertEqual(out, "True False LIVE LIVE NOT_OURS RELEASED FREE")

    # ---------------------------------------------------------------- QUIET-rate table and windows
    GATE_A = "\n".join([
        "GATE quiet-probe bachelor queued=0 running=0 07:00:01Z",
        "PROBE venue-quiet-probe-20261008T070012345Z bachelor samples=10.0/10.0/10.0 mean=10.0% state=QUIET 07:00:50Z",
        "PROBE venue-quiet-probe-20261008T071012345Z bachelor samples=30.0/30.0/30.0 mean=30.0% state=BUSY 07:10:50Z",
        "PROBE venue-quiet-probe-20261008T072012345Z bachelor samples=12.0/12.0/12.0 mean=12.0% state=QUIET 07:20:50Z",
        "PROBE venue-quiet-probe-20261009T070512345Z bachelor samples=40.0/40.0/40.0 mean=40.0% state=BUSY 07:05:50Z",
        "COOLDOWN_UNMET mean=40.0% threshold=20% waitedSec=600",
        "PROBE venue-quiet-probe-20261008T090012345Z bachelor samples=50.0/50.0/50.0 mean=50.0% state=BUSY 09:00:50Z",
        "PROBE venue-quiet-probe-20261008T090512345Z bachelor samples=null/50.0/50.0 mean=UNKNOWN state=UNKNOWN 09:05:50Z",
        "PROBE venue-quiet-probe-20261008T091012345Z ultra-magnus samples=1.0/1.0/1.0 mean=1.0% state=QUIET 09:10:50Z",
    ]) + "\n"
    GATE_B = "\n".join([
        "PROBE venue-quiet-probe-20261008T070012345Z bachelor samples=10.0/10.0/10.0 mean=10.0% state=QUIET 07:00:50Z",   # the same job id: counted once
        "PROBE venue-quiet-probe-20261008T090812345Z bachelor samples=15.0/15.0/15.0 mean=15.0% state=QUIET 09:08:50Z",
        "PROBE venue-quiet-probe-20261008T091512345Z bachelor samples=45.0/45.0/45.0 mean=45.0% state=BUSY 09:15:50Z",
        "PROBE venue-quiet-probe-20261008T232012345Z bachelor samples=45.0/45.0/45.0 mean=45.0% state=BUSY 23:20:50Z",
        "QUIET mean=15.0% threshold=20% waitedSec=10",
    ]) + "\n"

    def table(self, now: str, *extra: str) -> tuple[dict, dict]:
        a, b = self.case / "a-gate.log", self.case / "b-gate.log"
        a.write_text(self.GATE_A, encoding="utf-8"); b.write_text(self.GATE_B, encoding="utf-8")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(RUNNER), "-QuietRateTable", "-Venue", "bachelor",
                            "-GateLogPath", f"{a},{b}", "-NowUtc", now, *extra], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        rows = {}
        for m in re.finditer(r"^QUIET_RATE hour=(\d\d)Z probes=(\d+) quiet=(\d+) unknown=(\d+) rate=(\S+) days=(\d+)$", r.stdout, re.M):
            rows[int(m.group(1))] = (int(m.group(2)), int(m.group(3)), int(m.group(4)), m.group(5), int(m.group(6)))
        choice = json.loads(re.search(r"^WINDOW_CHOICE=(.+)$", r.stdout, re.M).group(1))
        return rows, choice

    def test_quiet_rate_table_matches_hand_computed_rates(self) -> None:
        rows, _ = self.table("2026-10-09T05:30:00Z")
        # hand-computed: 07Z = QUIET, BUSY, QUIET (10-08) + BUSY (10-09) -> 2/4 = 50.0 %, 2 days; 09Z = BUSY, QUIET, BUSY measured + 1 UNKNOWN
        # (ultra-magnus ignored) -> 1/3 = 33.3 %; 23Z = 0/1. The duplicate job id in the second log is counted once.
        self.assertEqual(rows, {7: (4, 2, 0, "50.0%", 2), 9: (3, 1, 1, "33.3%", 1), 23: (1, 0, 0, "0.0%", 1)})

    def test_prefer_quiet_windows_picks_the_right_hour(self) -> None:
        # 23Z has 1 probe (< -MinWindowProbes 3): unmeasured, run now
        _, c = self.table("2026-10-09T23:10:00Z")
        self.assertEqual((c["action"], c["reason"]), ("RUN_NOW", "current-hour-unmeasured"))
        # with -MinWindowProbes 1, 23Z is 0 %: the nearest hour at >= 30 % within 6 h is 07Z? no: 23+6 = 05Z, so nothing in the horizon
        _, c = self.table("2026-10-09T23:10:00Z", "-MinWindowProbes", "1")
        self.assertEqual((c["action"], c["reason"]), ("RUN_NOW", "no-window-in-horizon"))
        # ... and with a 9 h horizon it waits for 07Z TOMORROW (wraps midnight), skipping nothing better before it
        _, c = self.table("2026-10-09T23:10:00Z", "-MinWindowProbes", "1", "-WindowHorizonHours", "9")
        self.assertEqual((c["action"], c["targetHour"], c["targetRate"]), ("WAIT", 7, 50.0))
        self.assertTrue(c["targetUtc"].startswith("2026-10-10T07:00:00"), c)
        self.assertEqual(c["waitSec"], 7 * 3600 + 50 * 60)
        # at 07Z the current hour is 50 %: run now
        _, c = self.table("2026-10-09T07:40:00Z")
        self.assertEqual((c["action"], c["reason"]), ("RUN_NOW", "current-rate-ok"))
        # raise the bar to 40 %: 09Z (33.3 %) is below it too, and nothing later qualifies
        _, c = self.table("2026-10-09T09:20:00Z", "-PreferRatePercent", "40")
        self.assertEqual((c["action"], c["reason"]), ("RUN_NOW", "no-window-in-horizon"))
        # at 09Z with a 22 h horizon and a 40 % bar, the next qualifying hour is 07Z the next day
        _, c = self.table("2026-10-09T09:20:00Z", "-PreferRatePercent", "40", "-WindowHorizonHours", "22")
        self.assertEqual((c["action"], c["targetHour"]), ("WAIT", 7))

    def test_window_choice_respects_the_deadline(self) -> None:
        out = pwsh_text(
            f"Import-Module '{MODULE}' -Force -DisableNameChecking; "
            "$t = @([pscustomobject]@{hourUtc=5;probes=9;quiet=0;unknown=0;ratePercent=0.0;days=1}, [pscustomobject]@{hourUtc=7;probes=9;quiet=5;unknown=0;ratePercent=55.6;days=1}); "
            "$now=[DateTime]::new(2026,10,9,5,30,0,[DateTimeKind]::Utc); "
            "$a = Select-VenueQuietWindow -Table $t -NowUtc $now; $b = Select-VenueQuietWindow -Table $t -NowUtc $now -DeadlineUtc $now.AddMinutes(60); "
            "\"$($a.action) $($a.targetHour) $($a.waitSec) | $($b.action) $($b.reason)\"")
        self.assertEqual(out, "WAIT 7 5400 | RUN_NOW window-after-deadline")

    def test_chain_with_prefer_quiet_windows_logs_its_choice_and_never_waits_past_the_deadline(self) -> None:
        now = datetime.now(timezone.utc)
        if now.minute == 59 and now.second > 30:
            self.skipTest("too close to the top of the hour for a deterministic window")
        cur = now.strftime("%Y%m%dT%H")
        nxt = (now + timedelta(hours=1)).strftime("%Y%m%dT%H")
        log = self.case / "w-gate.log"
        log.write_text("".join(f"PROBE venue-quiet-probe-{cur}{i:02d}00000Z bachelor samples=40/40/40 mean=40.0% state=BUSY x\n" for i in range(4)) +
                       "".join(f"PROBE venue-quiet-probe-{nxt}{i:02d}00000Z bachelor samples=5/5/5 mean=5.0% state=QUIET x\n" for i in range(4)), encoding="utf-8")
        rd = self.case / "lane-WIN"
        r = self.run_chain(rd, [self.specs[0]], "-PreferQuietWindows", "-GateLogPath", str(log), deadline_sec=20)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        win = [l for l in self.chain_log(rd) if " WINDOW " in l]
        self.assertTrue(win and "action=RUN_NOW reason=window-after-deadline" in win[0], win)

    # ---------------------------------------------------------------- r1: VENUE-CHAIN-UNHEALTHY-STREAK-STOP-1 (+ folded VENUE-CHAIN-PROBE-SCRIPT-MISSING-NAMED-1)
    K = "VENUE_UNHEALTHY:KEEPALIVE_FAILED"

    def streak_chain(self, name: str, outcomes: list[str], *extra: str, specs: list[Path] | None = None, **env: str) -> tuple[subprocess.CompletedProcess, dict, list[str], Path]:
        rd = self.case / name
        legs = specs or self.specs
        reps = ["-Repeats", str(max(1, -(-len(outcomes) // len(legs))))] if len(outcomes) > len(legs) else []
        r = self.run_chain(rd, legs, *reps, *extra, env=self.env(FAKE_LEG_OUTCOMES=",".join(outcomes), **env))
        return r, chain_result(r.stdout), self.chain_log(rd), rd

    def started(self) -> int:
        return len([c for c in self.leg_calls() if c.startswith("START")])

    def test_three_identical_unhealthy_details_stop_the_chain_after_leg_3_with_exit_8(self) -> None:
        r, res, log, _ = self.streak_chain("lane-K3", [self.K] * 6)
        self.assertEqual(r.returncode, 8, r.stdout + r.stderr)
        self.assertEqual((res["exitCode"], res["stopReason"], res["ran"], res["notRun"]), (8, "VENUE_UNHEALTHY_STREAK", 3, 3))
        self.assertEqual([l["status"] for l in res["legs"]], ["RAN"] * 3 + ["NOT_RUN"] * 3)
        self.assertEqual([l["outcomeDetail"] for l in res["legs"][:3]], ["KEEPALIVE_FAILED"] * 3)
        self.assertTrue(all((l["verdict"], l["reason"]) == ("VENUE_UNHEALTHY_STREAK", "chain-stopped") for l in res["legs"][3:]), res["legs"])
        self.assertEqual(self.started(), 3, "a leg ran after the streak stop")
        self.assertTrue(any(re.search(r" LEG 01-fx-a-spec RAN .* detail=KEEPALIVE_FAILED$", l) for l in log), log)
        stop = [l for l in log if " CHAIN_STOP " in l]
        self.assertEqual(len(stop), 1, stop)
        self.assertRegex(stop[0], r"CHAIN_STOP VENUE_UNHEALTHY_STREAK detail=KEEPALIVE_FAILED n=3 threshold=3 receipts=rcpt-1,rcpt-2,rcpt-3$")
        for n in (4, 5, 6):
            self.assertTrue(any(re.search(rf" LEG 0{n}-fx-\w-spec NOT_RUN VENUE_UNHEALTHY_STREAK reason=chain-stopped$", l) for l in log), log)
        self.assertFalse(self.claim_path.exists())

    def test_the_streak_threshold_is_the_parameter(self) -> None:
        r, res, log, _ = self.streak_chain("lane-K2", [self.K] * 4, "-UnhealthyStreakStop", "2")
        self.assertEqual((r.returncode, [l["status"] for l in res["legs"]]), (8, ["RAN", "RAN"] + ["NOT_RUN"] * 4), r.stdout)
        self.assertEqual(self.started(), 2)
        self.assertTrue(any("CHAIN_STOP VENUE_UNHEALTHY_STREAK detail=KEEPALIVE_FAILED n=2 threshold=2 receipts=rcpt-1,rcpt-2" in l for l in log), log)

    def test_alternating_details_never_stop(self) -> None:
        d = ["VENUE_UNHEALTHY:KEEPALIVE_FAILED", "VENUE_UNHEALTHY:DISPLAY_ASLEEP"] * 3
        r, res, log, _ = self.streak_chain("lane-ALT", d)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(([l["status"] for l in res["legs"]], res["stopReason"]), (["RAN"] * 6, None))
        self.assertEqual([l["outcomeDetail"] for l in res["legs"]], ["KEEPALIVE_FAILED", "DISPLAY_ASLEEP"] * 3)
        self.assertFalse([l for l in log if " CHAIN_STOP " in l])

    def test_a_different_detail_restarts_the_count_at_one(self) -> None:
        d = ["VENUE_UNHEALTHY:KEEPALIVE_FAILED"] * 2 + ["VENUE_UNHEALTHY:DISPLAY_ASLEEP"] * 4
        r, res, log, _ = self.streak_chain("lane-RST", d)
        self.assertEqual(r.returncode, 8, r.stdout + r.stderr)
        self.assertEqual(self.started(), 5)   # 2 x K, then 3 x DISPLAY_ASLEEP
        self.assertTrue(any("detail=DISPLAY_ASLEEP n=3 threshold=3 receipts=rcpt-3,rcpt-4,rcpt-5" in l for l in log), log)

    def test_an_intervening_pass_resets_the_count(self) -> None:
        r, res, log, _ = self.streak_chain("lane-PASS", [self.K, self.K, "PASS", self.K, self.K, "PASS"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([l["status"] for l in res["legs"]], ["RAN"] * 6)
        self.assertEqual(res["stopReason"], None)
        self.assertEqual([l.get("outcomeDetail") for l in res["legs"]], ["KEEPALIVE_FAILED", "KEEPALIVE_FAILED", None, "KEEPALIVE_FAILED", "KEEPALIVE_FAILED", None])
        self.assertFalse([l for l in log if " CHAIN_STOP " in l])

    def test_owner_only_details_stop_at_the_first_occurrence_whatever_the_threshold(self) -> None:
        for detail in ("SCREENSAVER_SECURE_OWNER_ONLY", "SESSION_LOCKED", "SESSION_LOCKED_OWNER_ONLY"):
            for extra in ((), ("-UnhealthyStreakStop", "50")):
                with self.subTest(detail=detail, extra=extra):
                    self.leg_log.unlink(missing_ok=True)
                    (self.case / "fake-leg-outcome-count.txt").unlink(missing_ok=True)
                    r, res, log, _ = self.streak_chain(f"lane-O-{detail}-{len(extra)}", [f"VENUE_UNHEALTHY:{detail}"] * 3, *extra)
                    self.assertEqual(r.returncode, 8, r.stdout + r.stderr)
                    self.assertEqual(([l["status"] for l in res["legs"]], self.started()), (["RAN", "NOT_RUN", "NOT_RUN"], 1))
                    stop = [l for l in log if " CHAIN_STOP " in l]
                    self.assertEqual(len(stop), 1, stop)
                    self.assertIn(f"CHAIN_STOP VENUE_UNHEALTHY_STREAK detail={detail} n=1 ", stop[0])
                    self.assertIn("receipts=rcpt-1 ownerOnly=1", stop[0])

    def test_unhealthy_streak_stop_0_never_stops(self) -> None:
        r, res, log, _ = self.streak_chain("lane-OFF", [self.K] * 6, "-UnhealthyStreakStop", "0")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(([l["status"] for l in res["legs"]], res["stopReason"], self.started()), (["RAN"] * 6, None, 6))
        self.assertFalse([l for l in log if " CHAIN_STOP " in l])
        # r1 of VENUE-CHAIN-STREAK-DETAIL-NORMALISE-1: 0 switches off the COUNT rule only; the owner-only first-occurrence stop still applies
        # (test_owner_only_first_occurrence_stops_even_with_the_count_rule_off)

    # ---------------------------------------------------------------- r1: VENUE-CHAIN-STREAK-DETAIL-NORMALISE-1
    DISK = "VENUE_UNHEALTHY:leg not submitted: freeDiskGiB {} < 50"
    COLD = "VENUE_UNHEALTHY:leg not submitted: pwshColdStartMs {} > 800"
    DISK_KEY = "leg not submitted: freeDiskGiB # < #"

    def reset_legs(self) -> None:
        self.leg_log.unlink(missing_ok=True)
        (self.case / "fake-leg-outcome-count.txt").unlink(missing_ok=True)

    def test_probe_details_that_differ_only_in_a_measured_number_form_one_streak(self) -> None:
        d = [self.DISK.format(v) for v in ("42.4", "41.9", "41.7")] + [self.DISK.format("41.5")] * 3
        r, res, log, _ = self.streak_chain("lane-NUM", d)
        self.assertEqual(r.returncode, 8, r.stdout + r.stderr)
        self.assertEqual((res["exitCode"], res["stopReason"], res["ran"], res["notRun"]), (8, "VENUE_UNHEALTHY_STREAK", 3, 3))
        self.assertEqual(self.started(), 3, "a leg ran after the streak stop")
        # the legs and the stop keep the newest RAW detail, plus the key
        self.assertEqual([l["outcomeDetail"] for l in res["legs"][:3]], [self.DISK.split(":", 1)[1].format(v) for v in ("42.4", "41.9", "41.7")])
        stop = [l for l in log if " CHAIN_STOP " in l]
        self.assertEqual(len(stop), 1, stop)
        self.assertIn("detail=leg not submitted: freeDiskGiB 41.7 < 50 n=3 threshold=3 receipts=rcpt-1,rcpt-2,rcpt-3", stop[0])
        self.assertTrue(stop[0].endswith(f" key=[{self.DISK_KEY}]"), stop[0])
        us = res["unhealthyStop"]
        self.assertEqual((us["detail"], us["key"], us["n"], us["threshold"], us["ownerOnly"]), ("leg not submitted: freeDiskGiB 41.7 < 50", self.DISK_KEY, 3, 3, False))

    def test_two_different_probe_reasons_never_stop(self) -> None:
        alt = [self.DISK.format("42.4"), self.COLD.format("1234")] * 3
        r, res, log, _ = self.streak_chain("lane-REASONS", alt)
        self.assertEqual((r.returncode, [l["status"] for l in res["legs"]], res["stopReason"]), (0, ["RAN"] * 6, None), r.stdout + r.stderr)
        self.assertFalse([l for l in log if " CHAIN_STOP " in l])
        # two of one reason then another: the count restarts at 1, never reaching 3 (3 outcomes = the 3 specs; a longer list would repeat its last item)
        self.reset_legs()
        r, res, log, _ = self.streak_chain("lane-REASONS2", [self.DISK.format("42.4"), self.DISK.format("41.0"), self.COLD.format("1234")])
        self.assertEqual((r.returncode, res["stopReason"], self.started()), (0, None, 3), r.stdout + r.stderr)

    def test_the_key_rule_on_the_shapes_the_emitters_print(self) -> None:
        # (details that must share a key) -> a streak of 3 at default N; (details that must not) -> no stop
        same = {
            "timeout-with-number": ["health probe ended TIMEOUT: waited 120 s", "health probe ended TIMEOUT: waited 118 s", "health probe ended TIMEOUT: waited 7 s"],
            "decimal-and-signed": ["leg not submitted: commit used 12.5 of 32 GiB exceeds fraction 0.3", "leg not submitted: commit used -1 of 32.25 GiB exceeds fraction 0.3",
                                   "leg not submitted: commit used 1e3 of 31 GiB exceeds fraction 0.3"],
            "reason-token-then-text": ["KEEPALIVE_FAILED: attempt 1", "KEEPALIVE_FAILED: attempt 2", "KEEPALIVE_FAILED"],
        }
        for name, details in same.items():
            with self.subTest(shape=name):
                self.reset_legs()
                r, res, _, _ = self.streak_chain(f"lane-S-{name}", [f"VENUE_UNHEALTHY:{x}" for x in details] * 2)
                self.assertEqual((r.returncode, res["ran"]), (8, 3), r.stdout + r.stderr)
        self.reset_legs()
        # the same words with a different non-numeric part are different faults, whatever the numbers
        r, res, _, _ = self.streak_chain("lane-S-diff", [f"VENUE_UNHEALTHY:{x}" for x in (
            "leg not submitted: freeDiskGiB 42.4 < 50", "leg not submitted: smallHashMs 42.4 > 50", "leg not submitted: freeDiskGiB unknown")] * 2)
        self.assertEqual((r.returncode, res["stopReason"]), (0, None), r.stdout + r.stderr)

    def test_owner_only_first_occurrence_stops_even_with_the_count_rule_off(self) -> None:
        for detail in ("SCREENSAVER_SECURE_OWNER_ONLY", "SESSION_LOCKED", "SESSION_LOCKED_OWNER_ONLY"):
            with self.subTest(detail=detail):
                self.reset_legs()
                r, res, log, _ = self.streak_chain(f"lane-O0-{detail}", [f"VENUE_UNHEALTHY:{detail}"] * 3, "-UnhealthyStreakStop", "0")
                self.assertEqual(r.returncode, 8, r.stdout + r.stderr)
                self.assertEqual(([l["status"] for l in res["legs"]], self.started(), res["stopReason"]), (["RAN", "NOT_RUN", "NOT_RUN"], 1, "VENUE_UNHEALTHY_STREAK"))
                stop = [l for l in log if " CHAIN_STOP " in l]
                self.assertEqual(len(stop), 1, stop)
                self.assertIn(f"detail={detail} n=1 threshold=0 receipts=rcpt-1 ownerOnly=1", stop[0])
        # owner-only matching stays exact on the token: a different token that merely starts with one is not owner-only
        self.reset_legs()
        r, res, _, _ = self.streak_chain("lane-O0-near", ["VENUE_UNHEALTHY:SESSION_LOCKED_SOON"] * 3, "-UnhealthyStreakStop", "0")
        self.assertEqual((r.returncode, [l["status"] for l in res["legs"]]), (0, ["RAN"] * 3), r.stdout)

    def test_count_rule_off_with_numeric_only_differences_does_not_stop(self) -> None:
        d = [self.DISK.format(v) for v in ("42.4", "41.9", "41.7", "41.5", "41.1", "40.9")]
        r, res, log, _ = self.streak_chain("lane-NUM0", d, "-UnhealthyStreakStop", "0")
        self.assertEqual((r.returncode, [l["status"] for l in res["legs"]], res["stopReason"], self.started()), (0, ["RAN"] * 6, None, 6), r.stdout + r.stderr)
        self.assertNotIn("unhealthyStop", res)
        self.assertFalse([l for l in log if " CHAIN_STOP " in l])

    def test_owner_only_list_is_pinned_to_the_tokens_the_emitters_print(self) -> None:
        runner = RUNNER.read_text(encoding="utf-8")
        m = re.search(r"\$ownerOnlyDetails = @\(([^)]*)\)", runner)
        self.assertTrue(m, "the runner's $ownerOnlyDetails list is gone")
        listed = set(re.findall(r"'([A-Z0-9_]+)'", m.group(1)))
        # the emitters' own source: the VENUE_UNHEALTHY result tokens (DualVenueRunner.psm1 Resolve-DvJobOutcome via $script:VenueConditionResults) and the job /
        # artifact module that print them. An owner-only token is one the emitters name *_OWNER_ONLY.
        dv = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        cond = re.search(r"\$script:VenueConditionResults = @\(([^)]*)\)", dv)
        self.assertTrue(cond, "DualVenueRunner.psm1 no longer defines $script:VenueConditionResults")
        emitted = set(re.findall(r"'([A-Z0-9_]+)'", cond.group(1)))
        job = (ROOT / "tools" / "profiling" / "bachelor" / "playback-attr-3-cuda-job.ps1").read_text(encoding="utf-8")
        art = (ROOT / "tools" / "profiling" / "bachelor" / "AttrCudaArtifacts.psm1").read_text(encoding="utf-8")
        printed = set(re.findall(r"RESULT=([A-Z0-9_]+OWNER_ONLY)\b", job))
        self.assertTrue(printed, "the job no longer prints an *_OWNER_ONLY RESULT token")
        owner_emitted = {t for t in emitted | printed if t.endswith("OWNER_ONLY")}
        self.assertIn("SCREENSAVER_SECURE_OWNER_ONLY", owner_emitted)
        self.assertTrue(printed <= emitted, f"the job prints {printed - emitted}, which Resolve-DvJobOutcome does not map to VENUE_UNHEALTHY")
        self.assertTrue(owner_emitted <= listed, f"emitted owner-only tokens missing from the chain's $ownerOnlyDetails: {owner_emitted - listed}")
        # Every listed token either has an emitter in the source above, or is OWED to a peer change not yet on master. SESSION_LOCKED /
        # SESSION_LOCKED_OWNER_ONLY are owed to VENUE-SESSION-LOCKED-REFUSAL-1 (PR #345). Once #345 merges its emitter appears in the sources and this set shrinks to empty.
        owed = {"SESSION_LOCKED", "SESSION_LOCKED_OWNER_ONLY"}
        sources = dv + job + art
        unemitted = {t for t in listed if t not in sources}
        self.assertTrue(unemitted <= owed, f"owner-only tokens listed in the chain but printed by no emitter: {unemitted - owed}")

    def test_leg_failed_and_not_run_legs_neither_count_nor_reset(self) -> None:
        extra_spec = self.case / "fx-d.json"
        extra_spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-d"}), encoding="utf-8")
        four = [*self.specs, extra_spec]
        # K, K, [fx-c exits 3: LEG_FAILED], K -> the third K is the third in a row, so the chain stops at leg 4 and exit 8 replaces 7
        r, res, log, _ = self.streak_chain("lane-LF", [self.K, self.K, "PASS", self.K], specs=four, FAKE_LEG_FAIL_LEAF="fx-c.json", FAKE_LEG_FAIL_CODE="3")
        self.assertEqual(r.returncode, 8, r.stdout + r.stderr)
        self.assertEqual([l["status"] for l in res["legs"]], ["RAN", "RAN", "LEG_FAILED", "RAN"])
        self.assertEqual(res["stopReason"], "VENUE_UNHEALTHY_STREAK")
        self.assertTrue(any("detail=KEEPALIVE_FAILED n=3 threshold=3 receipts=rcpt-1,rcpt-2,rcpt-4" in l for l in log), log)
        # K, K, [NOT_RUN: the venue was not measured, -OnUnknown Continue], K -> stops at leg 4; the higher-priority exit 6 is kept
        self.leg_log.unlink(missing_ok=True)
        (self.case / "fake-leg-outcome-count.txt").unlink(missing_ok=True)
        r, res, log, _ = self.streak_chain("lane-NR", [self.K], "-OnUnknown", "Continue", specs=four, FAKE_QUIET_MODES="QUIET,QUIET,QUIET,QUIET,UNKNOWN,QUIET,QUIET")
        self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
        self.assertEqual([l["status"] for l in res["legs"]], ["RAN", "RAN", "NOT_RUN", "RAN"])
        self.assertEqual((res["exitCode"], res["stopReason"]), (6, "VENUE_UNHEALTHY_STREAK"))
        self.assertTrue(any("n=3 threshold=3 receipts=rcpt-1,rcpt-2,rcpt-3" in l for l in log), log)

    def test_unhealthy_without_a_detail_is_not_comparable_and_resets(self) -> None:
        r, res, _, _ = self.streak_chain("lane-ND", ["VENUE_UNHEALTHY"] * 4, specs=[*self.specs, self.specs[0]])
        self.assertEqual((r.returncode, [l["status"] for l in res["legs"]]), (0, ["RAN"] * 4), r.stdout)
        self.assertTrue(all("outcomeDetail" not in l for l in res["legs"]))

    def test_chains_with_no_unhealthy_legs_are_unchanged(self) -> None:
        rd = self.case / "lane-PLAIN"
        r = self.run_chain(rd, self.specs)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual(([l["status"] for l in res["legs"]], res["stopReason"]), (["RAN"] * 3, None))
        self.assertTrue(all("outcomeDetail" not in l for l in res["legs"]))
        log = self.chain_log(rd)
        self.assertFalse([l for l in log if " CHAIN_STOP " in l or " detail=" in l])

    def test_mutation_streak_threshold_off_by_one_is_caught(self) -> None:
        mut = self.mutated_runner("$streakIds.Count -ge $UnhealthyStreakStop", "$streakIds.Count -gt $UnhealthyStreakStop", count=1)
        r = self.run_chain(self.case / "lane-KM", self.specs, env=self.env(FAKE_LEG_OUTCOMES=self.K), runner=mut)
        self.assertEqual(r.returncode, 0, "the mutant must reproduce the defect: three identical unhealthy legs and no stop")
        self.assertEqual(self.started(), 3)

    def test_probe_script_vanishing_under_a_live_chain_is_typed_and_stops_in_both_unknown_modes(self) -> None:
        # LANE-RETIRE-LIVE-DETACHED-DRIVER-GUARD-1: 2026-10-24 06:05-06:40Z a detached driver whose worktree was removed under it logged
        # VENUE_QUIET_UNKNOWN every 5 min for 40 min. A missing driver script is not "the venue was not measured": it is typed
        # VENUE_DRIVER_SCRIPT_MISSING with the path, and the chain STOPS whatever -OnUnknown says.
        for mode in ("Stop", "Continue"):
            with self.subTest(onUnknown=mode):
                quiet = self.case / f"vanishing-quiet-{mode}.ps1"
                shutil.copy2(self.fake_quiet, quiet)
                rd = self.case / f"lane-GONE-{mode}"
                before = self.started()
                # leg 1 runs, and deletes the probe script as it exits (the worktree was removed under the chain); leg 2's probe cannot launch
                r = self.run_chain(rd, self.specs, "-OnUnknown", mode, quiet=quiet, env=self.env(FAKE_LEG_DELETE_PATH=str(quiet)))
                self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
                res = chain_result(r.stdout)
                self.assertEqual([l["status"] for l in res["legs"]], ["RAN", "NOT_RUN", "NOT_RUN"])
                self.assertEqual((res["legs"][1]["verdict"], res["legs"][1]["reason"]), ("VENUE_DRIVER_SCRIPT_MISSING", f"path={quiet}"))
                self.assertEqual(res["stopReason"], "VENUE_DRIVER_SCRIPT_MISSING")
                log = self.chain_log(rd)
                self.assertTrue(any(f"VENUE_DRIVER_SCRIPT_MISSING path={quiet}" in l for l in log), log)
                self.assertTrue(any(re.search(r"LEG 02-fx-b-spec NOT_RUN VENUE_DRIVER_SCRIPT_MISSING ", l) for l in log), log)
                self.assertFalse([l for l in log if "VENUE_QUIET_UNKNOWN" in l or "undocumented-exit" in l], log)
                self.assertEqual(self.started() - before, 1, "no leg and no retry after the probe script vanished")

    def test_module_names_a_missing_driver_script_and_passes_present_ones(self) -> None:
        present = self.case / "present.ps1"
        present.write_text("# x\n", encoding="utf-8")
        gone = self.case / "gone" / "Wait-VenueQuiet.ps1"
        cmd = (f"Import-Module '{MODULE}' -Force -DisableNameChecking; "
               f"$a = Get-VenueDriverScriptMissing -Path @('{present}'); $b = Get-VenueDriverScriptMissing -Path @('{present}', '{gone}'); "
               "\"A=[$a]\"; \"B=[$b]\"")
        r = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-Command", cmd], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("A=[]", r.stdout)
        self.assertIn(f"B=[VENUE_DRIVER_SCRIPT_MISSING path={gone}]", r.stdout)

    # ---------------------------------------------------------------- the contract stays in the file
    def test_runner_has_no_process_or_lane_scan_and_documents_its_exit_codes(self) -> None:
        text = RUNNER.read_text(encoding="utf-8")
        mod = MODULE.read_text(encoding="utf-8")
        for needle in ("Get-CimInstance", "Win32_Process", "receipt.json", "prompt.md"):
            self.assertNotIn(needle, text + mod, f"{needle}: a waiter must never treat another chain's WAITING as venue use; only a live claim blocks")
        header = "\n".join(l for l in text.splitlines() if l.startswith("#"))
        for token in ("0 every leg ran", "2 usage", "3 DEADLINE", "4 GATE_UNREADABLE", "5 HOST_MISMATCH", "6 at least one leg was NOT_RUN VENUE_QUIET_UNKNOWN", "7 (r2) at least one leg process exited", "8 (r1, VENUE-CHAIN-UNHEALTHY-STREAK-STOP-1)", "CHAIN_RESULT=<json>"):
            self.assertIn(token, header)
        self.assertIn("[ValidateRange(0, 50)][int]$UnhealthyStreakStop = 3", text)
        self.assertIn("IO.FileMode]::CreateNew", mod)

    def test_new_powershell_files_parse_and_are_ascii(self) -> None:
        for f in (RUNNER, MODULE):
            self.assertTrue(all(b < 128 for b in f.read_bytes()), f"{f.name} is not ASCII")
            out = pwsh_text(f"$t=$null; $e=$null; [void][System.Management.Automation.Language.Parser]::ParseFile('{f}', [ref]$t, [ref]$e); $e.Count")
            self.assertEqual(out, "0", f.name)


# ---------------------------------------------------------------------------------------------------------------------------------------------------
# VENUE-UM-SUPPLEMENTARY-WHEN-BACHELOR-HELD-1: a Bachelor chain also offers each leg on ultra-magnus as a SUPPLEMENTARY run. Offline like the class above: the
# probe and the leg are fakes that record WHICH VENUE they were called for, ultra-magnus's agent share is a temp directory (its staged-build cache), and every
# claim lives in a temp -ClaimDir. Nothing here reaches a venue.
# ---------------------------------------------------------------------------------------------------------------------------------------------------
FAKE_QUIET_V = r"""
param([string]$Venue, [string]$WorkDir, [string]$GateLog, [double]$ThresholdPercent = 20, [int]$MaxWaitSec = 1800, [int]$RecheckSec = 90, [int]$MaxAdmissionWaitSec = 0)
$runDir = Split-Path -Parent $WorkDir
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
if ($env:FAKE_QUIET_LOG) { Add-Content -LiteralPath $env:FAKE_QUIET_LOG -Value ("{0} venue={1} maxWait={2} adm={3}" -f [DateTime]::UtcNow.Ticks, $Venue, $MaxWaitSec, $MaxAdmissionWaitSec) }
if ($Venue -eq 'ultra-magnus') { $mode = $(if ($env:FAKE_UM_QUIET_MODE) { $env:FAKE_UM_QUIET_MODE } else { 'QUIET' }) }
else {
    $countFile = Join-Path $runDir 'fake-quiet-count.txt'
    $n = $(if (Test-Path -LiteralPath $countFile) { [int](Get-Content -LiteralPath $countFile) } else { 0 })
    Set-Content -LiteralPath $countFile -Value ($n + 1)
    $modes = @(([string]$env:FAKE_QUIET_MODES) -split ',' | Where-Object { $_ })
    if ($modes.Count -eq 0) { $modes = @('QUIET') }
    $mode = $modes[[Math]::Min($n, $modes.Count - 1)]
    if ($MaxWaitSec -gt 0 -and $env:FAKE_QUIET_SLEEP_PRE) { Start-Sleep -Milliseconds ([int]([double]$env:FAKE_QUIET_SLEEP_PRE * 1000)) }
    if ($MaxWaitSec -eq 0 -and $env:FAKE_QUIET_SLEEP_UNDER) { Start-Sleep -Milliseconds ([int]([double]$env:FAKE_QUIET_SLEEP_UNDER * 1000)) }   # the under-claim probe's own admission hold
}
switch ($mode) {
    'QUIET' { "QUIET mean=5.0% threshold=$ThresholdPercent% waitedSec=1"; exit 0 }
    'BUSY' { 'GATE_BUSY quiet-probe waitedSec=1'; exit 3 }
    'UNKNOWN' { "VENUE_QUIET_UNKNOWN mean=UNKNOWN threshold=$ThresholdPercent% waitedSec=1 reason=probe-failed note=fake"; exit 6 }
}
"""

FAKE_LEG_V = r"""
param([string]$Venue, [string]$LegSpec, [string]$SourceCommit, [string]$BuildManifestSha256, [string]$Backend = '', [string]$SheetCopyDir = '', [string]$ExpectSpecSha256 = '')
$leaf = Split-Path -Leaf $LegSpec
Add-Content -LiteralPath $env:FAKE_LEG_LOG -Value ("START {0} {1} {2} {3}" -f [DateTime]::UtcNow.Ticks, $leaf, $Venue, $BuildManifestSha256.Substring(0, 8))
# VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: FAKE_LEG_SHA_LOG records the planned hash each child is bound to; FAKE_SWAP_SPEC_PATH/TEXT rewrite a spec after the Bachelor leg (bytes swapped after planning)
if ($env:FAKE_LEG_SHA_LOG) { Add-Content -LiteralPath $env:FAKE_LEG_SHA_LOG -Value ("{0} {1} {2}" -f $leaf, $Venue, $ExpectSpecSha256) }
if ($Venue -eq 'bachelor' -and $env:FAKE_SWAP_SPEC_PATH) { [IO.File]::WriteAllText($env:FAKE_SWAP_SPEC_PATH, $env:FAKE_SWAP_SPEC_TEXT) }
if ($Venue -eq 'ultra-magnus' -and $env:FAKE_UM_LEG_SLEEP) { Start-Sleep -Milliseconds ([int]([double]$env:FAKE_UM_LEG_SLEEP * 1000)) }
# VENUE-UM-SUPP-REMOTE-IDENTITY-AND-CACHE-BOUND-1: a client that SUBMITTED a remote job (prints its id when FAKE_UM_JOB_ID is set) and then never returns: the chain's bounded
# child kills it, and the remote job it submitted is still out there. FAKE_JOB_DONE_ON_LEG: the leg of that name finishing is what lands the remote job's result in the share.
if ($Venue -eq 'ultra-magnus' -and $env:FAKE_UM_HANG_LEAF -and $leaf -eq $env:FAKE_UM_HANG_LEAF) {
    if ($env:FAKE_UM_JOB_ID) { "DVE_JOB_ID=$($env:FAKE_UM_JOB_ID)" }
    Start-Sleep -Seconds 300
    exit 0
}
if ($Venue -eq 'bachelor' -and $env:FAKE_JOB_DONE_ON_LEG -and $leaf -eq $env:FAKE_JOB_DONE_ON_LEG) {
    $ob = Join-Path $env:FAKE_UM_SHARE 'outbox'
    New-Item -ItemType Directory -Force -Path $ob | Out-Null
    Set-Content -LiteralPath (Join-Path $ob ($env:FAKE_UM_JOB_ID + '.result.json')) -Value '{}'
}
$rdir = Join-Path $env:FAKE_LEG_ROOT ('receipts\CARD-1\' + [IO.Path]::GetFileNameWithoutExtension($leaf) + '\' + $Venue)
New-Item -ItemType Directory -Force -Path $rdir | Out-Null
$rp = Join-Path $rdir ([guid]::NewGuid().ToString() + '.json')
Set-Content -LiteralPath $rp -Value ('{"venue":{"role":"' + $(if ($Venue -eq 'ultra-magnus') { 'supplementary' } else { 'acceptance' }) + '"}}')
if ($Venue -eq 'ultra-magnus' -and $env:FAKE_UM_LEG_MODE -eq 'crash') { 'DVE_OUTCOME=PASS'; exit 5 }
if ($Venue -eq 'ultra-magnus' -and $env:FAKE_UM_LEG_MODE -eq 'fail') { 'DVE_OUTCOME=FAIL'; "DVE_RECEIPT_PATH=$rp"; exit 0 }
'DVE_OUTCOME=PASS'
"DVE_RECEIPT_PATH=$rp"
exit 0
"""


@requires_windows_pwsh
class VenueChainSupplementaryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = Path(tempfile.mkdtemp(prefix="venue-supp-"))
        cls.fake_quiet = cls.tmp / "fake-quiet-v.ps1"
        cls.fake_quiet.write_text(FAKE_QUIET_V, encoding="utf-8")
        cls.fake_leg = cls.tmp / "fake-leg-v.ps1"
        cls.fake_leg.write_text(FAKE_LEG_V, encoding="utf-8")
        cls.specs = []        # carry criteria.supplementary for cpu: offered on ultra-magnus
        for name in ("sp-a", "sp-b"):
            p = cls.tmp / f"{name}.json"
            p.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": name, "backends": ["cpu"], "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": []}}}), encoding="utf-8")
            cls.specs.append(p)
        cls.bare = cls.tmp / "bare.json"   # no supplementary block
        cls.bare.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "bare", "backends": ["cpu"], "criteria": {"acceptance": {"cpu": []}}}), encoding="utf-8")
        cls.staged_text = '{"fixture":"staged-on-ultra-magnus"}'

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def setUp(self) -> None:
        import hashlib
        self.case = Path(tempfile.mkdtemp(prefix="case-", dir=self.tmp))
        self.claims = self.case / "claims"
        self.quiet_log = self.case / "quiet-calls.log"
        self.leg_log = self.case / "leg-calls.log"
        self.um_share = self.case / "um-share"          # STAGED: the cache holds the build manifest for SHA
        (self.um_share / "cache").mkdir(parents=True)
        staged = self.um_share / "cache" / f"playback-attr-3-cuda-{SHA[:12]}-build.json"
        staged.write_text(self.staged_text, encoding="utf-8")
        self.staged_sha = hashlib.sha256(staged.read_bytes()).hexdigest()
        self.empty_share = self.case / "um-share-empty"  # NOT staged
        (self.empty_share / "cache").mkdir(parents=True)

    # ---------------------------------------------------------------- helpers
    def env(self, **extra: str) -> dict:
        e = dict(os.environ)
        e.update({"FAKE_QUIET_LOG": str(self.quiet_log), "FAKE_LEG_LOG": str(self.leg_log), "FAKE_LEG_ROOT": str(self.case)})
        e.update(extra)
        return refuse_empty_claim_counter(e)

    def chain_args(self, run_dir: Path, specs: list[Path], *extra: str, runner: Path = RUNNER, share: Path | None = None, venue: str = "bachelor", deadline_sec: int = 180) -> list[str]:
        return [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(runner), "-Venue", venue,
                "-LegSpec", ",".join(str(s) for s in specs), "-RunDir", str(run_dir), "-SourceCommit", SHA, "-BuildManifestSha256", MANIFEST,
                "-ClaimDir", str(self.claims), "-QuietScript", str(self.fake_quiet), "-LegScript", str(self.fake_leg),
                "-CooldownSec", "0", "-ClaimPollSec", "1", "-SupplementaryAgentShare", str(share or self.um_share),
                "-DeadlineUtc", utc_iso(datetime.now(timezone.utc) + timedelta(seconds=deadline_sec)), *extra]

    def run_chain(self, run_dir: Path, specs: list[Path], *extra: str, env: dict | None = None, runner: Path = RUNNER, share: Path | None = None, venue: str = "bachelor") -> subprocess.CompletedProcess:
        return subprocess.run(self.chain_args(run_dir, specs, *extra, runner=runner, share=share, venue=venue), capture_output=True, text=True, timeout=300, env=env or self.env())

    def starts(self) -> list[tuple[str, str, str]]:
        """(leaf, venue, manifest8) per START, in order."""
        if not self.leg_log.exists():
            return []
        return [(p[2], p[3], p[4]) for p in (l.split() for l in self.leg_log.read_text(encoding="utf-8").splitlines()) if p[0] == "START"]

    def quiet_calls(self) -> list[str]:
        return self.quiet_log.read_text(encoding="utf-8").splitlines() if self.quiet_log.exists() else []

    def chain_log(self, run_dir: Path) -> list[str]:
        return (run_dir / "chain.log").read_text(encoding="utf-8").splitlines()

    def write_um_claim(self) -> str:
        self.claims.mkdir(parents=True, exist_ok=True)
        text = json.dumps({"schema": "mlv-app/venue-claim/v1", "venue": "ultra-magnus", "ownerPid": os.getpid(), "ownerCreatedUtc": process_start_iso(os.getpid()),
                           "host": os.environ.get("COMPUTERNAME", ""), "runDir": "C:\\elsewhere\\lane-UM-OWNER", "purpose": "fixture",
                           "claimedUtc": utc_iso(datetime.now(timezone.utc)), "expiresUtc": utc_iso(datetime.now(timezone.utc) + timedelta(hours=3)), "nonce": "um-fixture-nonce"})
        (self.claims / "ultra-magnus.claim.json").write_text(text, encoding="utf-8")
        return text

    def mutated_runner(self, old: str, new: str, count: int) -> Path:
        d = Path(tempfile.mkdtemp(prefix="mut-", dir=self.case))
        text = RUNNER.read_text(encoding="utf-8")
        self.assertEqual(text.count(old), count, f"mutation anchor count changed: {old!r}")
        copy_runner_for_test(d)   # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (r3 pass 5 A4: and the legs\ and legsets\ trees): the runner's own siblings (VenueLegSpecPreflight.psm1, DualVenueRunner.psm1), then the mutated text over the copy
        (d / RUNNER.name).write_text(text.replace(old, new), encoding="utf-8")
        return d / RUNNER.name

    # ---------------------------------------------------------------- (a) after each Bachelor leg, when ultra-magnus is idle
    def test_idle_ultra_magnus_runs_each_leg_as_supplementary_after_the_bachelor_leg(self) -> None:
        rd = self.case / "lane-IDLE"
        r = self.run_chain(rd, self.specs)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        # Bachelor first, then the same leg on ultra-magnus, then the next Bachelor leg: the offer rides between legs
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "bachelor"), ("sp-a.json", "ultra-magnus"), ("sp-b.json", "bachelor"), ("sp-b.json", "ultra-magnus")])
        # the ultra-magnus run is handed ITS OWN staged manifest hash, never the Bachelor one
        um = [m for _, v, m in self.starts() if v == "ultra-magnus"]
        self.assertEqual(set(um), {self.staged_sha[:8]})
        self.assertNotEqual(self.staged_sha, MANIFEST)
        log = self.chain_log(rd)
        runs = [l for l in log if " SUPPLEMENTARY_RUN " in l]
        done = [l for l in log if " SUPPLEMENTARY_RAN " in l]
        self.assertEqual((len(runs), len(done)), (2, 2), log)
        for l in runs + done:
            self.assertIn("venue=ultra-magnus role=supplementary", l)
        self.assertIn("trigger=after-leg", runs[0])
        res = chain_result(r.stdout)
        # the result separates the two: Bachelor legs unchanged, the ultra-magnus runs only under `supplementary`
        self.assertEqual([l["status"] for l in res["legs"]], ["RAN", "RAN"])
        self.assertEqual((res["ran"], res["failed"], res["notRun"], res["exitCode"]), (2, 0, 0, 0))
        sup = res["supplementary"]
        self.assertEqual([(s["status"], s["venue"], s["role"], s["trigger"], s["outcome"], s["receiptRole"]) for s in sup], [("RAN", "ultra-magnus", "supplementary", "after-leg", "PASS", "supplementary")] * 2)
        self.assertTrue(all(s["receipt"] and Path(s["receipt"]).exists() for s in sup), "a supplementary run writes its own receipt")
        self.assertFalse(any("ultra-magnus" in l["receipt"] for l in res["legs"]), "no Bachelor leg may point at an ultra-magnus receipt")
        # the UM probe is one probe that never waits for admission long; the UM claim is gone afterwards
        um_probes = [c for c in self.quiet_calls() if "venue=ultra-magnus" in c]
        self.assertEqual(len(um_probes), 2)
        self.assertTrue(all("maxWait=0" in c and "adm=120" in c for c in um_probes), um_probes)
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists(), "the ultra-magnus claim was left behind")
        self.assertFalse((self.claims / "bachelor.claim.json").exists())

    # ---------------------------------------------------------------- VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (EFVLS r3 A5, A4)
    def test_efvls_r3_a5_supplementary_eligibility_is_judged_from_the_planned_bytes(self) -> None:
        """EFVLS r3 A5: supplementary eligibility came from a SECOND read of the path while the child was bound to the planned hash. A spec planned with no supplementary
        block and replaced after the Bachelor leg with one that has it passed eligibility, took ultra-magnus's claim and probe, and only the child refused the bytes. The
        offer now judges the planned bytes after a bounded re-read proves the path still holds them: a typed final skip, no ultra-magnus claim, probe or leg."""
        no_block = {**SUPP_SPEC_BASE, "criteria": {"acceptance": {"cpu": []}}}
        with_block = {**SUPP_SPEC_BASE, "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": []}}}
        # (planned bytes, swapped-in bytes, the typed skip): planned without a block -> the planned bytes say no offer; planned with one and swapped -> the bytes moved
        cases = {
            "planned-without-a-block": (no_block, with_block, "NO_SUPPLEMENTARY_CRITERIA"),
            "planned-with-a-block-then-swapped": (with_block, {**with_block, "playSeconds": 21}, "SPEC_CHANGED_AFTER_PLAN"),
        }
        for label, (first, second, reason) in cases.items():
            with self.subTest(label):
                self.setUp()
                planned = self.case / "swap.json"
                planned.write_text(json.dumps({**first, "legId": "swap"}), encoding="utf-8")
                rd = self.case / "lane-A5"
                r = self.run_chain(rd, [planned], env=self.env(FAKE_SWAP_SPEC_PATH=str(planned), FAKE_SWAP_SPEC_TEXT=json.dumps({**second, "legId": "swap"})))
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertEqual([(l, v) for l, v, _ in self.starts()], [("swap.json", "bachelor")], "a supplementary leg ran on bytes nobody planned")
                self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [], "ultra-magnus was probed for bytes nobody planned")
                sup = chain_result(r.stdout)["supplementary"]
                self.assertEqual([(s["status"], s["reason"]) for s in sup], [("SKIPPED", reason)], sup)
                self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())

    def test_efvls_r3_a4_the_supplementary_path_never_changes_the_planned_digest(self) -> None:
        """EFVLS r3 A4 (NOT-ON-MASTER; a guard): every child of a planned entry, Bachelor repeats and ultra-magnus offers alike, is bound to the sha256 of the planned bytes."""
        import hashlib
        sha_log = self.case / "leg-sha.log"
        rd = self.case / "lane-A4"
        r = self.run_chain(rd, [self.specs[0]], "-Repeats", "2", env=self.env(FAKE_LEG_SHA_LOG=str(sha_log)))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        want = hashlib.sha256(self.specs[0].read_bytes()).hexdigest()
        rows = [l.split() for l in sha_log.read_text(encoding="utf-8").splitlines()]
        self.assertEqual([(v, s) for _, v, s in rows], [("bachelor", want), ("ultra-magnus", want), ("bachelor", want), ("ultra-magnus", want)], rows)

    # ---------------------------------------------------------------- VENUE-CHAIN-SUPP-REREAD-TIMEOUT-CLASS-1 (PR #1000 pass-7 A8)
    SUPP_REREAD_LINE = "    $sRead = Read-VenueLegSpecBytesWithin -Path ([string]$Leg.spec) -BoundSec $sBound -NotAfterUtc $deadline\n"

    # r2 (adversary pass 2 A6): the end state and the chain log cannot see a claim taken and released silently inside the TIMEOUT branch, so the copied VenueChain.psm1 counts
    # every claim attempt. Invoke-VenueClaimAttempt is the one place a claim file is written (the ticketless and the ticketed Request-VenueClaim both reach it).
    # r2 pass 4 A3: counted where a claim is REQUESTED (Request-VenueClaim's entry: ticketless and ticketed, QUEUED answers included), not inside the low-level attempt helper.
    # r2 pass 4 A4: each request is its own new file in the counter folder, written inside try/catch, so the instrumentation shares no file between concurrent chains and
    # can never throw into the runner.
    # r3 (adversary pass 5 A3): the file is the lowest free SLOT, named by its 000000-based number and holding the venue, taken with an atomic CreateNew (a taken slot moves on to the next number), so
    # the slot order IS the request order, across processes and whatever the clock says; the old (QPC tick, pid, guid) key put two requests on one tick in pid/guid order.
    # r3 (adversary pass 5 A2): a request the counter could not record is never silent: the catch leaves a '<folder>.failed-<guid>' file beside the folder (its own new file),
    # and read_claim_attempts refuses to read on one, on a folder that no longer takes a new file, and on any name that is not one contiguous slot sequence.
    CLAIM_ATTEMPT_ANCHOR = ("        [string]$ClaimDir = '', [int]$OwnerPid = $PID, [switch]$UseTicket, $Ticket = $null, [ValidateRange(1, 86400)][int]$TicketStaleAfterSec = 90, "
                            "$NowUtc = $null)\n")
    # (r3: the slot name is the number ALONE and the venue is the file's content: a '<n>.<venue>' name let two venues hold one slot number, which the race row caught)
    # r4 (adversary pass 7 A3): the walk starts at slot 0 and takes the LOWEST free slot, never at the folder's file count, so a stray file (the reader's own probe) never
    # shifts a request past a gap. r4 (pass 7 A4): the last-slot check runs BEFORE each CreateNew, so no 7-digit name is ever written; every slot taken is a '.failed-' marker.
    CLAIM_ATTEMPT_COUNTER = ("    if ($env:VC_TEST_CLAIM_ATTEMPTS) { try { $vcDir = $env:VC_TEST_CLAIM_ATTEMPTS; $vcN = 0; while ($true) { "
                             "if ($vcN -gt 999999) { throw 'no free claim-attempt slot is left' }; "
                             "$vcP = [IO.Path]::Combine($vcDir, ('{0:D6}' -f $vcN)); try { $vcF = [IO.File]::Open($vcP, [IO.FileMode]::CreateNew); break } "
                             "catch [IO.IOException] { if (-not [IO.File]::Exists($vcP)) { throw }; $vcN++ } }; "
                             "try { $vcB = [Text.Encoding]::ASCII.GetBytes([string]$Venue); $vcF.Write($vcB, 0, $vcB.Length) } finally { $vcF.Dispose() } } "
                             "catch { try { [IO.File]::WriteAllText(($env:VC_TEST_CLAIM_ATTEMPTS + '.failed-' + [guid]::NewGuid().ToString('N')), ('{0} {1}' -f $Venue, $_.Exception.Message)) } "
                             "catch { $null = $_ } } }\n")

    @staticmethod
    def read_claim_attempts(folder: Path) -> list[str]:
        """The venue of every claim request the counter recorded in `folder`, in slot order: the order the requests' atomic CreateNew landed. That is request order for
        requests that do not overlap; two that overlap are ordered by which one reserved its slot first, not by which one entered Request-VenueClaim first (r3 pass 6 A4).
        r3 (adversary pass 5 A2, A3): raises AssertionError, never a short or reordered list, when the counter could not record a request (a '.failed-*' file beside the
        folder), when the folder is missing or no longer takes a new file, or when a name is not a slot of one contiguous 000000.. sequence."""
        import glob
        import uuid
        failed = sorted(folder.parent.glob(glob.escape(folder.name) + ".failed-*"))
        if failed:
            raise AssertionError(f"the claim-attempt counter could not record a request: {[p.read_text(encoding='utf-8') for p in failed]}")
        if not folder.is_dir():
            raise AssertionError(f"no claim-attempt counter folder at {folder}")
        probe = folder / f"probe-{uuid.uuid4().hex}.tmp"
        try:
            probe.write_bytes(b"")
            probe.unlink()
        except OSError as e:
            raise AssertionError(f"the claim-attempt counter folder no longer takes a new file, so a request may have gone unrecorded: {e}") from e
        rows = []
        for p in folder.iterdir():
            venue = p.read_bytes().decode("ascii", errors="replace") if CLAIM_ATTEMPT_SLOT.fullmatch(p.name) else ""
            if not CLAIM_ATTEMPT_VENUE.fullmatch(venue):
                raise AssertionError(f"not a claim-attempt slot (a 6-digit name holding the venue; anything else cannot carry request order): {p.name!r} {venue!r}")
            rows.append((int(p.name), venue))
        rows.sort()
        if [n for n, _ in rows] != list(range(len(rows))):
            raise AssertionError(f"the claim-attempt slots are not one contiguous sequence: {rows}")
        return [v for _, v in rows]

    def multi_mutated_runner(self, edits: list[tuple[str, str]]) -> Path:
        """The real runner with each (old, new) applied once (each anchor must occur exactly once), beside a VenueChain.psm1 copy that counts every claim attempt."""
        d = Path(tempfile.mkdtemp(prefix="mut-", dir=self.case))
        text = RUNNER.read_text(encoding="utf-8")
        for old, new in edits:
            self.assertEqual(text.count(old), 1, f"mutation anchor count changed: {old!r}")
            text = text.replace(old, new)
        copy_runner_for_test(d)   # r3 (pass 5 A4): with the legs\ and legsets\ trees
        (d / RUNNER.name).write_text(text, encoding="utf-8")
        vc = d / "VenueChain.psm1"
        vtext = vc.read_text(encoding="utf-8")
        self.assertEqual(vtext.count(self.CLAIM_ATTEMPT_ANCHOR), 1, "the claim-attempt counter's anchor in VenueChain.psm1 changed")
        vc.write_text(vtext.replace(self.CLAIM_ATTEMPT_ANCHOR, self.CLAIM_ATTEMPT_ANCHOR + self.CLAIM_ATTEMPT_COUNTER), encoding="utf-8")
        return d / RUNNER.name

    def supp_reread_run(self, runner: Path, label: str) -> tuple[list[dict], list[str]]:
        """One chain run of the re-read rows: the end-state and chain-log checks, then (supplementary rows, the venue of every claim attempt in order)."""
        rd = self.case / f"lane-REREAD-{label}"
        attempts = self.case / f"claim-attempts-{label}"
        attempts.mkdir()
        r = self.run_chain(rd, [self.specs[0]], runner=runner, env=self.env(VC_TEST_CLAIM_ATTEMPTS=str(attempts)))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor"], "a supplementary leg ran on a re-read that never answered")
        self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [], "ultra-magnus was probed on a re-read that never answered")
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())
        # (adversary A4: the end state alone cannot see a claim taken and released inside the TIMEOUT branch; the log records every ultra-magnus claim the chain took)
        log = self.chain_log(rd)
        self.assertEqual([l for l in log if "SUPPLEMENTARY_CLAIM_" in l or ("CLAIM" in l and "ultra-magnus" in l and "SUPPLEMENTARY_SKIPPED" not in l)], [], log)
        sup = chain_result(r.stdout)["supplementary"]
        self.assertEqual(len(sup), 1, f"one offer of one leg is one typed result row (r2 pass 4 A6): {r.stdout}")
        return sup, self.read_claim_attempts(attempts)

    def supp_reread_rows(self, runner: Path, label: str) -> list[dict]:
        sup, attempts = self.supp_reread_run(runner, label)
        # r2 (adversary pass 2 A6, pass 3 A3): the ONE claim attempt is the Bachelor leg's own (the control that the counter is wired); no other claim, of either venue,
        # was even attempted on a re-read that never answered
        self.assertEqual(attempts, ["bachelor"], f"a claim was attempted beyond the Bachelor leg's own on a re-read that never answered: {attempts}")
        return sup

    # ---------------------------------------------------------------- r3: the counter itself (adversary pass 5 A2, A3) and these copies' plan inputs (A4)
    def counter_module_dir(self) -> Path:
        """A runner copy whose VenueChain.psm1 carries the claim-attempt counter (only the module is used)."""
        d = Path(tempfile.mkdtemp(prefix="cnt-", dir=self.case))
        copy_runner_for_test(d)
        vc = d / "VenueChain.psm1"
        vtext = vc.read_text(encoding="utf-8")
        self.assertEqual(vtext.count(self.CLAIM_ATTEMPT_ANCHOR), 1, "the claim-attempt counter's anchor in VenueChain.psm1 changed")
        vc.write_text(vtext.replace(self.CLAIM_ATTEMPT_ANCHOR, self.CLAIM_ATTEMPT_ANCHOR + self.CLAIM_ATTEMPT_COUNTER), encoding="utf-8")
        return d

    def request_claims_args(self, module_dir: Path, venues: list[str]) -> list[str]:
        """One pwsh process that requests, through the counted Request-VenueClaim, a ticketless claim on each venue in order (and releases each one it is granted)."""
        lines = [f"Import-Module '{module_dir / 'VenueChain.psm1'}' -Force"]
        for v in venues:
            lines.append(f"$q = Request-VenueClaim -Venue '{v}' -RunDir '{self.case}' -TtlSec 60 -ClaimDir '{self.claims}'; "
                         f"if ($q.granted) {{ $null = Release-VenueClaim -Venue '{v}' -Nonce $q.claim.nonce -ClaimDir '{self.claims}' }}")
        return [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "; ".join(lines)]

    def request_claims(self, module_dir: Path, attempts: Path, venues: list[str]) -> subprocess.CompletedProcess:
        return subprocess.run(self.request_claims_args(module_dir, venues), capture_output=True, text=True, timeout=120, env=self.env(VC_TEST_CLAIM_ATTEMPTS=str(attempts)))

    def test_r3_a2_a_request_the_counter_could_not_record_is_never_read_as_no_request(self) -> None:
        """Adversary pass 5 A2 (introduced minor): the counter swallowed a failed stamp, so a request it could not record read as no request at all. The adversary's input:
        new files denied in the still-readable counter folder (ClaimDir writable), then ticketless requests. The counter still never throws into the caller, and the read
        fails (AssertionError) instead of returning a short list. Control: the same requests with the folder writable read back exactly, in order."""
        mod = self.counter_module_dir()
        denied = self.case / "claim-attempts-denied"
        denied.mkdir()
        user = os.environ.get("USERNAME", "")
        deny = subprocess.run(["icacls", str(denied), "/deny", f"{user}:(WD)"], capture_output=True, text=True)
        self.assertEqual(deny.returncode, 0, deny.stdout + deny.stderr)
        try:
            r = self.request_claims(mod, denied, ["bachelor", "ultra-magnus"])
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertTrue(denied.is_dir(), "the counter folder must stay readable for this input")
            with self.assertRaises(AssertionError, msg="a request the counter could not record read as no request"):
                self.read_claim_attempts(denied)
        finally:
            subprocess.run(["icacls", str(denied), "/remove:d", user], capture_output=True, text=True)
        ok = self.case / "claim-attempts-ok"
        ok.mkdir()
        r = self.request_claims(mod, ok, ["bachelor", "ultra-magnus"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.read_claim_attempts(ok), ["bachelor", "ultra-magnus"])
        with self.assertRaises(AssertionError, msg="a missing counter folder read as no request"):
            self.read_claim_attempts(self.case / "claim-attempts-never-made")

    def test_r3_a3_the_counter_reads_back_in_request_order_whatever_the_clock_and_pid(self) -> None:
        """Adversary pass 5 A3 (introduced minor): names keyed by (QPC tick, pid, guid) put two requests stamped on one tick in pid/guid order, not request order. Each
        request now takes the next free slot (000000, 000001, ...) with an atomic CreateNew, so the order read back is the slot order whatever the clock or pid says.
        (1) the adversary's input, Bachelor first under pid 9000 and ultra-magnus second under pid 1000 on tick 42, is a name the reader refuses (it cannot carry request
        order); (2) requests from one process per request read back in request order; (3) racing processes take one slot per request, no gap and no duplicate."""
        legacy = self.case / "claim-attempts-legacy"
        legacy.mkdir()
        (legacy / f"{42:020d}-9000-{'a' * 32}.bachelor").write_text("", encoding="utf-8")
        (legacy / f"{42:020d}-1000-{'b' * 32}.ultra-magnus").write_text("", encoding="utf-8")
        with self.assertRaises(AssertionError, msg="a tick-keyed name pair read back as a request order"):
            self.read_claim_attempts(legacy)
        mod = self.counter_module_dir()
        seq = self.case / "claim-attempts-seq"
        seq.mkdir()
        want = ["ultra-magnus", "bachelor", "bachelor", "ultra-magnus"]
        for v in want:
            r = self.request_claims(mod, seq, [v])
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.read_claim_attempts(seq), want)
        race = self.case / "claim-attempts-race"
        race.mkdir()
        procs = [subprocess.Popen(self.request_claims_args(mod, [v] * 5), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                  env=self.env(VC_TEST_CLAIM_ATTEMPTS=str(race))) for v in ("bachelor", "ultra-magnus", "bachelor", "ultra-magnus")]
        for p in procs:
            out, _ = p.communicate(timeout=180)
            self.assertEqual(p.returncode, 0, out)
        got = self.read_claim_attempts(race)   # raises on a gap or a duplicate slot
        self.assertEqual((len(got), got.count("bachelor"), got.count("ultra-magnus")), (20, 10, 10), got)

    def test_r3_pass6_a5_the_reader_takes_exactly_the_writers_ascii_slot_and_venue(self) -> None:
        """Adversary pass 6 A5 (introduced minor): the slot regex took Unicode digits (six U+0660 read as slot 0) and the venue regex took a trailing LF ('bachelor\\n'),
        while a venue the claim module accepts ('1') was refused. The reader now matches ASCII only, whole-string, and takes a venue that starts with a digit."""
        for label, name, content in (("arabic-indic-digits", "٠" * 6, "bachelor"), ("trailing-lf", "000000", "bachelor\n"), ("upper", "000000", "Bachelor")):
            with self.subTest(label):
                d = self.case / f"claim-attempts-bad-{label}"
                d.mkdir()
                (d / name).write_bytes(content.encode("utf-8"))
                with self.assertRaises(AssertionError, msg=f"the reader took a slot the counter never writes: {name!r} {content!r}"):
                    self.read_claim_attempts(d)
        mod = self.counter_module_dir()
        ok = self.case / "claim-attempts-digit-venue"
        ok.mkdir()
        r = self.request_claims(mod, ok, ["1", "bachelor"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.read_claim_attempts(ok), ["1", "bachelor"])

    def request_claims_per_folder(self, module_dir: Path, jobs: list[tuple[Path, str]]) -> subprocess.CompletedProcess:
        """ONE pwsh process that makes one counted ticketless request per (counter folder, venue) job, pointing the counter at that job's folder first (and releases
        each claim it is granted): a sweep over many folders costs one module import."""
        lines = [f"Import-Module '{module_dir / 'VenueChain.psm1'}' -Force"]
        for folder, v in jobs:
            lines.append(f"$env:VC_TEST_CLAIM_ATTEMPTS = '{folder}'; $q = Request-VenueClaim -Venue '{v}' -RunDir '{self.case}' -TtlSec 60 -ClaimDir '{self.claims}'; "
                         f"if ($q.granted) {{ $null = Release-VenueClaim -Venue '{v}' -Nonce $q.claim.nonce -ClaimDir '{self.claims}' }}")
        return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "; ".join(lines)], capture_output=True, text=True, timeout=300, env=self.env())

    def test_r4_pass7_a3_a_stray_file_in_the_counter_folder_never_shifts_the_next_slot(self) -> None:
        """Adversary pass 7 A3 (introduced minor): the counter started at the folder's FILE COUNT, so the reader's own probe-<guid>.tmp (made and removed to prove the folder
        still takes a file), present while a request counted the folder, put that request in 000001; after the probe went, the only request read as a gap. The counter now
        takes the LOWEST free slot, so a stray file never shifts it. Rows: a probe beside no slot, beside 000000, and beside 000000..000002."""
        mod = self.counter_module_dir()
        jobs, cases = [], []
        for before in (0, 1, 3):
            d = self.case / f"claim-attempts-probe-{before}"
            d.mkdir()
            for n in range(before):
                (d / f"{n:06d}").write_bytes(b"ultra-magnus")
            probe = d / "probe-0123456789abcdef0123456789abcdef.tmp"   # the reader's probe, paused before its unlink
            probe.write_bytes(b"")
            jobs.append((d, "bachelor"))
            cases.append((d, probe, ["ultra-magnus"] * before + ["bachelor"]))
        r = self.request_claims_per_folder(mod, jobs)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        for d, probe, want in cases:
            with self.subTest(before=len(want) - 1):
                probe.unlink()   # the reader resumes and removes its probe
                self.assertEqual(self.read_claim_attempts(d), want, sorted(p.name for p in d.iterdir()))

    def test_r4_pass7_a4_the_counter_never_writes_a_slot_its_reader_refuses_sweep_over_the_last_slot(self) -> None:
        """Adversary pass 7 A4 (introduced minor): with every slot 000000..999999 taken, D6 formatted 1000000 and CreateNew took it before the limit check, a name the
        reader refuses. Sweep (the counter narrowed to ONE digit, so the slot space 0..9 is small enough to fill): k = 0..10 slots already taken, one more request each.
        k <= 9: the request lands in slot k and the folder reads back k+1 rows; k = 10 (every slot taken): no file outside the slot space is written, and the request is
        a '.failed-' marker beside the folder (never silent). RED on 89486b80 at k = 10 only (slot '10'). Width 2 at k = 99 and k = 100 is the same edge one digit up."""
        mod = self.counter_module_dir()
        vc = mod / "VenueChain.psm1"
        text = vc.read_text(encoding="utf-8")
        self.assertEqual((text.count("{0:D6}"), text.count("999999")), (1, 1), "the counter's slot width or last-slot token changed")
        cases = [(1, k) for k in range(11)] + [(2, 99), (2, 100)]
        for width in (1, 2):
            narrowed = self.case / f"cnt-width-{width}"
            shutil.copytree(mod, narrowed)
            (narrowed / "VenueChain.psm1").write_text(text.replace("{0:D6}", "{0:D%d}" % width).replace("999999", "9" * width), encoding="utf-8")
            jobs = []
            for w, k in cases:
                if w != width:
                    continue
                d = self.case / f"claim-attempts-w{w}-k{k}"
                d.mkdir()
                for n in range(k):
                    (d / f"{n:0{w}d}").write_bytes(b"bachelor")
                jobs.append((d, "ultra-magnus"))
            r = self.request_claims_per_folder(narrowed, jobs)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        for w, k in cases:
            with self.subTest(width=w, taken=k):
                d = self.case / f"claim-attempts-w{w}-k{k}"
                names = sorted(p.name for p in d.iterdir())
                self.assertTrue(all(re.fullmatch(r"[0-9]{%d}" % w, n, re.ASCII) for n in names), f"the counter wrote a name outside its {w}-digit slot space: {names}")
                markers = sorted(self.case.glob(glob.escape(d.name) + ".failed-*"))
                if k < 10 ** w:
                    self.assertEqual(markers, [], [m.read_text(encoding="utf-8") for m in markers])
                    self.assertEqual(names, [f"{n:0{w}d}" for n in range(k + 1)])
                    self.assertEqual((d / f"{k:0{w}d}").read_bytes(), b"ultra-magnus")
                else:
                    self.assertEqual(len(markers), 1, f"a request with every slot taken was silent: {names}")
                    self.assertEqual(len(names), k, names)

    def test_r4_pass7_a5_a_runner_copy_with_the_same_names_and_other_bytes_is_refused(self) -> None:
        """Adversary pass 7 A5 (introduced minor): the copy check compared names only, so a copy whose legsets\\display-matrix.json was emptied to {} passed it and still
        refused -LegSet with exit 2. Each data folder is now compared name AND bytes. Control: an untouched copy passes."""
        d = Path(tempfile.mkdtemp(prefix="a5-", dir=self.case))
        copy = copy_runner_for_test(d)
        assert_plan_inputs_copied(self, copy)
        target = d / "legsets" / "display-matrix.json"
        self.assertTrue(target.is_file(), "the committed display-matrix leg set moved")
        target.write_text("{}", encoding="utf-8")
        with self.assertRaises(AssertionError, msg="a copy with the same names and other bytes passed the copy check"):
            assert_plan_inputs_copied(self, copy)

    def test_r4_pass6_a3_the_supplementary_env_refuses_an_empty_counter_folder_value(self) -> None:
        """Adversary pass 6 A3 (second input, introduced minor): env(VC_TEST_CLAIM_ATTEMPTS='') turned the counter off (its guard is the value's truthiness), so a
        "no claim" row read an empty list after a real request. This class's env() now refuses it; a real folder is still accepted."""
        with self.assertRaises(AssertionError, msg="VenueChainSupplementaryTests.env took VC_TEST_CLAIM_ATTEMPTS=''"):
            self.env(VC_TEST_CLAIM_ATTEMPTS="")
        self.assertEqual(self.env(VC_TEST_CLAIM_ATTEMPTS=str(self.case))["VC_TEST_CLAIM_ATTEMPTS"], str(self.case))
        # (VenueChainRunnerTests.test_r4_pass6_a3_the_runner_env_refuses_an_empty_counter_folder_value is the sibling row for the other class's env())

    def test_r3_a4_the_supplementary_runner_copies_carry_the_runner_relative_plan_inputs(self) -> None:
        """Adversary pass 5 A4 siblings: this class's mutated_runner and multi_mutated_runner copies hold the runner's legs\\ and legsets\\ trees too."""
        anchor = "\n$suppSpecReadCapSec = 30.0 "
        assert_plan_inputs_copied(self, self.mutated_runner(anchor, anchor, 1))
        assert_plan_inputs_copied(self, self.multi_mutated_runner([(anchor, anchor)]))

    def test_supp_reread_rows_see_a_claim_taken_and_released_inside_the_timeout_branch(self) -> None:
        """Adversary pass 2 A6 (introduced minor): a ticketless ultra-magnus claim taken and released at once inside the TIMEOUT branch leaves no claim file and no chain-log
        line, so the end-state and log checks pass on it. The claim-attempt counter sees it. Seam: the cap is cut to 1 s and the re-read stalls 6 s (SPEC_READ_TIMEOUT)."""
        timeout_branch = "    if ($sRead.state -ceq 'TIMEOUT') {\n"
        # pass 3 A3: the same silent round trip on the Bachelor venue (its own leg's claim was already released) is a SECOND bachelor attempt, which a membership test missed
        for venue_expr, want in (("$suppVenue", ["bachelor", "ultra-magnus"]), ("'bachelor'", ["bachelor", "bachelor"])):
            with self.subTest(venue=venue_expr):
                self.leg_log.unlink(missing_ok=True)
                self.quiet_log.unlink(missing_ok=True)
                silent = (timeout_branch + f"        $q6 = Request-VenueClaim -Venue {venue_expr} -RunDir $RunDir -TtlSec 60 -ClaimDir $ClaimDir; "
                          f"if ($q6.granted) {{ $null = Release-VenueClaim -Venue {venue_expr} -Nonce $q6.claim.nonce -ClaimDir $ClaimDir }}\n")
                mut = self.multi_mutated_runner([("\n$suppSpecReadCapSec = 30.0 ", "\n$suppSpecReadCapSec = 1.0 "),
                                                 (self.SUPP_REREAD_LINE, self.SUPP_REREAD_LINE.replace("-BoundSec $sBound ", "-BoundSec $sBound -DelayMs 6000 ")),
                                                 (timeout_branch, silent)])
                sup, attempts = self.supp_reread_run(mut, f"a6-silent-claim-{venue_expr.strip(chr(36)).strip(chr(39))}")   # the end-state and log checks cannot see it
                self.assertEqual({(s["status"], s["reason"]) for s in sup}, {("SKIPPED", "SPEC_READ_TIMEOUT")}, sup)
                self.assertEqual(attempts, want, f"the counter missed a claim taken and released inside the TIMEOUT branch: {attempts}")
                self.assertNotEqual(attempts, ["bachelor"], "supp_reread_rows' exact check would pass this run")

    def test_supp_reread_timeout_class_sweep_over_the_wall_end_and_the_room_left(self) -> None:
        """TIMING-BOUND sweep (r2) of the re-read's TIMEOUT class over both of its timing inputs, with the cap cut to 1 s and the re-read stalled 6 s:
        (1) the wall-clock end (-NotAfterUtc) moved to o ms after the full-cap bound was taken, then restored to the far deadline before the room check: a wall end before
            the cap cuts the wait short (DEADLINE_NEAR), one after it lets the cap fire first (SPEC_READ_TIMEOUT). Points stay 300 ms clear of the 1 s cap on each side,
            because the monotonic wait also holds the few ms between the Stopwatch start and the native entry.
        (2) the room the caller has left when it judges a TIMEOUT that the CAP ended, r s: always SPEC_READ_TIMEOUT. r8 (sol B1 on 564721d9): the expected label comes from the end
            that really stopped the native wait, never from the caller's room, so -0.5 and 0.0 s changed from DEADLINE_NEAR.
        RED on caa40e1f (every wall point is SPEC_READ_TIMEOUT), on 2f5a5278 (the room points 0.3 to 1.99 s are DEADLINE_NEAR) and on 564721d9 (the room points -0.5 and 0.0 s are)."""
        timeout_branch = "    if ($sRead.state -ceq 'TIMEOUT') {\n"
        stalled = self.SUPP_REREAD_LINE.replace("-BoundSec $sBound ", "-BoundSec $sBound -DelayMs 6000 ")
        cap = ("\n$suppSpecReadCapSec = 30.0 ", "\n$suppSpecReadCapSec = 1.0 ")
        wall_points = [(0, "DEADLINE_NEAR"), (100, "DEADLINE_NEAR"), (300, "DEADLINE_NEAR"), (500, "DEADLINE_NEAR"), (700, "DEADLINE_NEAR"),
                       (1300, "SPEC_READ_TIMEOUT"), (2000, "SPEC_READ_TIMEOUT"), (None, "SPEC_READ_TIMEOUT")]
        # (r6: 1.9 and 1.99 s sit just inside the 2 s reserve and 2.3 s above it: the reserve does not decide this class; r8: nor does the room)
        room_points = [(-0.5, "SPEC_READ_TIMEOUT"), (0.0, "SPEC_READ_TIMEOUT"),
                       (0.3, "SPEC_READ_TIMEOUT"), (1.0, "SPEC_READ_TIMEOUT"), (1.7, "SPEC_READ_TIMEOUT"), (1.9, "SPEC_READ_TIMEOUT"), (1.99, "SPEC_READ_TIMEOUT"),
                       (2.3, "SPEC_READ_TIMEOUT"), (4.0, "SPEC_READ_TIMEOUT"), (30.0, "SPEC_READ_TIMEOUT")]
        got: list[tuple[str, object, set]] = []

        def fresh_logs() -> None:   # one chain run per point: the fixture's leg and probe logs are per case, so each point starts them empty
            self.leg_log.unlink(missing_ok=True)
            self.quiet_log.unlink(missing_ok=True)

        for o, want in wall_points:
            with self.subTest(wall_end_ms=o):
                fresh_logs()
                read = stalled if o is None else (f"    $dvSaved = $deadline; $deadline = [DateTime]::UtcNow.AddMilliseconds({o})\n" + stalled + "    $deadline = $dvSaved\n")
                sup = self.supp_reread_rows(self.multi_mutated_runner([cap, (self.SUPP_REREAD_LINE, read)]), f"sweep-wall-{o}")
                reasons = {(s["status"], s["reason"]) for s in sup}
                got.append(("wall", o, reasons))
                self.assertEqual(reasons, {("SKIPPED", want)}, sup)
        for r, want in room_points:
            with self.subTest(room_sec=r):
                fresh_logs()
                room = timeout_branch + f"        $deadline = [DateTime]::UtcNow.AddSeconds({r})\n"
                sup = self.supp_reread_rows(self.multi_mutated_runner([cap, (self.SUPP_REREAD_LINE, stalled), (timeout_branch, room)]), f"sweep-room-{r}")
                reasons = {(s["status"], s["reason"]) for s in sup}
                got.append(("room", r, reasons))
                self.assertEqual(reasons, {("SKIPPED", want)}, sup)
        self.assertEqual(len(got), len(wall_points) + len(room_points), got)

    def test_supp_reread_a1_wall_cut_then_a_late_resume_is_the_deadlines(self) -> None:
        """A1 (adversary-15b360c5.json), closed for the re-read in r8; this row was pinned at SPEC_READ_TIMEOUT until then. The native wait is cut by the wall-clock end, the
        clock is restored, and the caller resumes only after the cap would have run out: no time the caller can sample tells that from a whole-cap wait, but the reader's stop
        cause does, so it is DEADLINE_NEAR. Seam: cap 1 s, a wall end 0.3 s out for the read, restored, then a 1.5 s late resume. (The planning read and the census keep A1.)"""
        mut = self.multi_mutated_runner([("\n$suppSpecReadCapSec = 30.0 ", "\n$suppSpecReadCapSec = 1.0 "),
                                         (self.SUPP_REREAD_LINE, "    $dvSaved = $deadline; $deadline = [DateTime]::UtcNow.AddMilliseconds(300)\n"
                                          + self.SUPP_REREAD_LINE.replace("-BoundSec $sBound ", "-BoundSec $sBound -DelayMs 6000 ")
                                          + "    $deadline = $dvSaved; [Threading.Thread]::Sleep(1500)\n")])
        sup = self.supp_reread_rows(mut, "a1-late-resume")
        self.assertEqual({(s["status"], s["reason"]) for s in sup}, {("SKIPPED", "DEADLINE_NEAR")}, sup)
        self.assertTrue(all("remainingSec=" in s["detail"] and "the leg spec's re-read" in s["detail"] for s in sup), sup)

    def test_supp_reread_cut_by_the_wall_clock_end_is_the_deadline_class(self) -> None:
        """PR #1000 pass-7 A8: the supplementary re-read classified a TIMEOUT by its original bound only, so a re-read handed the full 30 s cap and then cut early by the
        wall-clock end (-NotAfterUtc: the clock stepped toward -DeadlineUtc during the read) was reported SPEC_READ_TIMEOUT 'bounded 30 s re-read'. It is now classified by the
        room it actually had, as the main read (Read-PlanSpec) and the census are: the deadline's class, DEADLINE_NEAR. Seam: in a copy of the runner the function-local
        deadline moves to 1 s out after the full-cap bound is taken (the wall clock stepping forward), and the re-read stalls 6 s."""
        mut = self.multi_mutated_runner([(self.SUPP_REREAD_LINE, "    $deadline = [DateTime]::UtcNow.AddSeconds(1.0)\n"
                                          + self.SUPP_REREAD_LINE.replace("-BoundSec $sBound ", "-BoundSec $sBound -DelayMs 6000 "))])
        sup = self.supp_reread_rows(mut, "wallclock")
        self.assertEqual({(s["status"], s["reason"]) for s in sup}, {("SKIPPED", "DEADLINE_NEAR")}, sup)
        self.assertTrue(all("the leg spec's re-read" in s["detail"] and "30 s" not in s["detail"] for s in sup), sup)

    def test_supp_reread_cut_by_a_clock_that_stepped_back_is_the_deadline_class(self) -> None:
        """Adversary A1 on caa40e1f: the wall clock crosses the deadline during the re-read (the native wait ends at -NotAfterUtc) and steps back before the room check, so the
        room left looks ample. Whether the re-read waited its whole 30 s is measured on a monotonic clock: a 1 s wait is the deadline's, DEADLINE_NEAR."""
        mut = self.multi_mutated_runner([(self.SUPP_REREAD_LINE, "    $dvSaved = $deadline; $deadline = [DateTime]::UtcNow.AddSeconds(1.0)\n"
                                          + self.SUPP_REREAD_LINE.replace("-BoundSec $sBound ", "-BoundSec $sBound -DelayMs 6000 ") + "    $deadline = $dvSaved\n")])
        sup = self.supp_reread_rows(mut, "rollback")
        self.assertEqual({(s["status"], s["reason"]) for s in sup}, {("SKIPPED", "DEADLINE_NEAR")}, sup)

    def test_supp_reread_that_used_its_whole_cap_with_room_left_stays_spec_read_timeout(self) -> None:
        """The other side of pass-7 A8: a re-read that used its whole cap while the deadline is still far is the typed SPEC_READ_TIMEOUT (retried), never the deadline's.
        The cap is cut to 1 s in a copy of the runner so the row does not wait 30 s; the re-read stalls 6 s with ~170 s of room left."""
        mut = self.multi_mutated_runner([("\n$suppSpecReadCapSec = 30.0 ", "\n$suppSpecReadCapSec = 1.0 "),
                                         (self.SUPP_REREAD_LINE, self.SUPP_REREAD_LINE.replace("-BoundSec $sBound ", "-BoundSec $sBound -DelayMs 6000 "))])
        sup = self.supp_reread_rows(mut, "fullcap")
        self.assertEqual({(s["status"], s["reason"]) for s in sup}, {("SKIPPED", "SPEC_READ_TIMEOUT")}, sup)
        self.assertTrue(all("bounded 1 s re-read" in s["detail"] for s in sup), sup)

    def test_supp_reread_b1_a_whole_cap_wait_inside_the_reserve_is_spec_read_timeout(self) -> None:
        """sol B1 on 2f5a5278 (a regression from the base): the full-cap bound is taken, the native read starts with the cap plus 1.8 s left, a stalled read uses its whole cap
        and returns with about 1.8 s left. The cap ended that wait, so it is SPEC_READ_TIMEOUT, not DEADLINE_NEAR. The deadline is never restored here: the native wait runs
        against the same end the room is judged by. Seam: cap 1 s, the local deadline 2.8 s out at the read, a 6 s stall."""
        mut = self.multi_mutated_runner([("\n$suppSpecReadCapSec = 30.0 ", "\n$suppSpecReadCapSec = 1.0 "),
                                         (self.SUPP_REREAD_LINE, "    $deadline = [DateTime]::UtcNow.AddSeconds(2.8)\n"
                                          + self.SUPP_REREAD_LINE.replace("-BoundSec $sBound ", "-BoundSec $sBound -DelayMs 6000 "))])
        sup = self.supp_reread_rows(mut, "b1-reserve")
        self.assertEqual({(s["status"], s["reason"]) for s in sup}, {("SKIPPED", "SPEC_READ_TIMEOUT")}, sup)
        self.assertTrue(all("bounded 1 s re-read" in s["detail"] for s in sup), sup)

    # r8 (sol B1 on 564721d9): the exact rows run the module's OWN native reader and the runner's OWN statements (from `$sBound =` through the TIMEOUT block) on a fake clock. The
    # module copy's Stopwatch, UtcNow, slice wait and stall seam are replaced by VcClock, whose time moves only when a slice waits or the driver says so, so every tick is exact,
    # nothing sleeps and host load plays no part. Times are in ticks (10000 per ms).
    VC_CLOCK = r"""public static class VcClock {
    static readonly DateTime Start = new DateTime(2026, 12, 25, 12, 0, 0, DateTimeKind.Utc);
    static long mono; static long[] stepAt = new long[0]; static long[] stepBy = new long[0];
    static long workerAt = -1; static long workerPre; static long workerPost;
    static System.Threading.ManualResetEventSlim gate = new System.Threading.ManualResetEventSlim(false);
    static System.Threading.Tasks.Task last;
    static long lateAt = -1; static long lateBy;
    // the caller's slice that reaches `at` returns `by` ticks late (the waiting thread was suspended); Reset clears it
    public static void Late(long at, long by) { lateAt = at; lateBy = by; }
    static long pauseAt; static long pauseBy; static long pauses;
    // the next `count` wall-clock reads from `at` on are each followed by a suspension of `by` ticks (between that read and whatever its thread does next); Reset clears it
    public static void Pause(long at, long by, long count) { pauseAt = at; pauseBy = by; pauses = count; }
    static long monoPauseAt; static long monoPauseBy; static long monoPauses;
    // r9: the same after the next `count` Stopwatch reads from `at` on (between the two clock reads of one look); Reset clears it
    public static void PauseMono(long at, long by, long count) { monoPauseAt = at; monoPauseBy = by; monoPauses = count; }
    static long raceAt = -1; static bool raceSeen; public static bool Raced; public static int Io; static bool inOpen;
    static System.Threading.ManualResetEventSlim atOpen = new System.Threading.ManualResetEventSlim(false);   // no time passes before the worker is in its stalled open
    // r9: after the first wall-clock read at or after `at`, the reading thread is suspended at its NEXT clock read: one tick passes and the reader's worker runs to its end.
    // openStall: the worker stalls inside its open, not before it. Reset clears both.
    public static void Race(long at, bool openStall) { raceAt = at; inOpen = openStall; atOpen.Reset(); }
    static void Meet() { if (raceSeen) { raceSeen = false; raceAt = -1; Raced = true; Finish(); } }
    // one tick passes and the worker runs to its end (the race, or the driver once the answer is back)
    public static void Finish() { mono += 1; gate.Set(); try { last.Wait(); } catch (AggregateException) { } }
    public static Action Between;   // r9: runs once, inside the next Stopwatch read (another thread's work while this look is under way)
    public static long MonoRead() { Meet(); Action act = Between; Between = null; if (act != null) { act(); } long m = mono; if (monoPauses > 0 && mono >= monoPauseAt) { monoPauses--; mono += monoPauseBy; } return m; }
    static long blipAt = -1; static long blipReads;
    // r9: from `at` on the next `reads` wall-clock reads show a clock one hour ahead, then it is back; EndBlip takes it back now
    public static void Blip(long at, long reads) { blipAt = at; blipReads = reads; }
    public static void EndBlip() { blipAt = -1; }
    public static long Mono { get { return mono; } }
    // the wall clock: the monotonic time plus the step in force (the last one whose time has come)
    public static DateTime UtcNow { get { Meet(); if (raceAt >= 0 && mono >= raceAt) { raceSeen = true; }
        if (blipAt >= 0 && mono >= blipAt) { if (--blipReads <= 0) { blipAt = -1; } return Start.AddTicks(mono).AddHours(1); }
        long by = 0; for (int i = 0; i < stepAt.Length; i++) { if (mono >= stepAt[i]) { by = stepBy[i]; } }
        DateTime now = Start.AddTicks(mono + by); if (pauses > 0 && mono >= pauseAt) { pauses--; mono += pauseBy; } return now; } }
    public static void Advance(long ticks) { mono += ticks; }
    public static void Reset(long[] at, long[] by, long wAt, long wPre, long wPost) {
        gate.Set(); if (last != null) { try { last.Wait(); } catch (AggregateException) { } }
        gate = new System.Threading.ManualResetEventSlim(false); last = null; mono = 0; stepAt = at; stepBy = by; workerAt = wAt; workerPre = wPre; workerPost = wPost; lateAt = -1; pauses = 0;
        monoPauses = 0; raceAt = -1; raceSeen = false; Raced = false; Io = 0; inOpen = false; blipAt = -1;
    }
    // the reader's worker stalls here until its time (workerAt), or until the next Reset
    public static void WorkerGate() { if (!inOpen) { gate.Wait(); } }
    public static void OpenGate() { if (inOpen) { atOpen.Set(); gate.Wait(); } }
    // one wait slice: the time passes; at workerAt the clock moves on by workerPre, the worker runs to its end, and workerPost passes before the caller looks again
    public static bool Wait(System.Threading.Tasks.Task t, int ms) {
        last = t; if (inOpen) { atOpen.Wait(); } mono += ms * 10000L;
        if (lateAt >= 0 && mono >= lateAt) { lateAt = -1; mono += lateBy; }
        if (workerAt >= 0 && mono >= workerAt) { workerAt = -1; mono += workerPre; gate.Set(); try { t.Wait(); } catch (AggregateException) { } mono += workerPost; }
        return t.Wait(0);
    }
}
public sealed class VcStopwatch {
    readonly long at = VcClock.Mono; long stopped = -1;
    public static VcStopwatch StartNew() { return new VcStopwatch(); }
    public void Stop() { stopped = VcClock.Mono; }
    public TimeSpan Elapsed { get { return TimeSpan.FromTicks((stopped >= 0 ? stopped : VcClock.MonoRead()) - at); } }
    public long ElapsedMilliseconds { get { return Elapsed.Ticks / TimeSpan.TicksPerMillisecond; } }
}
"""

    FAKE_CLOCK_DRIVER = r"""param([string]$Runner, [string]$PointsFile, [string]$SpecPath)
$ErrorActionPreference = 'Stop'
Import-Module (Join-Path (Split-Path -Parent $Runner) 'VenueLegSpecPreflight.psm1') -Force -DisableNameChecking
$errs = $null; $toks = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($Runner, [ref]$toks, [ref]$errs)
if (@($errs).Count) { throw "the runner does not parse: $($errs[0].Message)" }
$fns = @($ast.FindAll({ $args[0] -is [Management.Automation.Language.FunctionDefinitionAst] }, $true))
$core = @($fns | Where-Object { $_.Name -ceq 'Invoke-SupplementaryCore' })
$all = @($core[0].Body.EndBlock.Statements)
$at = { param($Test) $hit = @(0..($all.Count - 1) | Where-Object { & $Test $all[$_] }); if ($hit.Count -ne 1) { throw "expected one statement for {$Test}, found $($hit.Count)" }; $hit[0] }
$iBound = & $at { $args[0].Extent.Text -clike '$sBound = *' }
$iRead = & $at { $args[0].Extent.Text -clike '$sRead = *' }
$iJudge = & $at { $args[0] -is [Management.Automation.Language.IfStatementAst] -and $args[0].Clauses[0].Item1.Extent.Text -ceq '$sRead.state -ceq ''TIMEOUT''' }
if (-not ($iBound -lt $iRead -and $iRead -lt $iJudge)) { throw 'the re-read is not bound, read, judge in that order' }
$lines = foreach ($i in $iBound..$iJudge) {
    if ($i -eq $iRead) { '[VcClock]::Advance($startDelay)' }
    $all[$i].Extent.Text
    if ($i -eq $iRead) { '$endedAt = [VcClock]::Mono; $raced = [VcClock]::Raced; [VcClock]::Advance($resumeDelay)' }
}
$text = ($lines -join "`n").Replace('[DateTime]::UtcNow', '[VcClock]::UtcNow').Replace('[Diagnostics.Stopwatch]', '[VcStopwatch]')
$called = @($all[$iBound..$iJudge] | ForEach-Object { $_.FindAll({ $args[0] -is [Management.Automation.Language.CommandAst] }, $true) } | ForEach-Object { $_.GetCommandName() } | Where-Object { $_ -and $_ -cne 'Write-SuppSkip' } | Sort-Object -Unique)
foreach ($f in $fns) { if ($called -ccontains $f.Name) { . ([scriptblock]::Create($f.Extent.Text)) } }
$script:skips = [Collections.Generic.List[string]]::new()
function Write-SuppSkip($Leg, $Trigger, $Reason, $Detail, $Final) { $script:skips.Add("$Reason final=$([bool]$Final) $Detail") }
$block = [scriptblock]::Create($text)
$Leg = [pscustomobject]@{ spec = $SpecPath }; $Trigger = 'after-leg'; $suppSpecReadCapSec = 30.0
foreach ($p in ([IO.File]::ReadAllText($PointsFile) | ConvertFrom-Json -NoEnumerate)) {
    [VcClock]::Reset([long[]]@($p.at), [long[]]@($p.by), [long]$p.worker[0], [long]$p.worker[1], [long]$p.worker[2])
    if ($p.late) { [VcClock]::Late([long]$p.late[0], [long]$p.late[1]) }
    if ($p.pause) { [VcClock]::Pause([long]$p.pause[0], [long]$p.pause[1], [long]$p.pause[2]) }
    if ($p.monoPause) { [VcClock]::PauseMono([long]$p.monoPause[0], [long]$p.monoPause[1], [long]$p.monoPause[2]) }
    if ($p.race) { [VcClock]::Race([long]$p.race[0], [bool]$p.race[1]) }
    $script:skips.Clear(); $sRead = $null
    if ($p.kind -ceq 'reread') {
        $deadline = [VcClock]::UtcNow.AddTicks([long]$p.room); $startDelay = [long]$p.startDelay; $resumeDelay = [long]$p.resumeDelay
        . $block
        if ($p.race -and -not [VcClock]::Raced) { [VcClock]::Finish() }   # (no clock was read since the look: the worker runs now)
        [pscustomobject]@{ skips = @($script:skips); state = [string]$sRead.state; stop = [string]$sRead.stop; endedAt = $endedAt; raced = $raced; io = [VcClock]::Io } | ConvertTo-Json -Compress
    } elseif ($p.kind -ceq 'read') {
        $end = $(if ($null -eq $p.end) { $null } else { [VcClock]::UtcNow.AddTicks([long]$p.end) })
        $a = Read-VenueLegSpecBytesWithin -Path $(if ($p.missing) { "$SpecPath.gone" } else { $SpecPath }) -BoundSec ([double]$p.bound) -NotAfterUtc $end
        "$($a.state)/$($a.stop)"
    } else {
        $b = [VenueLegSpecNative+Bound]::new([int]$p.cap, $(if ($null -eq $p.end) { [long]0 } else { [VcClock]::UtcNow.Ticks + [long]$p.end }))
        @(foreach ($op in $p.ops) { if ($op -is [string]) { "$(if ($op -ceq 'over') { $b.Over() } elseif ($op -ceq 'left') { $b.LeftMs() } elseif ($op -ceq 'now') { [VcClock]::Mono / 10000 } elseif ($op -ceq 'other-sees-the-end') { [VcClock]::Between = { [VcClock]::Advance(1); $null = $b.Over(); [VcClock]::Advance(1) }; '-' } else { $b.Cause })" } else { [VcClock]::Advance([long]$op) } }) -join ' '
    }
}
"""

    def fake_clock_runner(self, edits: list[tuple[str, str]]) -> Path:
        """multi_mutated_runner(edits) whose VenueLegSpecPreflight.psm1 copy runs on VcClock (each replaced token's count is pinned) and whose Bound class is public."""
        runner = self.multi_mutated_runner(edits)
        mod = runner.parent / "VenueLegSpecPreflight.psm1"
        text = mod.read_text(encoding="utf-8")
        for old, new, count in (("[DateTime]::UtcNow", "[VcClock]::UtcNow", 1), ("DateTime.UtcNow", "VcClock.UtcNow", None), ("System.Diagnostics.Stopwatch", "VcStopwatch", 2),
                                ("if (delayMs > 0) { System.Threading.Thread.Sleep(delayMs); }", "VcClock.WorkerGate();", 1),
                                ('b.Check("the open answered after the bound");', 'VcClock.OpenGate(); b.Check("the open answered after the bound");', 1),
                                ("using (FileStream fs = new FileStream(path, FileMode.Open, ", "VcClock.Io++; using (FileStream fs = new FileStream(path, FileMode.Open, ", 1),
                                ("string key = RuntimeInformation", "VcClock.Io++; string key = RuntimeInformation", 1), ("int n = fs.Read(", "VcClock.Io++; int n = fs.Read(", 1),
                                ("t.Wait(Math.Min(left, WaitSliceMs))", "VcClock.Wait(t, Math.Min(left, WaitSliceMs))", 1),
                                ("    sealed class Bound {", "    public sealed class Bound {", 1),
                                ("public static class VenueLegSpecNative {", self.VC_CLOCK + "public static class VenueLegSpecNative {", 1)):
            if count is not None:   # (None: every wall-clock read there is, however many)
                self.assertEqual(text.count(old), count, f"the fake clock's anchor count changed: {old!r}")
            self.assertIn(old, text)
            text = text.replace(old, new)
        mod.write_text(text, encoding="utf-8")
        return runner

    @staticmethod
    def reread_point(room: int, start_delay: int = 0, resume_delay: int = 0, steps: tuple = (), worker: tuple = (-1, 0, 0), late: tuple = (), pause: tuple = (),
                     mono_pause: tuple = (), race: tuple = ()) -> dict:
        """One re-read: `room` ticks left when the bound is taken, `start_delay` before the native read starts, `resume_delay` after it returned, `steps` = (time, wall step),
        `worker` = (its time, clock moved on before it looks, and before the caller looks), `late` = (a time, how much later the caller's slice that reaches it returns),
        `pause` = (a time, a suspension after each wall-clock read from then on, how many), `mono_pause` = the same after each Stopwatch read,
        `race` = (a time, the worker stalls inside its open): VcClock.Race."""
        return {"kind": "reread", "room": room, "startDelay": start_delay, "resumeDelay": resume_delay, "at": [a for a, _ in steps], "by": [b for _, b in steps],
                "worker": list(worker), "late": list(late), "pause": list(pause), "monoPause": list(mono_pause), "race": list(race)}

    def fake_clock_answers(self, points: list[dict], edits: list[tuple[str, str]] | None = None) -> list[str]:
        """The driver's one line per point, from the committed runner and module (with `edits` applied to the runner)."""
        runner = self.fake_clock_runner(edits or [])
        driver, data = runner.parent / "fake-clock-driver.ps1", runner.parent / "fake-clock-points.json"
        driver.write_text(self.FAKE_CLOCK_DRIVER, encoding="utf-8")
        data.write_text(json.dumps(points), encoding="utf-8")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(driver), "-Runner", str(runner), "-PointsFile", str(data), "-SpecPath", str(self.specs[0])],
                           capture_output=True, text=True, timeout=300)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        answers = r.stdout.splitlines()
        self.assertEqual(len(answers), len(points), r.stdout + r.stderr)
        return answers

    def reread_labels(self, points: list[dict], edits: list[tuple[str, str]] | None = None) -> list[dict]:
        """Per point {label, detail, state, stop}; every one must be exactly one non-final skip of a TIMEOUT."""
        out = []
        for p, a in zip(points, self.fake_clock_answers(points, edits)):
            row = json.loads(a)
            self.assertEqual((row["state"], len(row["skips"])), ("TIMEOUT", 1), f"{p}: {row}")
            m = re.fullmatch(r"([A-Z_]+) final=False (.*)", row["skips"][0])
            self.assertIsNotNone(m, f"{p}: {row}")
            out.append({"label": m.group(1), "detail": m.group(2), **{k: row[k] for k in ("stop", "endedAt", "raced", "io")}})
        return out

    def test_supp_reread_r8_b1_the_label_is_the_end_that_stopped_the_native_wait(self) -> None:
        """sol B1 on 564721d9. (a) 32050 ms left at the bound, the native wait starts with 32049.4 ms left, its 30 s cap ends it with 2049.4 ms left, and the caller resumes 2048.8 ms
        later with +0.6 ms: SPEC_READ_TIMEOUT. (b) the mirror: the wall end stops the wait at +0.8 ms and the caller samples the same +0.6 ms after the same 32049.4 ms outer
        wait: DEADLINE_NEAR. (c) A1: a wall step ends the wait after 1 s, the clock is restored, and the caller resumes at 30.5 s with ample room: DEADLINE_NEAR.
        RED on 564721d9: (a) and (c). (b) was already right there; r6 (5fad99a7) had it wrong, and a caller cannot tell (a) from (b)."""
        ms, hour = 10_000, 36_000_000_000
        a = self.reread_point(32_050 * ms, 6_000, 20_488_000)
        b = self.reread_point(32_050 * ms, 70_492_000, 2_000)
        c = self.reread_point(180_000 * ms, 0, 29_500 * ms, ((1_000 * ms, hour), (1_000 * ms + 1, 0)))
        got = self.reread_labels([a, b, c])
        for name, row, want, detail in (("a-cap", got[0], "SPEC_READ_TIMEOUT", "bounded 30 s re-read"), ("b-wall", got[1], "DEADLINE_NEAR", "remainingSec=0 (the leg spec's re-read)"),
                                        ("c-a1", got[2], "DEADLINE_NEAR", "remainingSec=149 (the leg spec's re-read)")):
            with self.subTest(name):
                self.assertEqual(row["label"], want, row)
                self.assertIn(detail, row["detail"])

    def test_supp_reread_r8_b1_sweep_over_the_callers_room_for_each_end(self) -> None:
        """The r7 TIMING sweep (the caller's room on both sides of 0 and of 1 ms) with its oracle changed: the expected label is the end that really stopped the native wait, under
        a whole or a deadline-limited bound, never the caller's room. Ends: the cap; the wall end reached with 0.9995 ms left (rooms under 1 ms only: the room can only shrink);
        a wall step that was taken back (any room, A1); the cap of a 29.999 s bound (the deadline's by rule).
        RED on 564721d9: the cap end at every room under 1 ms, and the stepped wall end at every room of 1 ms or more."""
        ms, hour = 10_000, 36_000_000_000
        rooms = {"-1": -ms, "0": 0, "0.1": 1_000, "0.6": 6_000, "0.999": 9_990, "1.0": ms, "1.001": 10_010, "2": 2 * ms, "300": 300 * ms}
        cases, points = [], []
        for label, r in rooms.items():
            cases.append(("cap", label, "SPEC_READ_TIMEOUT"))
            points.append(self.reread_point(32_050 * ms, 6_000, 20_494_000 - r))
            if r < ms:
                cases.append(("wall-end", label, "DEADLINE_NEAR"))
                points.append(self.reread_point(32_050 * ms, 32_050 * ms - (25_000 * ms + 9_995), 9_995 - r))
            cases.append(("wall-step-taken-back", label, "DEADLINE_NEAR"))
            points.append(self.reread_point(32_050 * ms, 0, 31_050 * ms - r, ((1_000 * ms, hour), (1_000 * ms + 1, 0))))
            cases.append(("limited-bound", label, "DEADLINE_NEAR"))
            points.append(self.reread_point(31_999 * ms, 0, 2_000 * ms - r))
        self.assertEqual(len(points), 32)
        for (end, room, want), row in zip(cases, self.reread_labels(points)):
            with self.subTest(end=end, room_ms=room):
                self.assertEqual(row["label"], want, row)

    def test_supp_reread_r8_adv_a1_a2_the_cause_is_the_same_whoever_looks_and_however_late(self) -> None:
        """Adversary A1 and A2 on 4d965a0a, with the r9 rule (hub decision 1: the look that finds the bound over decides, and one that finds both ends passed answers the deadline).
        No clock step, a stalled read, the full 30 s cap. A1: 30000.8 ms left at the native entry is a tie, the deadline's, whether the waiter or
        the worker looks first (the worker looked at exactly 30000 ms and said cap). A2: with 32050 ms left the cap ends the wait at 30000 ms. A first look at 32040 ms still
        says so; one at 32100 ms, past both ends, cannot tell and answers the deadline (r8 expected the cap there: changed in r9). The mirror: a wall end reached first stays the deadline's however late the look is."""
        ms = 10_000
        start, room = 20_492_000, 32_050 * ms
        cases = {
            "a1-the-waiter-looks-first": (self.reread_point(room, start), "DEADLINE_NEAR", "deadline"),
            "a1-the-worker-looks-first": (self.reread_point(room, start, worker=(start + 1_000 * ms, 29_000 * ms, 0)), "DEADLINE_NEAR", "deadline"),
            "a2-the-waiter-looks-before-the-end": (self.reread_point(room, late=(30_000 * ms, 2_040 * ms)), "SPEC_READ_TIMEOUT", "cap"),
            "a2-the-worker-looks-before-the-end": (self.reread_point(room, worker=(1_000 * ms, 31_040 * ms, 0)), "SPEC_READ_TIMEOUT", "cap"),
            "a2-the-waiter-looks-past-both": (self.reread_point(room, late=(30_000 * ms, 2_100 * ms)), "DEADLINE_NEAR", "deadline"),
            "a2-the-worker-looks-past-both": (self.reread_point(room, worker=(1_000 * ms, 31_100 * ms, 0)), "DEADLINE_NEAR", "deadline"),
            "mirror-the-waiter-looks-late": (self.reread_point(room, 7_049 * ms, late=(8_049 * ms, 60_000 * ms)), "DEADLINE_NEAR", "deadline"),
            "mirror-the-worker-looks-late": (self.reread_point(room, 7_049 * ms, worker=(8_049 * ms, 60_000 * ms, 0)), "DEADLINE_NEAR", "deadline"),
        }
        # adversary A1 on 6c0b222f: the looking thread is suspended between its two clock reads, so one sample alone puts the ends 1.2 ms (or 2 s) apart
        for n in (1, 2, 3):
            cases[f"a-tie-seen-through-{n}-suspensions-of-0.4-ms"] = (self.reread_point(room, start, pause=(start + 30_000 * ms, 4_000, n)), "DEADLINE_NEAR", "deadline")
            cases[f"a-tie-seen-by-the-worker-through-{n}"] = (self.reread_point(room, start, worker=(start + 1_000 * ms, 29_000 * ms, 0), pause=(start + 30_000 * ms, 4_000, n)), "DEADLINE_NEAR", "deadline")
            cases[f"the-cap-first-through-{n}-suspensions-of-5-s"] = (self.reread_point(room, pause=(30_000 * ms, 5_000 * ms, n)), "SPEC_READ_TIMEOUT", "cap")
            cases[f"the-end-first-through-{n}-suspensions-of-9-s"] = (self.reread_point(room, 7_049 * ms, pause=(32_050 * ms, 9_000 * ms, n)), "DEADLINE_NEAR", "deadline")
        for (name, (_, label, stop)), row in zip(cases.items(), self.reread_labels([c[0] for c in cases.values()])):
            with self.subTest(name):
                self.assertEqual((row["label"], row["stop"]), (label, stop), row)

    def test_supp_reread_r8_b1_label_and_stop_cause_property(self) -> None:
        """Generated: every timing input of the re-read (the room at the bound, the delay before the native wait, who looks at the clocks first and how late, the delay before the
        caller looks) against an exact integer oracle of the native wait. r9: the first look that finds the bound over decides, so the oracle takes that look's time (the first end, plus
        how late the look is): the cap ended it when the wall end is then still one whole ms or more away, else the deadline did (a tie, or both passed). The label is
        SPEC_READ_TIMEOUT exactly when the bound is the whole cap and the cap ended the wait; no delay after that look ever matters."""
        ms, rng = 10_000, random.Random(1136)
        rows = []   # (room, start delay, resume delay, who looks first, how long after the first end)
        for edge in (30_000, 29_999, 30_001):   # the tie and one ms on each side of it, at each fraction of a ms
            for frac in (0, 1, 5_000, 9_999):
                for resume in (0, 1, 2_000 * ms, 60_000 * ms):
                    rows += [(40_000 * ms, 40_000 * ms - edge * ms - frac, resume, who, resume) for who in ("on-time", "waiter", "worker")]
        for room in (32_000 * ms - 1, 32_000 * ms, 32_000 * ms + 1, 2_000 * ms, 2_000 * ms + 1, 2_001 * ms, 0, -1):   # the whole-cap edge, a bound of 0 and 1 ms, no room
            rows += [(room, 0, 0, "on-time", 0), (room, 0, 5_000 * ms, "on-time", 0)]
        for i in range(200):
            room = rng.randint(-1_000 * ms, 70_000 * ms)
            rows.append((room, rng.choice((0, rng.randint(0, 3_000 * ms), max(0, room - rng.randint(0, 31_000 * ms)))), rng.choice((0, rng.randint(0, 2 * ms), rng.randint(0, 60_000 * ms))),
                         ("on-time", "waiter", "worker")[i % 3], rng.choice((0, rng.randint(0, 2 * ms), rng.randint(0, 60_000 * ms)))))
        want, points, late_rows, past_both = [], [], 0, 0
        for room, start, resume, who, after in rows:
            bound = min(30.0, room / 10_000_000 - 2.0)
            bound_ms, wall = int(max(0.0, bound) * 1000.0), room - start
            first, seams = min(bound_ms * ms, wall), {}   # the first end, in ticks after the native entry; the look comes in the first 50 ms slice, `after` ticks past that end
            look = first
            if who != "on-time" and first >= 100 * ms:
                late_rows += 1
                look += after
                jump = first + after - 50 * ms
                seams = {"late": (start + 50 * ms, jump)} if who == "waiter" else {"worker": (start + 50 * ms, jump, 0)}
            stop = "deadline" if wall <= 0 or (bound_ms > 0 and wall - look < ms) else "cap"
            want.append(("SPEC_READ_TIMEOUT" if bound >= 30.0 and stop == "cap" else "DEADLINE_NEAR", stop))
            past_both += stop == "deadline" and wall // ms > bound_ms > 0
            # the look itself is suspended 0 to 3 times after a wall-clock read (only where a wait runs: a suspension before the native entry is the start delay)
            pause = (start + first, rng.choice((1, 4_000, ms, 5_000 * ms)), rng.randint(0, 3)) if first > 0 else ()
            points.append(self.reread_point(room, start, resume, pause=pause, **seams))
        self.assertGreater(min(want.count(w) for w in (("SPEC_READ_TIMEOUT", "cap"), ("DEADLINE_NEAR", "cap"), ("DEADLINE_NEAR", "deadline"))), 20, "the generator must reach every class")
        self.assertGreater(late_rows, 150, "the generator must reach the late looks")
        self.assertGreater(past_both, 5, "the generator must reach looks that come past both ends though the cap ran out first")
        got = [(g["label"], g["stop"]) for g in self.reread_labels(points)]
        bad = [(r, g, w) for r, g, w in zip(rows, got, want) if g != w]
        self.assertEqual(bad[:5], [], f"{len(bad)} of {len(rows)} re-reads disagree with the exact oracle")

    def test_r8_adv_a5_the_reader_works_in_a_process_that_loaded_an_older_native_type(self) -> None:
        """Adversary A5 on 4d965a0a: the native type is process-wide, so a shell that had imported an older module kept its type, whose ReadWithin has no stop cause, and every read
        failed at overload resolution. The reader now answers OK, FAILED and TIMEOUT with its cause there, and the older type stays for the callers that use it. Adversary A3 on
        6c0b222f: an older type that has a stop cause but another rule is not this module's reader either; only a type compiled from this very source is."""
        spec = self.specs[0]
        old = ("public static class VenueLegSpecNative { @@ "
               "public static int ReadWithin(string p, int d, int t, long n, out byte[] b, out string e) { string i; return ReadWithin(p, d, t, n, out b, out e, out i); } "
               "public static int ReadWithin(string p, int d, int t, long n, out byte[] b, out string e, out string i) { b = new byte[] { 7 }; e = null; i = \"old\"; return 0; } }")
        with_stop = ("public const int StopCap = 1; public static int ReadWithin(string p, int d, int t, long n, out byte[] b, out string e, out string i, out int s) "
                     "{ b = null; e = null; i = null; s = 2; return 2; }")
        for name, extra in (("no-stop-cause", ""), ("another-stop-rule", with_stop)):
            with self.subTest(name):
                got = pwsh_text(
                    f"Add-Type -TypeDefinition '{old.replace('@@', extra)}'; $out = @(); foreach ($round in 1, 2) {{ Import-Module '{DV / 'VenueLegSpecPreflight.psm1'}' -Force -DisableNameChecking; "
                    f"$a = Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec 30; $b = Read-VenueLegSpecBytesWithin -Path '{spec}.gone' -BoundSec 30; "
                    f"$c = Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec 0; $d = Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec 30 -NotAfterUtc ([datetime]'2000-01-01'); "
                    "$out += \"$($a.state)/$($a.stop)/$($a.bytes.Length) $($b.state)/$($b.stop) $($c.state)/$($c.stop) $($d.state)/$($d.stop)\" }; "
                    f"$x = $null; $y = $null; $out += [VenueLegSpecNative]::ReadWithin('{spec}', 0, 1000, 0, [ref]$x, [ref]$y); $out -join ';'")
                one = f"OK//{spec.stat().st_size} FAILED/ TIMEOUT/cap TIMEOUT/deadline"
                self.assertEqual(got, f"{one};{one};0")

    def test_supp_reread_r8_a3_the_real_bound_call_keeps_its_reserve(self) -> None:
        """Pass r7b A3: no row drove the re-read through its own Get-VenueLegSpecReadBoundSec call near the deadline, so a wrong -ReserveSec there changed no row. With 30.8 s left the
        bound is 28.8 s, not the whole cap, so its timeout is DEADLINE_NEAR; the same point on a copy that passes -ReserveSec 0 is SPEC_READ_TIMEOUT, which this row would catch."""
        call = "$sBound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec $suppSpecReadCapSec"
        point = [self.reread_point(30_800 * 10_000)]
        self.assertEqual(self.reread_labels(point)[0]["label"], "DEADLINE_NEAR")
        self.assertEqual(self.reread_labels(point, [(call, call + " -ReserveSec 0")])[0]["label"], "SPEC_READ_TIMEOUT", "the row cannot see a wrong reserve")

    def test_r8_the_native_bound_records_the_first_end_that_stopped_it(self) -> None:
        """The cause where it is made (Bound): 0 none yet, 1 the relative cap, 2 the absolute end. ops: a number moves the clock by that many ticks; 'over' and 'left' ask the bound.
        A tie at one sample is the absolute end's, and so is a sample that finds both ends passed (r9: the two cap-first-seen-late rows changed from the cap); a cause that is set
        never changes, whatever runs out or steps back afterwards."""
        ms, hour = 10_000, 36_000_000_000
        cases = {
            "nothing-over": (1000, 5000 * ms, (), [999 * ms, "over", "left", "cause"], "False 1 0"),
            "cap-first-by-over": (1000, 5000 * ms, (), [1000 * ms, "over", "cause", 9000 * ms, "over", "left", "cause"], "True 1 True 0 1"),
            "cap-first-by-left": (1000, 5000 * ms, (), [1000 * ms, "left", "cause", 9000 * ms, "over", "left", "cause"], "0 1 True 0 1"),
            "end-first-by-over": (5000, 1000 * ms, (), [1000 * ms, "over", "cause", 9000 * ms, "over", "left", "cause"], "True 2 True 0 2"),
            "end-first-by-left-under-one-ms": (5000, 1000 * ms + 8_000, (), [1000 * ms, "over", "cause", "left", "cause", 9000 * ms, "over", "cause"], "False 0 0 2 True 2"),
            # adversary A1/A2 on 4d965a0a, r9 rule: a sample past both ends is the deadline's, whoever takes it; ends less than 1 ms apart are a tie, the deadline's
            "cap-first-seen-late-by-over": (1000, 5000 * ms, (), [9000 * ms, "over", "cause"], "True 2"),
            "cap-first-seen-late-by-left": (1000, 5000 * ms, (), [9000 * ms, "left", "cause"], "0 2"),
            "cap-first-seen-before-the-end-by-over": (1000, 5000 * ms, (), [4999 * ms, "over", "cause"], "True 1"),
            "cap-first-seen-before-the-end-by-left": (1000, 5000 * ms, (), [4999 * ms, "left", "cause"], "0 1"),
            "end-first-seen-late-by-over": (5000, 1000 * ms, (), [9000 * ms, "over", "cause"], "True 2"),
            "tie-under-one-ms-by-over": (1000, 1000 * ms + 8_000, (), [1000 * ms, "over", "cause"], "True 2"),
            "tie-under-one-ms-by-left": (1000, 1000 * ms + 8_000, (), [1000 * ms, "left", "cause"], "0 2"),
            "one-whole-ms-apart-is-the-cap's": (1000, 1001 * ms, (), [1000 * ms, "over", "cause"], "True 1"),
            "both-at-once-by-over": (1000, 1000 * ms, (), [1000 * ms, "over", "cause"], "True 2"),
            "both-at-once-by-left": (1000, 1000 * ms, (), [1000 * ms, "left", "cause"], "0 2"),
            "no-absolute-end": (1000, None, (), [1000 * ms, "over", "cause"], "True 1"),
            "end-then-the-clock-steps-back": (5000, 1000 * ms, ((500 * ms, hour), (501 * ms, 0)), [500 * ms, "over", "cause", 1 * ms, "over", "cause", 9000 * ms, "left", "cause"], "True 2 True 2 0 2"),
        }
        points = [{"kind": "bound", "cap": cap, "end": end, "at": [a for a, _ in steps], "by": [b for _, b in steps], "worker": [-1, 0, 0], "ops": ops}
                  for cap, end, steps, ops, _ in cases.values()]
        # adversary A4 on a73aa2a5: this look has read "running"; the other thread then sees the end (the clock is an hour ahead for one tick), records it and gives up; this look's own
        # clock readings are live again. It answers the record, not its readings.
        for op, over in (("over", "True"), ("left", "0")):
            cases[f"recorded-by-the-other-thread-during-this-look-{op}"] = (30_000, 120_000 * ms, ((1_000 * ms + 1, hour), (1_000 * ms + 2, 0)), (), f"- {over} 2 True 2")
            points.append({"kind": "bound", "cap": 30_000, "end": 120_000 * ms, "at": [1_000 * ms + 1, 1_000 * ms + 2], "by": [hour, 0], "worker": [-1, 0, 0],
                           "ops": [1_000 * ms, "other-sees-the-end", op, "cause", "over", "cause"]})
        # adversary A2 on 6c0b222f: "not over" is answered from ONE wall-clock read, the last thing before the answer. Suspended 2 ms after every read, a look that reads again and again
        # answered "not over" at 101 ms, past the end at 100 ms, from a reading taken at 99 ms.
        cases["not-over-comes-from-one-wall-read"] = (0, 0, (), (), "False 83")
        points.append({"kind": "bound", "cap": 1000, "end": 100 * ms, "at": [], "by": [], "worker": [-1, 0, 0], "pause": [81 * ms, 2 * ms, 10], "ops": [81 * ms, "over", "now"]})
        for (name, case), got in zip(cases.items(), self.fake_clock_answers(points)):
            with self.subTest(name):
                self.assertEqual(got, case[4])

    def test_r8_the_reader_says_which_end_stopped_it(self) -> None:
        """Read-VenueLegSpecBytesWithin's `stop`: 'cap' or 'deadline' on a TIMEOUT, '' on any other answer. worker = (its time, clock moved on before it looks, clock moved on before
        the caller looks): the worker can see an end first, and its cause stands however late the caller resumes and whatever else has run out by then."""
        ms, hour = 10_000, 36_000_000_000
        none = (-1, 0, 0)
        cases = {   # bound s, absolute end (ticks from now, None = none), wall steps, worker, missing file, answer
            "cap-first": (30, 32_000 * ms, (), none, False, "TIMEOUT/cap"),
            "end-first": (30, 20_000 * ms, (), none, False, "TIMEOUT/deadline"),
            "both-at-once": (30, 30_000 * ms, (), none, False, "TIMEOUT/deadline"),
            "cap-with-no-end": (30, None, (), none, False, "TIMEOUT/cap"),
            "entry-no-bound": (0, 5_000 * ms, (), none, False, "TIMEOUT/cap"),
            "entry-no-bound-no-end": (-1, None, (), none, False, "TIMEOUT/cap"),
            "entry-end-passed": (30, 0, (), none, False, "TIMEOUT/deadline"),
            "entry-no-bound-and-end-passed": (0, -1, (), none, False, "TIMEOUT/deadline"),
            "entry-under-one-ms": (30, 1, (), none, False, "TIMEOUT/deadline"),
            "worker-sees-the-end-first": (30, 40_000 * ms, ((1_000 * ms, hour), (1_001 * ms, 0)), (1_000 * ms, 0, 31_000 * ms), False, "TIMEOUT/deadline"),
            "worker-sees-the-cap-first": (30, 30_500 * ms, (), (1_000 * ms, 29_000 * ms, 10_000 * ms), False, "TIMEOUT/cap"),
            "answered-then-the-caller-sleeps-past-the-cap": (30, 90_000 * ms, (), (1_000 * ms, 0, 40_000 * ms), False, "TIMEOUT/cap"),
            "answered-then-the-caller-sleeps-past-the-end": (30, 20_000 * ms, (), (1_000 * ms, 0, 20_000 * ms), False, "TIMEOUT/deadline"),
            "ok": (30, 40_000 * ms, (), (1_000 * ms, 0, 0), False, "OK/"),
            "failed": (30, 40_000 * ms, (), (1_000 * ms, 0, 0), True, "FAILED/"),
        }
        points = [{"kind": "read", "bound": bound, "end": end, "at": [a for a, _ in steps], "by": [b for _, b in steps], "worker": list(worker), "missing": missing}
                  for bound, end, steps, worker, missing, _ in cases.values()]
        for (name, case), got in zip(cases.items(), self.fake_clock_answers(points)):
            with self.subTest(name):
                self.assertEqual(got, case[5])

    def test_r9_a1_the_look_that_sees_the_end_decides_its_cause(self) -> None:
        """Adversary A1 on 41fa4fbd, both directions, swept. The bound asked the clocks again after the look that found it over, so a wall clock that moved while the looking thread
        was suspended there changed the cause. (end-seen) a look sees the deadline through a step of one hour that is then taken back: the deadline's, however long the suspension.
        (cap-seen) a look sees the cap run out with the end far away, and the clock then jumps an hour: the cap's. (jump-inside) the jump falls between the look's own two clock
        reads, so the one sample shows both ends passed: the deadline's, by rule. The first row is the adversary's input. RED on 41fa4fbd: end-seen once the suspension passes the
        cap, and every cap-seen row."""
        ms, hour, room = 10_000, 36_000_000_000, 120_000 * 10_000
        rows = {"adversary-a1": (self.reread_point(room, steps=((1_000 * ms, hour), (1_000 * ms + 1, 0)), pause=(1_000 * ms, 31_000 * ms, 1)), "DEADLINE_NEAR", "deadline")}
        for by in (1, 4_000, ms, 3 * ms, 28_999 * ms, 29_000 * ms, 29_001 * ms, 60_000 * ms):
            for back in sorted({1, by // 2 or 1, by}):   # the clock moves this long after the look, never later than the thread resumes
                for who, worker in (("waiter", (-1, 0, 0)), ("worker", (1_000 * ms, 0, 0))):
                    rows[f"end-seen-{who}-{by}-{back}"] = (self.reread_point(room, steps=((1_000 * ms, hour), (1_000 * ms + back, 0)), worker=worker, pause=(1_000 * ms, by, 1)),
                                                           "DEADLINE_NEAR", "deadline")
                rows[f"cap-seen-waiter-{by}-{back}"] = (self.reread_point(room, steps=((30_000 * ms + back, hour),), pause=(30_000 * ms, by, 1)), "SPEC_READ_TIMEOUT", "cap")
                rows[f"jump-inside-waiter-{by}-{back}"] = (self.reread_point(room, steps=((30_000 * ms + back, hour),), mono_pause=(30_000 * ms, by, 1)), "DEADLINE_NEAR", "deadline")
        self.assertGreaterEqual(len(rows), 80)
        for (name, (_, label, stop)), row in zip(rows.items(), self.reread_labels([r[0] for r in rows.values()])):
            with self.subTest(name):
                self.assertEqual((row["label"], row["stop"]), (label, stop), row)

    def test_r9_a2_no_suspension_in_the_look_holds_the_caller(self) -> None:
        """Adversary A2 on 41fa4fbd: the bound looked for its cause in a loop of up to 1000 attempts, so a 3 ms suspension in each held the caller about 3 s, and then named the wrong
        end. One look now answers: with every Stopwatch read (and, second kind, every wall read) from the cap on suspended, for n, 2n and 4n reads, the caller is back within one
        50 ms slice plus ONE such suspension of the cap, for every gap between the two ends. The cause is the one sample's: the cap's while the end is a whole ms away at its wall
        read. RED on 41fa4fbd: held for a multiple of the suspension, growing with the gap's ambiguity."""
        ms, room = 10_000, 32_050 * 10_000
        cases, points = [], []
        for kind in ("mono_pause", "pause"):
            for gap in (0, 5_000, ms, 2 * ms, 3 * ms, 4 * ms, 10 * ms):   # the wall end this long after the cap
                for by in (1, ms, 3 * ms, 49 * ms):
                    for reads in (500, 1_000, 2_000):
                        start = room - 30_000 * ms - gap
                        cases.append((kind, gap, by, reads, start + 30_000 * ms, "cap" if gap - (by if kind == "mono_pause" else 0) >= ms else "deadline"))
                        points.append(self.reread_point(room, start, **{kind: (start + 30_000 * ms, by, reads)}))
        bad = []
        for (kind, gap, by, reads, first, stop), row in zip(cases, self.reread_labels(points)):
            held = row["endedAt"] - first
            if held > 50 * ms + by or row["stop"] != stop:
                bad.append(f"{kind} gap={gap} suspension={by} reads={reads}: held {held} ticks, stop {row['stop']} (want {stop})")
        self.assertEqual(bad[:6], [], f"{len(bad)} of {len(cases)}")

    def test_r9_a3_a_clock_that_steps_back_after_the_look_starts_no_new_read(self) -> None:
        """Adversary A3 on 41fa4fbd: the waiter saw the end, then worked out the cause from further clock reads, and only then marked the bound over; a clock stepped back in between
        let the worker start one more open, identity query or buffer read. The look's result is now recorded with no clock read after it, so the worker, run at the first clock read
        after the look (or, when there is none, once the answer is back) with the clock back in place, starts nothing. Swept over when the end is seen and where the worker
        stalls (before its open, or inside it: that open is the only I/O). RED on 41fa4fbd at every point."""
        ms, hour = 10_000, 36_000_000_000
        cases, points = [], []
        for at in (50, 100, 1_000, 15_000, 29_900, 29_950):
            for in_open in (False, True):
                cases.append((at, in_open))
                points.append(self.reread_point(120_000 * ms, steps=((at * ms, hour), (at * ms + 1, 0)), race=(at * ms, in_open)))
        for (at, in_open), row in zip(cases, self.reread_labels(points)):
            with self.subTest(seen_at_ms=at, stalled_in_open=in_open):
                self.assertEqual((row["io"], row["raced"], row["stop"], row["label"]), (int(in_open), False, "deadline", "DEADLINE_NEAR"), row)

    GATE_CLOCK_DRIVER = r"""param([string]$Runner, [string]$PointsFile)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $Runner
Import-Module (Join-Path $here 'VenueLegSpecPreflight.psm1') -Force -DisableNameChecking
Import-Module (Join-Path $here 'VenueChain.psm1') -Force -DisableNameChecking
$errs = $null; $toks = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($Runner, [ref]$toks, [ref]$errs)
if (@($errs).Count) { throw "the runner does not parse: $($errs[0].Message)" }
foreach ($f in $ast.FindAll({ $args[0] -is [Management.Automation.Language.FunctionDefinitionAst] }, $true)) {
    if ($f.Name -cin 'Get-GateLogs', 'Get-RateTable') { . ([scriptblock]::Create($f.Extent.Text.Replace('[DateTime]::UtcNow', '[VcClock]::UtcNow'))) }
}
$hit = @($ast.EndBlock.Statements | Where-Object { $_ -is [Management.Automation.Language.IfStatementAst] -and $_.Clauses[0].Item1.Extent.Text -ceq '$PreferQuietWindows -and -not $planDeadlineHit' })
if ($hit.Count -ne 1) { throw "expected one quiet-window block, found $($hit.Count)" }
$block = [scriptblock]::Create($hit[0].Extent.Text.Replace('[DateTime]::UtcNow', '[VcClock]::UtcNow'))
$script:lines = [Collections.Generic.List[string]]::new()
function L([string]$Text) { $script:lines.Add($Text) }
$PreferQuietWindows = $true; $Venue = 'bachelor'
foreach ($p in ([IO.File]::ReadAllText($PointsFile) | ConvertFrom-Json -NoEnumerate)) {
    [VcClock]::Reset([long[]]@(), [long[]]@(), -1, 0, 0)
    $global:vcOpens = 0; $global:vcFail = [int]$p.fail
    $GateLogPath = @($p.logs); $planDeadlineHit = $false; $rateTable = $null; $threw = ''; $script:lines.Clear()
    $deadline = [VcClock]::UtcNow.AddMinutes(10)
    if ($null -ne $p.at) { [VcClock]::Blip([long]$p.at, [long]$p.reads) }
    try { . $block } catch { $threw = 'threw' }
    [pscustomobject]@{ hit = [bool]$planDeadlineHit; table = [bool]($null -ne $rateTable); lines = $script:lines.Count; threw = $threw; opens = $global:vcOpens
        probes = $(if ($null -ne $rateTable) { [int]($rateTable | Measure-Object -Property probes -Sum).Sum } else { 0 }) } | ConvertTo-Json -Compress
}
"""

    def test_r9_a5_a_deadline_seen_while_the_gate_logs_are_read_is_kept(self) -> None:
        """Adversary A5 on 41fa4fbd, swept on the fake clock over the runner's OWN quiet-window block and the module's OWN reader: 1 to 3 logs of 10 s each, the deadline passing at once
        or inside log j, seen by the next 1, 2, 3 or all wall-clock reads before the clock steps back, and three endings of log j (it reads well; it holds a record whose stamp is no date,
        the clock being back before the failure is caught; the read itself fails). Oracle: a deadline that passed by the end of a read is kept ($planDeadlineHit, which ends the run
        with exit 3): no table, no table line, nothing thrown, no further log opened. With no deadline passed, every record is published, and a failure is still thrown.
        RED on 41fa4fbd: a good log followed by another one with the clock back after one read, and every bad record."""
        sec = 10_000_000
        runner = self.fake_clock_runner([])
        vc = runner.parent / "VenueChain.psm1"
        text = vc.read_text(encoding="utf-8")
        a, b = text.index("function ConvertFrom-VenueGateLog {"), text.index("function Get-VenueQuietRateTable {")
        fn = text[a:b]
        for old, new in (("[IO.File]::ReadAllLines($p)", "$([VcClock]::Advance(100000000); $global:vcOpens++; if ($global:vcFail -eq $global:vcOpens) { throw 'fixture: the read failed' }; [IO.File]::ReadAllLines($p))"),
                         ("$utc = [DateTime]::ParseExact(", "if ($m.Groups[2].Value -ceq '20260230T100000') { [VcClock]::EndBlip() }; $utc = [DateTime]::ParseExact(")):
            self.assertEqual(fn.count(old), 1, f"the gate-log reader's anchor changed: {old!r}")
            fn = fn.replace(old, new)
        self.assertIn("[DateTime]::UtcNow", fn)
        vc.write_text(text[:a] + fn.replace("[DateTime]::UtcNow", "[VcClock]::UtcNow") + text[b:], encoding="utf-8")
        good, bad = [], []
        for i in range(3):
            g, x = self.case / f"good-{i}.log", self.case / f"bad-{i}.log"
            g.write_text(f"PROBE venue-quiet-probe-2026122{i}T120000000Z bachelor samples=45/45/45 mean=45.0% state=BUSY x\n", encoding="utf-8")
            x.write_text(f"PROBE venue-quiet-probe-20260230T10000000{i}Z bachelor samples=45/45/45 mean=45.0% state=BUSY x\n", encoding="utf-8")
            good.append(str(g))
            bad.append(str(x))
        cases, points = [], []
        for n in (1, 2, 3):
            for j in range(0, n + 1):   # 0: the deadline passes before the first look
                for ending in (("reads",) if j == 0 else ("reads", "bad-record", "read-fails")):
                    for reads in (None, 1, 2, 3, 1_000):   # None: the deadline never passes
                        if j == 0 and reads is None:
                            continue
                        logs = [bad[k] if ending == "bad-record" and k == j - 1 else good[k] for k in range(n)]
                        points.append({"logs": logs, "fail": j if ending == "read-fails" else 0, "at": None if reads is None else (0 if j == 0 else (j - 1) * 10 * sec + 5 * sec), "reads": reads or 0})
                        cases.append((n, j, ending, reads))
        self.assertGreater(len(cases), 90)
        driver, data = runner.parent / "gate-clock-driver.ps1", runner.parent / "gate-clock-points.json"
        driver.write_text(self.GATE_CLOCK_DRIVER, encoding="utf-8")
        data.write_text(json.dumps(points), encoding="utf-8")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(driver), "-Runner", str(runner), "-PointsFile", str(data)], capture_output=True, text=True, timeout=300)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        rows = [json.loads(x) for x in r.stdout.splitlines()]
        self.assertEqual(len(rows), len(cases), r.stdout + r.stderr)
        wrong = []
        for (n, j, ending, reads), row in zip(cases, rows):
            if reads is not None:
                want = {"hit": True, "table": False, "lines": 0, "threw": "", "opens": j, "probes": 0}
            elif ending == "reads":
                want = {"hit": False, "table": True, "lines": 1, "threw": "", "opens": n, "probes": n}
            else:
                want = {"hit": False, "table": False, "lines": 0, "threw": "threw", "opens": j, "probes": 0}
            if row != want:
                wrong.append(f"logs={n} passes-in={j} ending={ending} seen-by={reads}: {row}")
        self.assertEqual(wrong[:6], [], f"{len(wrong)} of {len(cases)}")

    def test_supp_reread_timeout_is_judged_by_the_readers_stop_cause(self) -> None:
        """Pass-7 A8 class sweep (static): the supplementary re-read takes its TIMEOUT class from the whole-cap bound and the reader's stop cause, with no clock of its own (r8, sol B1).
        Read-PlanSpec and the identity census keep their measured whole wait and the base's 2 s rule (OPEN A1 there)."""
        text = RUNNER.read_text(encoding="utf-8")
        self.assertIn("$fullWait = ($capBound -and $planSw.Elapsed.TotalMilliseconds -ge [Math]::Floor($bound * 1000.0))", text)
        self.assertIn("if ($fullWait -and $roomNow -gt 2.0) { 'TIMEOUT' } else { 'DEADLINE' }", text)
        self.assertIn("if ($gBound -lt 30.0 -or $gSw.Elapsed.TotalMilliseconds -lt [Math]::Floor($gBound * 1000.0) -or ($deadline - [DateTime]::UtcNow).TotalSeconds -le 2.0) "
                      "{ $planDeadlineHit = $true }", text)
        core = text[text.index("function Invoke-SupplementaryCore("):text.index("function Invoke-Supplementary(")]
        self.assertIn("if (-not ($sBound -ge $suppSpecReadCapSec -and $sRead.stop -ceq 'cap')) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR'", core)
        self.assertNotIn("Stopwatch", core, "the re-read's class is the reader's answer, not a time the caller measured")

    # ---------------------------------------------------------------- (a) busy ultra-magnus: skip, Bachelor unaffected
    def test_busy_ultra_magnus_is_a_typed_skip_and_bachelor_is_unaffected(self) -> None:
        fixture = self.write_um_claim()
        rd = self.case / "lane-BUSY"
        r = self.run_chain(rd, self.specs)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "bachelor"), ("sp-b.json", "bachelor")])
        res = chain_result(r.stdout)
        self.assertEqual([l["status"] for l in res["legs"]], ["RAN", "RAN"])
        self.assertEqual((res["ran"], res["exitCode"], res["stopReason"]), (2, 0, None))
        self.assertEqual([(s["status"], s["reason"]) for s in res["supplementary"]], [("SKIPPED", "UM_BUSY")] * 2)
        log = self.chain_log(rd)
        skip = [l for l in log if " SUPPLEMENTARY_SKIPPED " in l]
        self.assertEqual(len(skip), 2, log)
        self.assertRegex(skip[0], r"SUPPLEMENTARY_SKIPPED leg=01-sp-a-spec trigger=after-leg reason=UM_BUSY venue=ultra-magnus role=supplementary detail=holder pid=")
        self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [], "a busy ultra-magnus is not even probed")
        self.assertEqual((self.claims / "ultra-magnus.claim.json").read_text(encoding="utf-8"), fixture, "another chain's live ultra-magnus claim was touched")

    def test_an_ultra_magnus_that_is_not_quiet_is_skipped_and_its_claim_released(self) -> None:
        for mode, reason_part in (("BUSY", "verdict=GATE_BUSY"), ("UNKNOWN", "verdict=VENUE_QUIET_UNKNOWN")):
            with self.subTest(mode=mode):
                self.leg_log.unlink(missing_ok=True)
                rd = self.case / f"lane-NQ-{mode}"
                r = self.run_chain(rd, self.specs[:1], env=self.env(FAKE_UM_QUIET_MODE=mode))
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertEqual([v for _, v, _ in self.starts()], ["bachelor"])
                s = chain_result(r.stdout)["supplementary"]
                self.assertEqual((s[0]["status"], s[0]["reason"]), ("SKIPPED", "UM_NOT_QUIET"))
                self.assertIn(reason_part, s[0]["detail"])
                self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())

    # ---------------------------------------------------------------- Dot 180e287f P2: a UM waiter that queues AFTER the idle check and BEFORE the claim
    IDLE_LINE = "    if (-not $idle.idle) { Write-SuppSkip $Leg $Trigger 'UM_BUSY' \"holder $($idle.holder) liveTickets=$($idle.liveTickets)\" $false; return }\n"

    def hooked_runner(self, hook: str) -> Path:
        """The real runner with `hook` run right after the supplementary idle check: the deterministic interleaving seam (no sleeps, no clock)."""
        return self.mutated_runner(self.IDLE_LINE, self.IDLE_LINE + "    " + hook + "\n", 1)

    def test_a_um_waiter_that_queues_between_the_idle_check_and_the_claim_is_served_first(self) -> None:
        waiter_rd = "C:\\elsewhere\\lane-UM-WAITER"
        hook = f"[void](New-VenueTicket -Venue $suppVenue -RunDir '{waiter_rd}' -Purpose 'um waiter' -StaleAfterSec 3600 -ClaimDir $ClaimDir -OwnerPid {os.getpid()})   # a normal UM waiter takes its ticket now"
        rd = self.case / "lane-RACE"
        r = self.run_chain(rd, self.specs[:1], runner=self.hooked_runner(hook))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        # the supplementary leg does no work: no ultra-magnus probe, no ultra-magnus leg; Bachelor is unaffected
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor"], "the supplementary took the claim ahead of a live UM ticket and ran")
        self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [], "a yielded offer must not even probe ultra-magnus")
        res = chain_result(r.stdout)
        self.assertEqual(([l["status"] for l in res["legs"]], res["exitCode"]), (["RAN"], 0))
        self.assertEqual([(s["status"], s["reason"]) for s in res["supplementary"]], [("SKIPPED", "YIELDED_TO_TICKET")])
        log = self.chain_log(rd)
        self.assertTrue(any("SUPPLEMENTARY_CLAIM_RELEASED" in l and "result=RELEASED" in l for l in log), log)
        # the claim ends FREE and the waiter's ticket, still first in line, is the one granted next
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists(), "the yielded claim was left behind")
        served = pwsh_text(
            f"Import-Module '{MODULE}' -Force -DisableNameChecking; $row = @(Get-VenueTickets -Venue ultra-magnus -ClaimDir '{self.claims}' | Where-Object {{ $_.state -cne 'STALE' }}); "
            f"$t = [pscustomobject]@{{ name = $row[0].name; path = $row[0].path; nonce = [string]$row[0].ticket.nonce }}; "
            f"$q = Request-VenueClaim -Venue ultra-magnus -RunDir '{waiter_rd}' -ClaimDir '{self.claims}' -OwnerPid {os.getpid()} -Ticket $t -TicketStaleAfterSec 3600; "
            f"[void](Release-VenueClaim -Venue ultra-magnus -Nonce $q.claim.nonce -ClaimDir '{self.claims}'); \"$($row.Count) $($q.granted) $($q.state) $($q.position) $($q.claim.runDir)\"")
        self.assertEqual(served, f"1 True TAKEN 1 {waiter_rd}")

    def test_control_no_ticket_between_the_idle_check_and_the_claim_runs_the_supplementary_as_before(self) -> None:
        rd = self.case / "lane-RACE-CTL"
        r = self.run_chain(rd, self.specs[:1], runner=self.hooked_runner("# no waiter queues"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor", "ultra-magnus"])
        self.assertEqual([(s["status"], s["trigger"]) for s in chain_result(r.stdout)["supplementary"]], [("RAN", "after-leg")])
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())

    # ---------------------------------------------------------------- (b) held more than -SupplementaryHeldSec
    def test_a_leg_held_past_the_threshold_is_offered_on_ultra_magnus_before_bachelor_runs_it(self) -> None:
        rd = self.case / "lane-HELD"
        # the first Bachelor probe takes 3 s and is BUSY (a gate that did not clear): the leg has now waited longer than the 2 s threshold
        r = self.run_chain(rd, self.specs[:1], "-SupplementaryHeldSec", "2", env=self.env(FAKE_QUIET_MODES="BUSY,QUIET,QUIET", FAKE_QUIET_SLEEP_PRE="3"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        # ultra-magnus FIRST (the offer while Bachelor is held), Bachelor after; and the after-leg offer does not repeat it
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "ultra-magnus"), ("sp-a.json", "bachelor")])
        res = chain_result(r.stdout)
        self.assertEqual([(s["status"], s["trigger"]) for s in res["supplementary"]], [("RAN", "held")])
        self.assertEqual([l["status"] for l in res["legs"]], ["RAN"])
        log = self.chain_log(rd)
        order = [l.split(" ", 2)[1] for l in log if not l.startswith("CHAIN_RESULT=")]
        self.assertLess(order.index("SUPPLEMENTARY_CLAIM_TAKEN"), order.index("CLAIM_TAKEN"), "the offer came before the Bachelor claim")

    def test_a_leg_that_has_not_waited_long_is_offered_only_after_it_ran(self) -> None:
        rd = self.case / "lane-NOTHELD"
        r = self.run_chain(rd, self.specs[:1], env=self.env(FAKE_QUIET_MODES="BUSY,QUIET,QUIET", FAKE_QUIET_SLEEP_PRE="3"))   # default threshold 1800 s
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "bachelor"), ("sp-a.json", "ultra-magnus")])
        self.assertEqual([s["trigger"] for s in chain_result(r.stdout)["supplementary"]], ["after-leg"])

    def test_held_offer_in_the_claim_line_does_not_lose_the_bachelor_place(self) -> None:
        # another chain holds the BACHELOR claim for ~6 s: our leg waits in the claim line past the 2 s threshold, runs on ultra-magnus meanwhile, then runs on Bachelor
        self.claims.mkdir(parents=True, exist_ok=True)
        bclaim = self.claims / "bachelor.claim.json"
        bclaim.write_text(json.dumps({"schema": "mlv-app/venue-claim/v1", "venue": "bachelor", "ownerPid": os.getpid(), "ownerCreatedUtc": process_start_iso(os.getpid()), "host": "",
                                      "runDir": "C:\\elsewhere\\lane-OTHER", "purpose": "fixture", "claimedUtc": utc_iso(datetime.now(timezone.utc)),
                                      "expiresUtc": utc_iso(datetime.now(timezone.utc) + timedelta(hours=3)), "nonce": "b-fixture"}), encoding="utf-8")
        rd = self.case / "lane-LINE"
        p = subprocess.Popen(self.chain_args(rd, self.specs[:1], "-SupplementaryHeldSec", "2"), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=self.env())
        t0 = time.time()
        while time.time() - t0 < 90 and not any(" SUPPLEMENTARY_RAN " in l for l in (self.chain_log(rd) if (rd / "chain.log").exists() else [])):
            time.sleep(0.25)
        bclaim.unlink()
        out, _ = p.communicate(timeout=180)
        self.assertEqual(p.returncode, 0, out)
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "ultra-magnus"), ("sp-a.json", "bachelor")])
        res = chain_result(out)
        self.assertEqual([l["status"] for l in res["legs"]], ["RAN"])
        self.assertEqual([(s["status"], s["trigger"]) for s in res["supplementary"]], [("RAN", "held")])
        self.assertFalse([l for l in self.chain_log(rd) if "TICKET_STALE_REMOVED" in l], "the supplementary run cost the chain its place in the line")

    # ---------------------------------------------------------------- (b) held inside ONE blocking probe (heavy-slot admission), r3 / sol r2 BLOCKER
    def test_a_probe_that_ends_not_measured_after_a_long_hold_still_gets_the_held_offer_before_the_chain_stops(self) -> None:
        # The Bachelor pre-claim probe blocks past the 2 s threshold (a stand-in for a heavy-slot admission hold that runs to -ProbeAdmissionWaitSec) and then returns
        # VENUE_QUIET_UNKNOWN (um-run's UNRESOLVED at the admission ceiling). The chain never came round its wait loop in between, so the offer must be made when the probe returns,
        # BEFORE the OnUnknown Stop path sets stopReason (a stopped chain skips every offer as CHAIN_STOPPED).
        rd = self.case / "lane-ADMISSION"
        r = self.run_chain(rd, self.specs[:1], "-SupplementaryHeldSec", "2", env=self.env(FAKE_QUIET_MODES="UNKNOWN", FAKE_QUIET_SLEEP_PRE="3"))
        # fail-closed and unchanged: the Bachelor leg is NOT_RUN VENUE_QUIET_UNKNOWN, exit 6, the chain stopped, and Bachelor never ran the leg
        self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual([(l["status"], l["verdict"]) for l in res["legs"]], [("NOT_RUN", "VENUE_QUIET_UNKNOWN")])
        self.assertEqual((res["ran"], res["failed"], res["notRun"], res["exitCode"], res["stopReason"]), (0, 0, 1, 6, "VENUE_QUIET_UNKNOWN"))
        # the offer: the same leg ran on ultra-magnus, as the held offer, and only there
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "ultra-magnus")])
        self.assertEqual([(s["status"], s["trigger"], s["venue"], s["role"]) for s in res["supplementary"]], [("RAN", "held", "ultra-magnus", "supplementary")])
        log = self.chain_log(rd)
        offered = [i for i, l in enumerate(log) if " SUPPLEMENTARY_CLAIM_TAKEN " in l]
        stopped = [i for i, l in enumerate(log) if " NOT_RUN VENUE_QUIET_UNKNOWN " in l]
        self.assertTrue(offered and stopped, log)
        self.assertLess(offered[0], stopped[0], "the offer came before the Bachelor leg was stopped")
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())
        self.assertFalse((self.claims / "bachelor.claim.json").exists())

    def test_a_probe_that_ends_not_measured_after_a_short_wait_gets_no_offer(self) -> None:
        # the default 1800 s threshold is not reached by a 3 s probe: the leg is NOT_RUN exactly as before and ultra-magnus is never touched
        rd = self.case / "lane-ADMISSION-SHORT"
        r = self.run_chain(rd, self.specs[:1], env=self.env(FAKE_QUIET_MODES="UNKNOWN", FAKE_QUIET_SLEEP_PRE="3"))
        self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual((res["exitCode"], res["stopReason"], res["supplementary"]), (6, "VENUE_QUIET_UNKNOWN", []))
        self.assertEqual(self.starts(), [])
        self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [])

    def test_the_offer_after_a_not_measured_probe_never_moves_the_bachelor_verdict_when_the_chain_goes_on(self) -> None:
        # -OnUnknown Continue: leg 1's probe is not measured after a long hold (offered on ultra-magnus), leg 2 is measured and runs on Bachelor. Exit 6 stays; legs stays Bachelor-only.
        rd = self.case / "lane-ADMISSION-CONT"
        r = self.run_chain(rd, self.specs, "-SupplementaryHeldSec", "2", "-OnUnknown", "Continue", env=self.env(FAKE_QUIET_MODES="UNKNOWN,QUIET,QUIET,QUIET", FAKE_QUIET_SLEEP_PRE="3"))
        self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual([l["status"] for l in res["legs"]], ["NOT_RUN", "RAN"])
        self.assertEqual((res["ran"], res["notRun"], res["exitCode"], res["stopReason"]), (1, 1, 6, None))
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "ultra-magnus"), ("sp-b.json", "bachelor"), ("sp-b.json", "ultra-magnus")])
        self.assertEqual([(s["name"], s["trigger"], s["status"]) for s in res["supplementary"]], [("01-sp-a-spec", "held", "RAN"), ("02-sp-b-spec", "after-leg", "RAN")])

    # ---------------------------------------------------------------- (b) held inside the UNDER-CLAIM probe (heavy-slot admission after the claim), r4 / sol r3 BLOCKER
    def test_an_under_claim_probe_that_ends_not_measured_after_a_long_hold_still_gets_the_held_offer(self) -> None:
        # Pre-claim probe QUIET (no hold), the Bachelor claim is granted, then the under-claim probe blocks past the 2 s threshold and returns VENUE_QUIET_UNKNOWN (admission
        # exhausted). The leg never ran, so the after-leg offer cannot happen: the held offer must be made here, after the Bachelor claim is released and before OnUnknown
        # Stop sets stopReason. Both OnUnknown modes. The Bachelor verdict stays fail-closed: NOT_RUN phase=under-claim, exit 6.
        for mode in ("Stop", "Continue"):
            with self.subTest(onUnknown=mode):
                self.leg_log.unlink(missing_ok=True)
                self.quiet_log.unlink(missing_ok=True)
                rd = self.case / f"lane-UNDERCLAIM-{mode}"
                r = self.run_chain(rd, self.specs[:1], "-SupplementaryHeldSec", "2", "-OnUnknown", mode, env=self.env(FAKE_QUIET_MODES="QUIET,UNKNOWN", FAKE_QUIET_SLEEP_UNDER="3"))
                self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
                res = chain_result(r.stdout)
                self.assertEqual([(l["status"], l["verdict"], l["phase"]) for l in res["legs"]], [("NOT_RUN", "VENUE_QUIET_UNKNOWN", "under-claim")])
                self.assertEqual((res["ran"], res["failed"], res["notRun"], res["exitCode"], res["stopReason"]), (0, 0, 1, 6, "VENUE_QUIET_UNKNOWN" if mode == "Stop" else None))
                # one offer, the held one, and only on ultra-magnus: Bachelor never ran the leg
                self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "ultra-magnus")])
                self.assertEqual([(s["status"], s["trigger"], s["venue"], s["role"]) for s in res["supplementary"]], [("RAN", "held", "ultra-magnus", "supplementary")])
                log = self.chain_log(rd)
                tokens = [l.split(" ", 2)[1] for l in log if not l.startswith("CHAIN_RESULT=")]
                self.assertEqual(tokens.count("CLAIM_TAKEN"), 1, log)
                self.assertEqual(tokens.count("CLAIM_RELEASED"), 1, "the Bachelor claim is released exactly once")
                self.assertLess(tokens.index("CLAIM_RELEASED"), tokens.index("SUPPLEMENTARY_CLAIM_TAKEN"), "the Bachelor claim was released before the offer")
                stopped = [i for i, l in enumerate(log) if " NOT_RUN VENUE_QUIET_UNKNOWN " in l and "phase=under-claim" in l]
                offered = [i for i, l in enumerate(log) if " SUPPLEMENTARY_CLAIM_TAKEN " in l]
                self.assertLess(offered[0], stopped[0], "the offer came before the Bachelor leg line")
                self.assertFalse((self.claims / "bachelor.claim.json").exists())
                self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())

    def test_an_under_claim_probe_that_ends_not_measured_after_a_short_hold_gets_no_offer(self) -> None:
        # control: the same shape with the default 1800 s threshold, which a 3 s hold does not reach: NOT_RUN exactly as before, ultra-magnus never touched
        for mode in ("Stop", "Continue"):
            with self.subTest(onUnknown=mode):
                self.leg_log.unlink(missing_ok=True)
                self.quiet_log.unlink(missing_ok=True)
                rd = self.case / f"lane-UNDERCLAIM-SHORT-{mode}"
                r = self.run_chain(rd, self.specs[:1], "-OnUnknown", mode, env=self.env(FAKE_QUIET_MODES="QUIET,UNKNOWN", FAKE_QUIET_SLEEP_UNDER="3"))
                self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
                res = chain_result(r.stdout)
                self.assertEqual([(l["status"], l["phase"]) for l in res["legs"]], [("NOT_RUN", "under-claim")])
                self.assertEqual((res["exitCode"], res["supplementary"]), (6, []))
                self.assertEqual(self.starts(), [])
                self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [])
                self.assertFalse((self.claims / "bachelor.claim.json").exists())

    # ---------------------------------------------------------------- (e) the opt-out
    def test_no_supplementary_switch_runs_nothing_on_ultra_magnus(self) -> None:
        rd = self.case / "lane-OPTOUT"
        r = self.run_chain(rd, self.specs, "-NoSupplementary", "-SupplementaryHeldSec", "0")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor", "bachelor"])
        self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [])
        log = self.chain_log(rd)
        self.assertFalse([l for l in log if "SUPPLEMENTARY_" in l], log)   # every supplementary log token is upper-case with an underscore; CHAIN_START's own fields are lower-case
        self.assertIn("supplementary=False", log[0])
        self.assertEqual(chain_result(r.stdout)["supplementary"], [])
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())

    def test_default_is_on(self) -> None:
        rd = self.case / "lane-DEFAULT"
        r = self.run_chain(rd, self.specs[:1])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("supplementary=True", self.chain_log(rd)[0])
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor", "ultra-magnus"])

    def test_an_ultra_magnus_chain_never_offers_a_supplementary_leg(self) -> None:
        rd = self.case / "lane-UMCHAIN"
        r = self.run_chain(rd, self.specs[:1], venue="ultra-magnus")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([v for _, v, _ in self.starts()], ["ultra-magnus"])
        self.assertIn("supplementary=False", self.chain_log(rd)[0])
        self.assertEqual(chain_result(r.stdout)["supplementary"], [])

    # ---------------------------------------------------------------- (c)/(d) a failing supplementary leg never touches the chain's result
    def test_a_crashing_supplementary_leg_leaves_the_bachelor_verdict_and_exit_code_alone(self) -> None:
        rd = self.case / "lane-CRASH"
        r = self.run_chain(rd, self.specs, env=self.env(FAKE_UM_LEG_MODE="crash"))
        self.assertEqual(r.returncode, 0, "a supplementary crash must not move the chain exit code: " + r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual((res["exitCode"], res["stopReason"], res["ran"], res["failed"], res["notRun"]), (0, None, 2, 0, 0))
        self.assertEqual([(l["status"], l["outcome"]) for l in res["legs"]], [("RAN", "PASS"), ("RAN", "PASS")])
        self.assertEqual([(s["status"], s["outcome"], s["printedOutcome"], s["legExit"]) for s in res["supplementary"]], [("FAILED", "INVALID", "PASS", 5)] * 2)
        log = self.chain_log(rd)
        self.assertEqual(len([l for l in log if " SUPPLEMENTARY_FAILED venue=ultra-magnus role=supplementary" in l]), 2)
        self.assertFalse([l for l in log if " LEG_FAILED " in l], "a supplementary failure must never read as a Bachelor LEG_FAILED")
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor", "ultra-magnus", "bachelor", "ultra-magnus"], "the chain went on to its next Bachelor leg")

    def test_a_supplementary_fail_outcome_never_becomes_a_bachelor_outcome(self) -> None:
        r = self.run_chain(self.case / "lane-UMFAIL", self.specs[:1], env=self.env(FAKE_UM_LEG_MODE="fail"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual([(l["status"], l["outcome"]) for l in res["legs"]], [("RAN", "PASS")])
        self.assertEqual([(s["status"], s["outcome"]) for s in res["supplementary"]], [("RAN", "FAIL")])
        self.assertEqual(res["exitCode"], 0)

    def test_a_bachelor_failure_keeps_its_own_exit_code_whatever_ultra_magnus_does(self) -> None:
        # Bachelor probe UNKNOWN stops the chain with exit 6; no supplementary run follows a leg that never ran, and the exit code is Bachelor's
        rd = self.case / "lane-BU"
        r = self.run_chain(rd, self.specs, env=self.env(FAKE_QUIET_MODES="UNKNOWN", FAKE_UM_QUIET_MODE="QUIET"))
        self.assertEqual(r.returncode, 6, r.stdout + r.stderr)
        self.assertEqual(self.starts(), [])
        self.assertEqual(chain_result(r.stdout)["supplementary"], [])

    # ---------------------------------------------------------------- (f) build not staged on ultra-magnus: typed skip, nothing staged or built
    def test_build_not_staged_on_ultra_magnus_is_a_typed_skip(self) -> None:
        rd = self.case / "lane-NOSTAGE"
        r = self.run_chain(rd, self.specs, share=self.empty_share)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor", "bachelor"])
        log = self.chain_log(rd)
        skip = [l for l in log if " SUPPLEMENTARY_SKIPPED " in l]
        self.assertEqual(len(skip), 2, log)
        self.assertRegex(skip[0], r"SUPPLEMENTARY_SKIPPED leg=01-sp-a-spec trigger=after-leg reason=BUILD_NOT_STAGED venue=ultra-magnus role=supplementary detail=no staged build manifest for aaaaaaaaaaaa at ")
        self.assertEqual([s["reason"] for s in chain_result(r.stdout)["supplementary"]], ["BUILD_NOT_STAGED"] * 2)
        self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [], "nothing is probed or claimed on a venue the build is not staged on")
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())
        self.assertEqual(list((self.empty_share).rglob("*")), [self.empty_share / "cache"], "the chain staged something on the venue share")

    # LEASE-BATCH-PLAN-ARTIFACT-PREFLIGHT-1: a staged manifest whose digests are sound but whose cached exe/dll/zip is absent or differs would fail in the leg job after the claim and the probe
    def _um_share_with_build(self, absent: str = "", differs: str = "") -> Path:
        import hashlib
        share = self.case / "um-share-built"
        (share / "cache").mkdir(parents=True)
        s = SHA[:12]
        names = {"exe": f"MLVApp-playback-attr-3-cuda-{s}.exe", "dll": f"igpu_recon_cuda-playback-attr-3-cuda-{s}.dll", "packageZip": f"MLVApp-playback-attr-3-cuda-{s}-pkg.zip"}
        doc = {"sourceCommit": SHA, "dllPairManifestSha256": "f" * 64, "pendingSymbolPresence": False}
        for label, name in names.items():
            content = f"{label}-bytes".encode("utf-8")
            doc[label] = {"sha256": hashlib.sha256(content).hexdigest()}
            if label != absent:
                (share / "cache" / name).write_bytes(b"other bytes" if label == differs else content)
        (share / "cache" / f"playback-attr-3-cuda-{s}-build.json").write_text(json.dumps(doc), encoding="utf-8")
        return share

    def test_a_staged_build_with_a_missing_or_stale_cached_artifact_is_a_typed_skip_and_a_complete_one_still_runs(self) -> None:
        for label, kwargs, reason in (("missing exe", {"absent": "exe"}, "BUILD_ARTIFACT_MISSING"), ("stale dll", {"differs": "dll"}, "BUILD_ARTIFACT_MISMATCH")):
            with self.subTest(case=label):
                share = self._um_share_with_build(**kwargs)
                rd = self.case / f"lane-ART-{kwargs and list(kwargs)[0]}"
                r = self.run_chain(rd, self.specs, share=share)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertEqual([v for _, v, _ in self.starts()], ["bachelor", "bachelor"])
                self.assertEqual([s["reason"] for s in chain_result(r.stdout)["supplementary"]], [reason] * 2)
                self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [], "nothing is probed or claimed on a venue whose staged build cannot run")
                self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())
                shutil.rmtree(share, ignore_errors=True)
                for p in (self.quiet_log, self.leg_log):
                    p.unlink(missing_ok=True)
        share = self._um_share_with_build()
        r = self.run_chain(self.case / "lane-ART-ok", self.specs, share=share)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("ultra-magnus", [v for _, v, _ in self.starts()], "a complete staged build still runs the supplementary leg")

    def test_a_spec_without_a_supplementary_block_is_skipped_once_and_never_touches_ultra_magnus(self) -> None:
        rd = self.case / "lane-NOCRIT"
        r = self.run_chain(rd, [self.bare], "-SupplementaryHeldSec", "0")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor"])
        skip = [l for l in self.chain_log(rd) if " SUPPLEMENTARY_SKIPPED " in l]
        self.assertEqual(len(skip), 1, "a permanent skip is logged once, not at every checkpoint")
        self.assertIn("reason=NO_SUPPLEMENTARY_CRITERIA", skip[0])
        self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [])

    # ---------------------------------------------------------------- module helpers
    def test_spec_skip_reasons(self) -> None:
        both = self.case / "both.json"
        both.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "x", "backends": ["cuda", "cpu"], "criteria": {"acceptance": {"cuda": [], "cpu": []}, "supplementary": {"cpu": []}}}), encoding="utf-8")
        junk = self.case / "junk.json"
        junk.write_text("{not json", encoding="utf-8")
        def skip(path: Path, backend: str) -> str:
            return pwsh_text(f"Import-Module '{MODULE}' -Force -DisableNameChecking; $r = Get-VenueSupplementarySpecSkip -SpecPath '{path}' -Backend '{backend}'; if ($null -eq $r) {{ 'NONE' }} else {{ $r }}")
        self.assertEqual(skip(both, "cpu"), "NONE")                                  # an EMPTY list is still a block: the leg is informational there
        self.assertEqual(skip(both, "cuda"), "NO_SUPPLEMENTARY_CRITERIA")
        self.assertEqual(skip(both, ""), "NO_SUPPLEMENTARY_CRITERIA")                # '' means the spec's first backend (cuda), as Invoke-VenueLeg does
        self.assertEqual(skip(both, "gpu"), "BACKEND_NOT_IN_SPEC")
        self.assertEqual(skip(junk, "cpu"), "SPEC_UNREADABLE")
        self.assertEqual(skip(self.bare, "cpu"), "NO_SUPPLEMENTARY_CRITERIA")
        real = DV / "legs" / "m16-1243-look.json"
        spec = json.loads(real.read_text(encoding="utf-8"))
        for b in spec["backends"]:
            want = "NONE" if b in spec["criteria"].get("supplementary", {}) else "NO_SUPPLEMENTARY_CRITERIA"
            self.assertEqual(skip(real, b), want, b)

    def test_bounded_process_kills_a_child_past_its_timeout(self) -> None:
        t0 = time.time()
        out = pwsh_text(f"Import-Module '{MODULE}' -Force -DisableNameChecking; $r = Invoke-VenueBoundedProcess -FilePath '{PWSH}' -ArgumentList @('-NoProfile','-Command','Start-Sleep 60') -TimeoutSec 2; \"$($r.timedOut) [$($r.exit)]\"")
        self.assertEqual(out, "True []")
        self.assertLess(time.time() - t0, 45)
        ok = pwsh_text(f"Import-Module '{MODULE}' -Force -DisableNameChecking; $r = Invoke-VenueBoundedProcess -FilePath '{PWSH}' -ArgumentList @('-NoProfile','-Command','Write-Output hi; exit 3') -TimeoutSec 60; \"$($r.timedOut) $($r.exit) $($r.stdout.Trim())\"")
        self.assertEqual(ok, "False 3 hi")

    def test_r11_bounded_process_cleanup_waits_share_one_budget_and_a_failed_tree_kill_is_never_confirmed(self) -> None:
        """EXPORT-VENUE-LEG-1 r11 (adversary r11 A5, A6). A6: after the bound, the kill wait and both stream waits shared 3 x 15 s past a caller's deadline; a grandchild that outlives its parent
        and holds the inherited stdout (Start-Process -NoNewWindow, 40 s) now costs the ONE -CleanupWaitMs budget, not 15 s per wait. A5: a tree kill that threw is never `killConfirmed`
        just because the root exited, and a clean kill is."""
        # (the helper's own elapsed is measured INSIDE pwsh: this test's subprocess also waits for the grandchild that holds its inherited pipe)
        got = pwsh_text(f"Import-Module '{MODULE}' -Force -DisableNameChecking; $sw = [Diagnostics.Stopwatch]::StartNew(); $r = Invoke-VenueBoundedProcess -FilePath '{PWSH}' -ArgumentList @('-NoProfile','-Command',"
                        "'Start-Process -FilePath pwsh -ArgumentList ''-NoProfile'',''-Command'',''Start-Sleep 25'' -NoNewWindow; Write-Output hi') -TimeoutSec 60 -CleanupWaitMs 1000; "
                        "\"$($r.timedOut) $($r.exit) $($r.killConfirmed) $([int]$sw.Elapsed.TotalSeconds)\"")
        parts = got.split()
        self.assertEqual(parts[:3], ["False", "0", "True"], got)
        self.assertLess(int(parts[3]), 10, f"the cleanup waits are one 1 s budget, not 15 s each: {got}")
        # A1-CLOCK-FREE-ANCESTRY-1 r2 residue (A5): the strict ancestry proof leaves an unrelated process that started after the root unproven (correct, fail closed), so on a busy host the
        # clean-kill control read `True False`. Same route as r15's real-tree control: the real root runs, but the process LISTING is injected (the listing before the root, plus what descends
        # from this harness); the module's proof is not widened.
        # CI-FLAKE-REAL-ROOT-REUSED-PARENT-PID-1: a trial whose every survivor ran before the root (it got a number they still name as their parent) is run again: test_real_root_kill_trials
        self.assert_a_clean_kill(first_valid_trial(lambda number: self.clean_kill_trial()).result)
        text = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        body = text[text.index("function Invoke-VenueBoundedProcess"):text.index("function Get-VenueDriverScriptMissing")]
        self.assertIn("try { $p.Kill($true) } catch { $killErrored = $true }", body, "a tree kill that threw is recorded, not swallowed")
        self.assertIn("killConfirmed = $(if ($timedOut) { (-not $killErrored) -and [bool]$p.HasExited -and $treeGone } else { $true })", body)

    def clean_kill_trial(self, older_children: bool = False, late: bool = False) -> KillTrial:
        """One real root (no child) that Invoke-VenueBoundedProcess times out and kills, its tree judged by the listing proof. The two helpers are the module's own, wrapped to keep the wait's
        answer and, with older_children, to give the root's id to four older processes as their parent. A wait that ended on its survivors is handed on as confirmed, so the module's answer
        says whether everything ELSE confirmed the kill (no throw, the root gone, inside the cleanup allowance); killConfirmed here is both answers together."""
        from tools.repo_hygiene.test_dual_venue_export_leg import PROCESS_LISTING_FIXTURE, fixture_kill_trial
        got = json.loads(pwsh_text(
            f"Import-Module '{MODULE}' -Force -DisableNameChecking\n" + PROCESS_LISTING_FIXTURE +
            "$global:treeWait = $null; $global:olderChildren = $" + str(older_children).lower() + "\n"
            "& (Get-Module VenueChain) { $script:realSnap = (Get-Item function:Get-AttrCudaProcessTreeSnapshot).ScriptBlock; $script:realWait = (Get-Item function:Wait-AttrCudaProcessTreeGone).ScriptBlock\n"
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, [double]$BudgetMs, $Clock, [switch]$BaselineOnly)\n"
            "    if ($global:olderChildren -and -not $BaselineOnly) { Add-FixtureOlderChildren $RootProcessId $Baseline }; & $script:realSnap @PSBoundParameters }\n"
            "  function script:Wait-AttrCudaProcessTreeGone { param($Snapshot, $WaitMs, $Clock) $global:fixtureInWait = $true; $global:treeWait =& $script:realWait @PSBoundParameters; " + ("Start-Sleep -Milliseconds 2500; " if late else "") + "if ($global:treeWait.error -ceq 'survivors') { [pscustomobject]@{ confirmed = $true; survivors = @(); error = $null } } else { $global:treeWait } } }\n"
            # r2: 6 s granted, so the listing before the root and the record before the bound exist (under 5 s no census runs)
            f"$r = Invoke-VenueBoundedProcess -FilePath '{PWSH}' -ArgumentList @('-NoProfile','-Command','Start-Sleep 60') -TimeoutSec 6 -CleanupWaitMs 5000\n"
            "$named = @(Get-FixtureKillTrialRows $global:treeWait.survivors)\n"
            "[ordered]@{ timedOut = $r.timedOut; killConfirmed = ([bool]$r.killConfirmed -and [bool]$global:treeWait.confirmed); allElseConfirmed = $r.killConfirmed; scans = $global:fixtureScans; treeError = $global:treeWait.error; named = $named } | ConvertTo-Json -Compress -Depth 4"))
        return fixture_kill_trial(got, [name for name, bad in (("the root was not timed out", got["timedOut"] is not True),
                                                               ("the kill was unconfirmed for another reason too", got["allElseConfirmed"] is not True)) if bad])

    def assert_a_clean_kill(self, got: dict) -> None:
        self.assertEqual((got["timedOut"], got["killConfirmed"]), (True, True), got)
        self.assertGreaterEqual(got["scans"], 3, f"the injected listing served the baseline, the snapshot and the wait: {got}")

    def test_a_kill_unconfirmed_for_another_reason_than_its_older_survivors_is_no_void_trial(self) -> None:
        """Adversary f503565e-A1, A2: Invoke-VenueBoundedProcess also refuses a kill that threw, a root that did not exit and a wait that returned past the one cleanup allowance. Here the wait
        names only older processes and returns late (the module's own check at its end refuses it)."""
        trial = self.clean_kill_trial(older_children=True, late=True)
        self.assertEqual((trial.result["treeError"], trial.result["killConfirmed"]), ("survivors", False), trial)
        self.assertTrue(names_the_older_children(trial), trial)
        self.assertFalse(trial.is_void, trial)

    def test_a_clean_kill_whose_only_survivors_are_older_than_the_root_is_run_again_with_a_new_root(self) -> None:
        """CI-FLAKE-REAL-ROOT-REUSED-PARENT-PID-1: the state that fails the clean-kill control above on 92a5065d. The helper still counts the four rows (its fail-closed rule is unchanged)."""
        first = self.clean_kill_trial(older_children=True)
        self.assertEqual((first.result["timedOut"], first.result["killConfirmed"]), (True, False), first)
        self.assertTrue(names_the_older_children(first), first)
        self.assertTrue(first.is_void, first)
        ran: list[int] = []
        self.assert_a_clean_kill(first_valid_trial(lambda number: ran.append(number) or (first if number == 1 else self.clean_kill_trial())).result)
        self.assertGreaterEqual(len(ran), 2)

    def test_staged_manifest_states(self) -> None:
        q = f"Import-Module '{MODULE}' -Force -DisableNameChecking; $r = Get-VenueStagedBuildManifest -AgentShare '{{}}' -SourceCommit '{SHA}' -TimeoutSec 20; \"$($r.state) $($r.sha256)\""
        self.assertEqual(pwsh_text(q.format(self.um_share)), f"STAGED {self.staged_sha}")
        self.assertEqual(pwsh_text(q.format(self.empty_share)), "NOT_STAGED")   # pwsh_text strips the trailing space of an empty sha

    def test_idle_check_reads_the_claim_and_the_line_only(self) -> None:
        q = f"Import-Module '{MODULE}' -Force -DisableNameChecking; $r = Get-VenueSupplementaryIdle -Venue ultra-magnus -ClaimDir '{self.claims}'; \"$($r.idle) $($r.claimState) $($r.liveTickets)\""
        self.assertEqual(pwsh_text(q), "True FREE 0")
        self.write_um_claim()
        self.assertEqual(pwsh_text(q), "False LIVE 0")
        own = q.replace("-ClaimDir", "-OwnNonce um-fixture-nonce -ClaimDir")   # the revalidation under our own claim: our claim is not "held", only a live ticket is
        self.assertEqual(pwsh_text(own), "True LIVE 0")
        self.assertEqual(pwsh_text(q.replace("-ClaimDir", "-OwnNonce someone-else -ClaimDir")), "False LIVE 0")

    # ---------------------------------------------------------------- VENUE-UM-SUPP-REMOTE-IDENTITY-AND-CACHE-BOUND-1 (a): a killed client's remote job outlives it
    JOB_ID = "dve-sp-a-ultra-magnus-cpu-20261021000000"

    def hang_env(self, **extra: str) -> dict:
        return self.env(FAKE_UM_HANG_LEAF="sp-a.json", FAKE_UM_SHARE=str(self.um_share), **extra)

    def test_a_timed_out_client_leaves_the_venue_busy_with_its_job_id_until_the_result_lands(self) -> None:
        rd = self.case / "lane-RJBUSY"
        # -SupplementaryHeldSec 0: each leg is offered on ultra-magnus BEFORE Bachelor runs it too, so two legs give three offers: sp-a (held: its client hangs and is killed),
        # sp-b (held: its remote job unproven -> busy), sp-b again after its Bachelor leg, which is what lands sp-a's remote job result in the share (-> reconciled, runs).
        r = self.run_chain(rd, self.specs, "-SupplementaryHeldSec", "0", "-TestSupplementaryCapSec", "3", env=self.hang_env(FAKE_UM_JOB_ID=self.JOB_ID, FAKE_JOB_DONE_ON_LEG="sp-b.json"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)   # a supplementary never moves the chain exit code
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "ultra-magnus"), ("sp-a.json", "bachelor"), ("sp-b.json", "bachelor"), ("sp-b.json", "ultra-magnus")])
        res = chain_result(r.stdout)
        self.assertEqual((res["ran"], res["exitCode"]), (2, 0))
        sup = res["supplementary"]
        self.assertEqual([s["status"] for s in sup], ["TIMEOUT", "SKIPPED", "RAN"])
        # the killed client's remote job: identity kept, venue not idle -- the released claim proved nothing
        self.assertEqual((sup[0]["trigger"], sup[0]["remoteJobIds"], sup[0]["remoteJobState"], sup[0]["venueIdle"]), ("held", [self.JOB_ID], "NOT_FINISHED", False))
        self.assertEqual((sup[1]["trigger"], sup[1]["reason"]), ("held", "UM_REMOTE_JOB_UNRESOLVED"))
        self.assertIn(f"jobId={self.JOB_ID} state=NOT_FINISHED", sup[1]["detail"])
        self.assertEqual((sup[2]["trigger"], sup[2]["name"]), ("after-leg", "02-sp-b-spec"))
        log = "\n".join(self.chain_log(rd))
        self.assertRegex(log, r"SUPPLEMENTARY_REMOTE_JOB leg=01-sp-a-spec jobId=" + self.JOB_ID + r" state=NOT_FINISHED venueIdle=False")
        self.assertIn(f"SUPPLEMENTARY_REMOTE_JOB_RECONCILED leg=02-sp-b-spec jobId={self.JOB_ID} state=FINISHED", log)
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists(), "the claim itself is still released")

    # V-01 (sol r1): the guard is armed at the timeout, before any fallible step. Writing the client's output file is one: a directory squatting on its path makes WriteAllText throw
    # AFTER the client timed out and BEFORE the identity was kept.
    def run_timeout_with_unwritable_output(self, name: str, **env_extra: str) -> tuple:
        rd = self.case / name
        (rd / "leg-01-sp-a-spec-ultra-magnus-supplementary.out.txt").mkdir(parents=True)
        r = self.run_chain(rd, self.specs, "-SupplementaryHeldSec", "0", "-TestSupplementaryCapSec", "3", env=self.hang_env(**env_extra))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return rd, chain_result(r.stdout)["supplementary"], "\n".join(self.chain_log(rd))

    def test_v01_timeout_then_unwritable_output_keeps_the_job_identity_and_refuses_the_next_leg_until_finished(self) -> None:
        rd, sup, log = self.run_timeout_with_unwritable_output("lane-V01", FAKE_UM_JOB_ID=self.JOB_ID, FAKE_JOB_DONE_ON_LEG="sp-b.json")
        # R9-R2 A1: the transcript copy is best-effort now, so a copy that cannot be written no longer ends the row SKIPPED/SUPPLEMENTARY_ERROR: the timeout is recorded as what it was
        # (TIMEOUT, with the identity kept and reconciled) and the typed refusal read from the child's stdout is never pre-empted by the failed write
        self.assertEqual((sup[0]["status"], sup[0]["remoteJobIds"], sup[0]["remoteJobState"], sup[0]["venueIdle"]), ("TIMEOUT", [self.JOB_ID], "NOT_FINISHED", False), "the output write failed after the timeout")
        # the unresolved identity is retained: the next leg is refused (not run) and names the killed client's job
        self.assertEqual((sup[1]["status"], sup[1]["reason"]), ("SKIPPED", "UM_REMOTE_JOB_UNRESOLVED"))
        self.assertIn(f"jobId={self.JOB_ID} state=NOT_FINISHED", sup[1]["detail"])
        # ... and it runs only once the result has landed
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "ultra-magnus"), ("sp-a.json", "bachelor"), ("sp-b.json", "bachelor"), ("sp-b.json", "ultra-magnus")])
        self.assertEqual((sup[2]["status"], sup[2]["name"]), ("RAN", "02-sp-b-spec"))
        self.assertIn(f"SUPPLEMENTARY_REMOTE_JOB_RECONCILED leg=02-sp-b-spec jobId={self.JOB_ID} state=FINISHED", log)
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists(), "the claim itself is still released")

    def test_v01_timeout_then_unwritable_output_with_no_identity_stays_busy(self) -> None:
        rd, sup, log = self.run_timeout_with_unwritable_output("lane-V01NOID")   # the client printed no DVE_JOB_ID before it hung: nothing to look up
        self.assertEqual(sup[0]["status"], "TIMEOUT")   # R9-R2 A1: the failed transcript copy does not turn the timeout into SUPPLEMENTARY_ERROR
        self.assertEqual((sup[0]["remoteJobIds"], sup[0]["venueIdle"]), ([], False), "no identity printed: the venue is not read as idle")
        self.assertTrue(all(s["status"] == "SKIPPED" for s in sup[1:]), [s["status"] for s in sup])
        self.assertTrue(all(s["reason"] == "UM_REMOTE_JOB_UNRESOLVED" for s in sup[1:]) and len(sup) >= 2, [s.get("reason") for s in sup])
        self.assertNotIn("ultra-magnus", [v for l, v, _ in self.starts() if l == "sp-b.json"], "a missing identity must remain busy: no later leg runs on ultra-magnus")
        self.assertNotIn("SUPPLEMENTARY_REMOTE_JOB_RECONCILED", log)

    # ---------------------------------------------------------------- VENUE-LEG-PRINT-DVE-JOB-ID-1: the REAL leg prints the id it submits under, so the reconcile above has something to read
    LEG = DV / "Invoke-VenueLeg.ps1"

    def test_the_leg_prints_dve_job_id_before_each_submit_with_the_id_it_submits_under(self) -> None:
        text = self.LEG.read_text(encoding="utf-8")
        code = [l.strip() for l in text.splitlines() if l.strip() and not l.strip().startswith("#")]
        calls = [k for k, l in enumerate(code) if re.match(r"\$\w+ = Submit-VenueJob\b", l)]
        self.assertEqual(len(calls), 2, "the health probe and the leg: a third submit must print its id too, and extend this row")
        for k in calls:
            submitted = re.search(r"-JobId\s+(\"[^\"]*\"|\$\w+)", code[k])
            printed = re.match(r"Write-Output\s+\"DVE_JOB_ID=(.*?)\"\s*(?:#.*)?$", code[k - 1])
            self.assertIsNotNone(submitted, code[k])
            self.assertIsNotNone(printed, f"the statement before the submit must print the job id on stdout: {code[k]}")
            self.assertEqual(printed.group(1), submitted.group(1).strip('"'), "the printed id is the submitted one")
        self.assertEqual(len([l for l in code if "DVE_JOB_ID=" in l]), 2, "one print per submit")
        # um-run's own output stays suppressed: only the id line is added. Since LEASE-NOT-AFTER-SUBMITTER-DEADLINE-TIMING-1 the information stream is
        # collected (6>&1 into the submit's records, to measure the drop) instead of discarded (6>$null); either way it is never written out.
        fn = text[text.index("function Submit-VenueJob("):text.index("function Write-NotAfterVerdict(")]
        self.assertIn("6>&1 |", fn)
        # (r2: only um-run's 'submitted' and 'job not-after:' records are kept, every output object still is)
        self.assertIn("$records.Add($_)", fn)
        self.assertNotRegex(fn, r"Write-(Host|Output|Information)\b", "the collected records are never written out")

    def test_a_real_leg_killed_at_the_chain_timeout_leaves_its_printed_id_to_reconcile_not_unknown(self) -> None:
        # The real Invoke-VenueLeg.ps1 (offline test mode, stub generator, a stub um-run that submits and then never returns) is the ultra-magnus leg; the fake leg stays Bachelor's.
        # The chain's bounded child kills it at the cap; the id it printed before the submit must be what the chain reconciles (NOT_FINISHED: no result landed), never UNKNOWN.
        from tools.repo_hygiene import test_dual_venue_evidence as dve
        h = dve.RunnerHarness()
        h.addCleanup = self.addCleanup
        h.make_harness()
        spec = h.write_spec(leg_id="sp-real")
        body = json.loads(spec.read_text(encoding="utf-8"))
        body["backends"] = ["cpu"]
        body["criteria"] = {"acceptance": {"cpu": []}, "supplementary": {"cpu": []}}
        spec.write_text(json.dumps(body), encoding="utf-8")
        stub_cfg = h.tmp / "stub.json"
        stub_cfg.write_text(json.dumps({"genLog": str(h.tmp / "gen.log"), "genRefusal": None, "clipContentSha256": dve.CLIP_CONTENT_SHA}), encoding="utf-8")
        um_log = h.tmp / "um-submits.log"
        um_stub = h.tmp / "um-run-hangs.ps1"
        um_stub.write_text("param([string]$ScriptPath,[string]$JobId,[string]$AgentShare,[int]$TimeoutSec,[int]$MaxQueueWaitSec,[int]$MaxClaimedWaitSec)\n"
                           "Add-Content -LiteralPath $env:FAKE_UM_STUB_LOG -Value $JobId\nStart-Sleep -Seconds 120\n", encoding="utf-8")
        wrapper = h.tmp / "leg-wrapper.ps1"
        wrapper.write_text(
            "param([string]$Venue, [string]$LegSpec, [string]$SourceCommit, [string]$BuildManifestSha256, [string]$Backend = '', [string]$SheetCopyDir = '')\n"
            f"if ($Venue -ne 'ultra-magnus') {{ & '{self.fake_leg}' -Venue $Venue -LegSpec $LegSpec -SourceCommit $SourceCommit -BuildManifestSha256 $BuildManifestSha256; exit 0 }}\n"
            "$be = @(); if ($Backend) { $be = @('-Backend', $Backend) }   # the chain passes -Backend only when the spec lists more than one\n"
            f"& '{self.LEG}' -Venue $Venue -LegSpec $LegSpec -SourceCommit '{h.sha}' -BuildManifestSha256 $BuildManifestSha256 @be -VenueTablePath '{h.table}' "
            f"-ReceiptRoot '{h.receipts}' -OfflineTestMode -UmRunScript '{um_stub}' -GeneratorScript '{h.gen}' -WorkDir '{h.tmp / 'work'}' -ConsentPath '{h.consent}' "
            f"-RepoRoot '{ROOT}' -Actor unit-test\nexit 0\n", encoding="utf-8")
        rd = self.case / "lane-REALLEG"
        args = self.chain_args(rd, [spec], "-SupplementaryHeldSec", "0", "-TestSupplementaryCapSec", "10")
        args[args.index("-LegScript") + 1] = str(wrapper)
        r = subprocess.run(args, capture_output=True, text=True, timeout=300, env=self.env(DVE_STUB=str(stub_cfg), FAKE_UM_STUB_LOG=str(um_log), FAKE_UM_SHARE=str(self.um_share)))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        sup = chain_result(r.stdout)["supplementary"]
        leg_out = next(rd.glob("leg-*-ultra-magnus-supplementary.out.txt"), None)
        self.assertEqual(sup[0]["status"], "TIMEOUT", f"{[s.get('status') for s in sup]}: {leg_out.read_text(encoding='utf-8') if leg_out else 'no leg output'}")
        submitted = [l.strip() for l in um_log.read_text(encoding="utf-8").splitlines() if l.strip()]
        self.assertEqual(len(submitted), 1, f"the health probe is the one submit the stub never answers: {submitted}")
        self.assertRegex(submitted[0], r"^dve-sp-real-ultra-magnus-cpu-\d{14}-health$")
        self.assertEqual((sup[0]["remoteJobIds"], sup[0]["remoteJobState"], sup[0]["venueIdle"]), ([submitted[0]], "NOT_FINISHED", False))

    # ---------------------------------------------------------------- the pieces, and (b): the cache read keeps its -TimeoutSec bound
    def test_remote_job_ids_and_states_are_read_by_name_and_a_stalled_cache_read_keeps_its_bound(self) -> None:
        # One process (the wall-time budget). Part 1: ids come only from printed well-formed lines; a state is FINISHED only when every named result landed. Part 2: a read
        # that never answers ([Threading.Thread]::Sleep cannot be interrupted by a pipeline stop, like a UNC read blocked in the kernel) returns UNREACHABLE at TimeoutSec: an
        # asynchronous stop followed by a synchronous Dispose() would wait the whole 20 s, and the host would wait for the abandoned thread at exit unless
        # Complete-VenueProcess leaves first. The bound is TimeoutSec (2) plus a small fixed margin.
        share = self.um_share
        script = self.case / "pieces.ps1"
        script.write_text(
            f"Import-Module '{MODULE}' -Force -DisableNameChecking\n"
            "function ids([string]$t) { $v = @(Get-VenueRemoteJobIds -Text $t); \"n=$($v.Count)[$($v -join '|')]\" }\n"
            "ids \"DVE_LEGSET=x`nDVE_JOB_ID=dve-1`nDVE_JOB_ID=dve-2`r`nDVE_JOB_ID=dve-1`n\"; ids ''; ids \"DVE_OUTCOME=PASS`n\"\n"
            "ids \"DVE_JOB_ID=..\\..\\x`n\"; ids \"DVE_JOB_ID=a b`n\"; ids \"DVE_JOB_ID=a/b`n\"; ids \"DVE_JOB_ID=-rf`nDVE_JOB_ID=`n\"\n"
            f"function st($j) {{ (Get-VenueRemoteJobState -AgentShare '{share}' -JobId $j -TimeoutSec 20).state }}\n"
            "st @(); st @('dve-1'); st @('dve-1', '')\n"
            f"New-Item -ItemType Directory -Force -Path '{share}\\inbox','{share}\\outbox' | Out-Null; Set-Content -LiteralPath '{share}\\inbox\\dve-1.job.ps1' -Value x; st @('dve-1')\n"
            f"Set-Content -LiteralPath '{share}\\outbox\\dve-1.result.json' -Value '{{}}'; st @('dve-1'); st @('dve-1', 'dve-2')\n"
            f"Set-Content -LiteralPath '{share}\\outbox\\dve-2.result.json' -Value '{{}}'; st @('dve-1', 'dve-2')\n"
            "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -TimeoutSec 5 -CallCapSec 2 -ProbeScript {{ param($p) [Threading.Thread]::Sleep(20000); 'late' }}\n"
            "$capped = \"$($r.state) [$($r.sha256)] $($r.error) inside=$([int][Math]::Floor($sw.Elapsed.TotalSeconds))\"\n"
            "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -TimeoutSec 2 -ProbeScript {{ param($p) [Threading.Thread]::Sleep(20000); 'late' }}\n"
            "$capped\n"
            "\"$($r.state) [$($r.sha256)] $($r.error) inside=$([int][Math]::Floor($sw.Elapsed.TotalSeconds))\"\n"
            "Complete-VenueProcess -ExitCode 7\nexit 7\n", encoding="utf-8")
        # monotonic clocks on both sides (adversary A1 on 128b768e): a clock that steps back during a 13 s stall would shrink `inside` and `elapsed` together
        t0 = time.monotonic()
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script)], capture_output=True, text=True, timeout=90)
        elapsed = time.monotonic() - t0
        lines = r.stdout.splitlines()
        # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r13 (adversary A1 on 5fe750fa, Grok G20): the read is given what is left of the 2 s bound on the call's clock, and
        # the message reports that wait (and, when the call's end visibly cut it, says so)
        # r14 (Grok G21 on #814): EXACT form, the clause required. The read is handed the caller's real bound (-TimeoutSec 2) and -EndSec clamps it, so the clause
        # names the 2 s the caller set, never a remainder ("cut the 1.98 s bound short"); the wait itself is what was left of it on the call clock, under 2.
        # r16 (Grok G22 on #814): the clause means "a cap cut the bound short", so it is printed only when the clamp came from something other than the bound itself.
        # -TimeoutSec 5 -CallCapSec 2: the cap set the read's end, so the clause names the 5 s bound it cut (EXACT form). Plain -TimeoutSec 2: the end is the bound's
        # own end, so a timeout is a plain timeout and carries NO clause (r14's pin required the clause here, on every timeout).
        self.assertIsNone(stalled_read_line_problem(lines[-2] if len(lines) > 1 else "", capped=True), r.stdout + r.stderr)
        self.assertIsNone(stalled_read_line_problem(lines[-1] if lines else "", capped=False), r.stdout + r.stderr)
        self.assertLess(elapsed, 16, f"a stalled read broke its bound: the whole process took {elapsed:.1f}s with two 20 s stuck reads, each bounded at 2 s")
        self.assertEqual(r.returncode, 7)
        self.assertEqual(lines[:-2], [
            "n=2[dve-1|dve-2]",  # every printed id, in order, distinct (the client may have submitted a health probe job before the leg job)
            "n=0[]", "n=0[]",    # nothing printed = no id
            "n=1[]", "n=1[]", "n=1[]", "n=1[]",   # an id that is not a plain file name (it becomes a file name on the venue share) stays as ONE empty entry: named, never looked up
            "UNKNOWN", "NOT_FINISHED", "UNKNOWN",   # no id; an id whose result is absent; an unusable id
            "NOT_FINISHED",                          # the job file is still in the inbox: queued or running
            "FINISHED",                              # its result landed
            "NOT_FINISHED",                          # one of two results landed
            "FINISHED",                              # both
        ], r.stdout + r.stderr)

    # CI-FLAKE-VENUE-CHAIN-STALLED-CACHE-BOUND-1: forced-timing rows for the line check above. The module hands the read what is left of the 2 s bound on the call's clock
    # (VenueChain.psm1 Invoke-VenueBoundedRead: waitSec = EndSec - Clock.Elapsed), so a wait of 1.0-2.0 s is legal, and the whole call floors to inside=1 whenever it
    # returns under 2.000 s (r9, `no answer in 2 s inside=1`: a wait of 1.995 s prints as 2 and the wall clock was a hair under 2.0). The old check pinned inside to 2 or 3,
    # so it refused a wait it accepted in the other field. These rows feed the exact lines, with no timing involved.
    @staticmethod
    def _legacy_stalled_read_line_ok(line: str, capped: bool) -> bool:
        """The check as it stood before this card (frozen, so the rows can show it refusing the failing shape)."""
        pat = (r"UNREACHABLE \[\] no answer in ([0-9]+(?:\.[0-9]{1,2})?) s \(the call's end cut the 5 s bound short\) inside=[23]" if capped
               else r"UNREACHABLE \[\] no answer in ([0-9]+(?:\.[0-9]{1,2})?) s inside=[23]")
        m = re.fullmatch(pat, line)
        return m is not None and 1.0 <= float(m.group(1)) and (float(m.group(1)) < 2.0 if capped else float(m.group(1)) <= 2.0)

    def test_the_stalled_read_line_check_accepts_a_wait_under_two_seconds_that_floors_to_inside_1(self) -> None:
        shapes = [
            ("UNREACHABLE [] no answer in 1.6 s (the call's end cut the 5 s bound short) inside=1", True),
            ("UNREACHABLE [] no answer in 1.6 s inside=1", False),
            ("UNREACHABLE [] no answer in 2 s inside=1", False),   # the r9 line, verbatim
            ("UNREACHABLE [] no answer in 1.99 s (the call's end cut the 5 s bound short) inside=1", True),
            ("UNREACHABLE [] no answer in 1 s inside=1", False),
        ]
        for line, capped in shapes:
            with self.subTest(line=line):
                self.assertFalse(self._legacy_stalled_read_line_ok(line, capped), "the old check refused this shape (the defect)")
                self.assertIsNone(stalled_read_line_problem(line, capped))

    def test_the_stalled_read_line_check_keeps_accepting_the_usual_shapes(self) -> None:
        for line, capped in [("UNREACHABLE [] no answer in 1.98 s (the call's end cut the 5 s bound short) inside=2", True), ("UNREACHABLE [] no answer in 2 s inside=2", False),
                             ("UNREACHABLE [] no answer in 1.5 s inside=3", False), ("UNREACHABLE [] no answer in 1.5 s (the call's end cut the 5 s bound short) inside=3", True)]:
            with self.subTest(line=line):
                self.assertTrue(self._legacy_stalled_read_line_ok(line, capped))
                self.assertIsNone(stalled_read_line_problem(line, capped))

    def test_the_stalled_read_line_check_still_refuses_a_stall_the_bound_did_not_cut(self) -> None:
        refused = [
            ("UNREACHABLE [] no answer in 2 s inside=20", False),                                                     # a read that waited the full 20 s
            ("UNREACHABLE [] no answer in 1.6 s (the call's end cut the 5 s bound short) inside=20", True),
            ("UNREACHABLE [] no answer in 1.6 s inside=4", False),                                                    # the bound plus more than a second of slack
            ("UNREACHABLE [] no answer in 1.6 s inside=0", False),                                                    # shorter than the wait it reports
            ("UNREACHABLE [] no answer in 20 s inside=20", False),                                                    # the wait itself unbounded
            ("UNREACHABLE [] no answer in 0.5 s inside=1", False),                                                    # waited under the 1 s floor
            ("UNREACHABLE [] no answer in 2 s (the call's end cut the 5 s bound short) inside=2", True),              # a capped wait is under 2.0
            ("UNREACHABLE [] no answer in 1.6 s inside=1", True),                                                     # the capped line must name the cut
            ("UNREACHABLE [] no answer in 1.6 s (the call's end cut the 5 s bound short) inside=1", False),           # the plain line carries no clause
            ("UNREACHABLE [] no answer in 1.6 s inside=", False),
            ("", False),
        ]
        for line, capped in refused:
            with self.subTest(line=line):
                self.assertIsNotNone(stalled_read_line_problem(line, capped))

    # Adversary A4/A5 on 128b768e: the whole-second field is pinned to the shape the fixture's Int32 emitter prints (no padding, bounded digits), and an out-of-shape field is
    # REFUSED with a reason, never a ValueError out of int() (Python caps integer text at 4300 digits).
    def test_the_stalled_read_line_check_refuses_an_out_of_shape_whole_second_field_with_a_reason(self) -> None:
        for line, capped in [("UNREACHABLE [] no answer in 1.6 s inside=02", False),
                             ("UNREACHABLE [] no answer in 1.6 s (the call's end cut the 5 s bound short) inside=02", True),
                             ("UNREACHABLE [] no answer in 1.6 s inside=" + "9" * 4301, False),
                             ("UNREACHABLE [] no answer in 1.6 s (the call's end cut the 5 s bound short) inside=" + "9" * 4301, True)]:
            with self.subTest(line=line[:90]):
                self.assertIsNotNone(stalled_read_line_problem(line, capped))

    # Adversary A1 on 128b768e: both timers of the stalled-read test must be MONOTONIC. `inside` is read from a Stopwatch, and the python wall time from time.monotonic(),
    # because a wall clock (DateTime.UtcNow, time.time()) that steps back during a stall shrinks both numbers, and with `inside=1` now legal a 13 s stall under an 11 s
    # step-back would read inside=1 and elapsed < 16. The row reads the test's own source, since the clock step cannot be forced from outside the process.
    def test_the_stalled_read_test_times_its_stalls_on_a_monotonic_clock(self) -> None:
        import inspect
        src = inspect.getsource(VenueChainSupplementaryTests.test_remote_job_ids_and_states_are_read_by_name_and_a_stalled_cache_read_keeps_its_bound)
        for wall_clock in ("UtcNow", "Get-Date", "time.time()"):
            self.assertNotIn(wall_clock, src, f"{wall_clock} is a wall clock: a step back during the stall hides it")
        self.assertIn("[Diagnostics.Stopwatch]::StartNew()", src)
        self.assertIn("time.monotonic()", src)

    # ---------------------------------------------------------------- mutations: the guards are what the scenarios rely on
    def test_mutation_opt_out_ignored_runs_ultra_magnus_anyway(self) -> None:
        mut = self.mutated_runner("-not $NoSupplementary", "$true", 1)
        self.run_chain(self.case / "lane-MOPT", self.specs[:1], "-NoSupplementary", runner=mut)
        self.assertIn("ultra-magnus", [v for _, v, _ in self.starts()], "the mutant should have run the supplementary leg despite -NoSupplementary")

    def test_mutation_held_check_removed_leaves_only_the_after_leg_offer(self) -> None:
        mut = self.mutated_runner("-ge $SupplementaryHeldSec) { Invoke-Supplementary $leg 'held' }", "-ge 999999) { Invoke-Supplementary $leg 'held' }", 2)
        self.run_chain(self.case / "lane-MHELD", self.specs[:1], "-SupplementaryHeldSec", "2", runner=mut, env=self.env(FAKE_QUIET_MODES="BUSY,QUIET,QUIET", FAKE_QUIET_SLEEP_PRE="3"))
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "bachelor"), ("sp-a.json", "ultra-magnus")], "without the held check the offer can only come after the leg")

    def test_mutation_offer_after_a_not_measured_probe_removed_reproduces_sol_r2(self) -> None:
        mut = self.mutated_runner("\n            if ($suppEnabled -and ([DateTime]::UtcNow - $legWaitStart).TotalSeconds -ge $SupplementaryHeldSec) {\n", "\n            if ($false) {\n", 1)   # the 12-space pre-claim block only (r4 added a 16-space twin under the claim)
        r = self.run_chain(self.case / "lane-MADM", self.specs[:1], "-SupplementaryHeldSec", "2", runner=mut, env=self.env(FAKE_QUIET_MODES="UNKNOWN", FAKE_QUIET_SLEEP_PRE="3"))
        self.assertEqual(r.returncode, 6)
        self.assertEqual(self.starts(), [], "without the offer on a not-measured probe the admission-exhaustion path makes no offer at all (the defect)")

    def test_mutation_offer_after_an_under_claim_not_measured_probe_removed_reproduces_sol_r3(self) -> None:
        mut = self.mutated_runner("\n                if ($suppEnabled -and ([DateTime]::UtcNow - $legWaitStart).TotalSeconds -ge $SupplementaryHeldSec) {\n", "\n                if ($false) {\n", 1)
        r = self.run_chain(self.case / "lane-MUNDER", self.specs[:1], "-SupplementaryHeldSec", "2", runner=mut, env=self.env(FAKE_QUIET_MODES="QUIET,UNKNOWN", FAKE_QUIET_SLEEP_UNDER="3"))
        self.assertEqual(r.returncode, 6)
        self.assertEqual(self.starts(), [], "without the offer on an under-claim not-measured probe the leg gets no offer at all (the defect)")

    def test_mutation_supplementary_failure_leaking_into_the_chain_exit_is_caught(self) -> None:
        # a mutant that lets a supplementary crash set the chain exit code to 7 reproduces the defect test_a_crashing_supplementary_leg_... guards against
        mut = self.mutated_runner("$sStatus = $(if ($sr.timedOut) { 'TIMEOUT' } elseif ($sr.exit -ne 0) { 'FAILED' } else { 'RAN' })",
                                  "$sStatus = $(if ($sr.timedOut) { 'TIMEOUT' } elseif ($sr.exit -ne 0) { 'FAILED' } else { 'RAN' }); if ($sStatus -ceq 'FAILED') { $script:exitCode = 7 }", 1)
        r = self.run_chain(self.case / "lane-MLEAK", self.specs[:1], runner=mut, env=self.env(FAKE_UM_LEG_MODE="crash"))
        self.assertEqual(r.returncode, 7, "the mutant must reproduce the defect the real runner is tested against")

    def test_mutation_supplementary_result_counted_as_a_bachelor_leg_is_caught(self) -> None:
        # a mutant that files the supplementary run in the chain's own result list moves `ran` and `legs`: the idle test pins both
        mut = self.mutated_runner("    $suppResults.Add([pscustomobject]$r)\n", "    $suppResults.Add([pscustomobject]$r); $results.Add([pscustomobject]$r)\n", 1)
        r = self.run_chain(self.case / "lane-MCOUNT", self.specs[:1], runner=mut)
        res = chain_result(r.stdout)
        self.assertNotEqual([l["status"] for l in res["legs"]], ["RAN"], "the mutant must reproduce the defect: a supplementary entry inside legs")

    # ---------------------------------------------------------------- the contract stays in the file
    def test_runner_documents_the_supplementary_contract_and_stays_ascii(self) -> None:
        text = RUNNER.read_text(encoding="utf-8")
        header = "\n".join(l for l in text.splitlines() if l.startswith("#"))
        for token in ("SUPPLEMENTARY LEGS (VENUE-UM-SUPPLEMENTARY-WHEN-BACHELOR-HELD-1", "-NoSupplementary", "SUPPLEMENTARY_SKIPPED leg=<n> trigger=<t> reason=<R>", "BUILD_NOT_STAGED", "never in `legs`",
                      "REMOTE JOB IDENTITY (VENUE-UM-SUPP-REMOTE-IDENTITY-AND-CACHE-BOUND-1)", "UM_REMOTE_JOB_UNRESOLVED", "SUPPLEMENTARY_REMOTE_JOB_RECONCILED", "DVE_JOB_ID=<id>"):
            self.assertIn(token, header)
        self.assertIn("Complete-VenueProcess -ExitCode $exitCode", text)
        self.assertIn("[switch]$NoSupplementary", text)
        self.assertIn("[ValidateRange(0, 86400)][int]$SupplementaryHeldSec = 1800", text)
        self.assertTrue(all(b < 128 for b in MODULE.read_bytes()) and all(b < 128 for b in RUNNER.read_bytes()))
        for needle in ("Get-CimInstance", "Win32_Process", "Get-Process -Name", "Get-WmiObject"):
            self.assertNotIn(needle, text, f"{needle}: the idle check reads the claim and the line, never a process scan")


class PwshGuardCoverageTests(unittest.TestCase):
    """BACHELOR-THERMAL-GATE-WAIT-1 r15 (Dot B1): every pwsh-driven test class in this file carries `@requires_windows_pwsh` exactly once.

    r14 stacked the decorator twice on VenueFixtureModuleCopyTests and left VenueChainRunnerTests bare, so on the hosted ubuntu runner (pwsh present, not Windows) the Windows-only
    scenarios ran: `cmd` and `Get-CimInstance` do not exist there (shard 2/4 of run 41117732120). Deliberately NOT guarded itself: it reads source and runs on every host.
    """

    GUARDED = ("VenueFixtureModuleCopyTests", "VenueChainRunnerTests", "VenueChainSupplementaryTests")

    def classes(self) -> dict:
        tree = ast.parse(Path(__file__).read_text(encoding="utf-8"))
        return {n.name: n for n in tree.body if isinstance(n, ast.ClassDef)}

    def test_r15_b1_every_pwsh_test_class_is_decorated_exactly_once(self) -> None:
        classes = self.classes()
        for name in self.GUARDED:
            self.assertIn(name, classes, f"{name} moved or was renamed: update the guard list")
            count = sum(1 for d in classes[name].decorator_list if isinstance(d, ast.Name) and d.id == "requires_windows_pwsh")
            self.assertEqual(count, 1, f"{name} must carry @requires_windows_pwsh exactly once, found {count}")

    def test_r15_b1_no_other_test_class_is_left_out_of_the_guard_list(self) -> None:
        for name, node in self.classes().items():
            if name != type(self).__name__ and any(isinstance(b, ast.Attribute) and b.attr == "TestCase" for b in node.bases):
                self.assertIn(name, self.GUARDED, f"{name} is a TestCase in a pwsh-only file but is not in the guard list")


if __name__ == "__main__":
    unittest.main()
