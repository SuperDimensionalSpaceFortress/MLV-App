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
import hashlib
import json
import math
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

from tools.repo_hygiene.venue_fixture_modules import copy_with_siblings, cross_tree_modules, sibling_modules

ROOT = Path(__file__).resolve().parents[2]
DV = ROOT / "tools" / "profiling" / "dual-venue"
RUNNER = DV / "Invoke-VenueChain.ps1"
MODULE = DV / "VenueChain.psm1"
PWSH = shutil.which("pwsh")
requires_windows_pwsh = unittest.skipIf(PWSH is None or sys.platform != "win32", "needs pwsh on Windows")

SHA = "a" * 40
MANIFEST = "b" * 64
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
# VENUE-PREFLIGHT-GENERATOR-VALIDATION-PARITY-1 r2: the arguments this script declares no parameter for (-ExpectSpecSha256, the generator digests), as passed
if ($env:FAKE_LEG_ARGS_LOG) { Add-Content -LiteralPath $env:FAKE_LEG_ARGS_LOG -Value ($args -join ' ') }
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


@requires_windows_pwsh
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

    # ---------------------------------------------------------------- helpers
    def env(self, **extra: str) -> dict:
        e = dict(os.environ)
        e.update({"FAKE_QUIET_LOG": str(self.quiet_log), "FAKE_LEG_LOG": str(self.leg_log), "FAKE_CLAIM_PATH": str(self.claim_path), "FAKE_LEG_ROOT": str(self.case)})
        e.update(extra)
        return e

    def chain_args(self, run_dir: Path, specs: list[Path], *extra: str, runner: Path = RUNNER, deadline_sec: int = 120, quiet: Path | None = None) -> list[str]:
        return [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(runner), "-Venue", "bachelor",
                "-LegSpec", ",".join(str(s) for s in specs), "-RunDir", str(run_dir), "-SourceCommit", SHA, "-BuildManifestSha256", MANIFEST,
                "-ClaimDir", str(self.claims), "-QuietScript", str(quiet or self.fake_quiet), "-LegScript", str(self.fake_leg),
                "-CooldownSec", "0", "-ClaimPollSec", "1", "-DeadlineUtc", utc_iso(datetime.now(timezone.utc) + timedelta(seconds=deadline_sec)), *extra]

    def run_chain(self, run_dir: Path, specs: list[Path], *extra: str, env: dict | None = None, runner: Path = RUNNER, deadline_sec: int = 120, quiet: Path | None = None) -> subprocess.CompletedProcess:
        return subprocess.run(self.chain_args(run_dir, specs, *extra, runner=runner, deadline_sec=deadline_sec, quiet=quiet), capture_output=True, text=True, timeout=300, env=env or self.env())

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
        copy_with_siblings(RUNNER, d)   # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the runner's own siblings (VenueLegSpecPreflight.psm1, DualVenueRunner.psm1), then the mutated text over the copy
        (d / RUNNER.name).write_text(text.replace(old, new), encoding="utf-8")
        return d / RUNNER.name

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

    def test_efvls_r3_a1_a_stalled_spec_read_with_room_left_is_typed_spec_read_timeout(self) -> None:
        """EFVLS r3 A1 (the read's own cap): a read that does not answer within its cap while the deadline is still far is the typed SPEC_READ_TIMEOUT (exit 2) before any probe
        or claim. The 120 s cap is cut to 2 s in a copy of the runner so the row does not wait two minutes."""
        mut = self.mutated_runner("$specReadCapSec = 120.0\n", "$specReadCapSec = 2.0\n", count=1)
        rd = self.case / "lane-A1-cap"
        t0 = time.monotonic()
        r = self.run_chain(rd, [self.specs[0]], "-TestSpecReadDelaySec", "60", runner=mut, deadline_sec=300)
        self.assertLess(time.monotonic() - t0, 40.0)
        self.assert_refused_before_any_venue_work(r, rd, "SPEC_READ_TIMEOUT", self.specs[0])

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
        body = (f"$T = Get-VenueLegSpecNativeType; $a = $T::LinkOnTheWay('{j / 'deep' / 'gate.log'}'); "
                f"$b = $T::LinkOnTheWay('{str(j).upper()}\\DEEP\\gate.log'); "
                f"$c = $T::LinkOnTheWay('{real / 'deep' / 'gate.log'}'); "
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
        # r6 (fast-suites on ee00c85c): r4 (e18544ba, adversary pass 6 A2) gave the read's one bound the caller's monotonic end too
        self.assertIn("Bound b = new Bound(timeoutMs, notAfterTicks, monoEndTimestamp);", read)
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
        # r11 (adversary 89165ab9 A2): the cap counts on the monotonic Stopwatch timestamp, from the bound's start, derived from the SAME reading as the monotonic end
        self.assertIn("readonly long startTs = System.Diagnostics.Stopwatch.GetTimestamp();", bound)
        # r8 (adversary b1654656 A4): the cap is judged by BoundLeftMs on the elapsed ms (elapsedMs >= capMs), read in Judge
        self.assertIn("BoundLeftMs(capMs, elapsedNow, notAfter, wallNow, monoEnd, monoNow,", bound)
        self.assertIn("elapsedMs >= capMs", text[text.index("public static int BoundLeftMs("):text.index("sealed class Bound {")])
        read = text[text.index("out byte[] bytes, out string error, out string identity) {"):text.index("static bool Past(")]
        # r6 (adversary 3c75e363 A4): the re-test also answers which end stopped the read
        self.assertRegex(read, r"b\.WaitFor\(t\)[^\n]*\n[^\n]*\n\s*if \(b\.Over\(\)\) \{ byWall = b\.ByWall; return 2; \}")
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
        # r8 (adversary b1654656 A4, 7a343f58 A5, d91632bc A1): the slice's bound is judged (both clocks, one reading each) and latched before every slice, the gate
        # taken for at most one slice (JudgeAndLatch)
        # (r10, adversary 48f3d56a A1: every "already over" read is Latched(), which reads the latch as well as the flags)
        self.assertRegex(wait_for, r"while \(true\) \{\s*if \(Latched\(\)\) \{ return false; \}\s*int left = JudgeAndLatch\(\);\s*"
                                   r"if \(left <= 0 \|\| Latched\(\)\) \{ return false; \}[^\n]*\s*if \(t\.Wait\(Math\.Min\(left, WaitSliceMs\)\)\) \{ return true; \}")
        # (r9, adversary 1da91301 A1: a live judgement counts only when no end was latched meanwhile, the same re-read as Over())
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
        native = re.sub(r"//[^\n]*", "", text[text.index("$venueLegSpecNativeSource = @'"):text.index("'@")])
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
        native = re.sub(r"//[^\n]*", "", text[text.index("$venueLegSpecNativeSource = @'"):text.index("'@")])
        for bare in ("RecurseSubdirectories = true", "FileSystemEnumerable<", "ShouldRecursePredicate"):
            self.assertNotIn(bare, native)
        walk = native[native.index("static IEnumerable<string> FilesUnder("):native.index("public static int CollectWithin(")]
        self.assertIn("RecurseSubdirectories = false", walk)
        self.assertRegex(walk, r"while \(dirs\.Count > 0\) \{[\s\S]*Guarded<FileSystemInfo>\(\(\) => new DirectoryInfo\(dir\)\.EnumerateFileSystemInfos\(\"\*\", one\), cutoff, why, skipGone\)")
        # (r9, 1da91301 A1: the offline open counter TestSpecOpens is the one statement allowed between the open and its check)
        self.assertRegex(native, r"new FileStream\(path, FileMode\.Open, FileAccess\.Read, FileShare\.Read\)\) \{\s*"
                                 r"(?:System\.Threading\.Interlocked\.Increment\(ref TestSpecOpens\);\s*)?b\.Check\([^)]*\);\s*"
                                 r"string key = RuntimeInformation\.IsOSPlatform\(OSPlatform\.Windows\) \? HandleKey\(")
        bound = native[native.index("sealed class Bound {"):native.index("static string HandleKey(")]
        self.assertIn("volatile bool expired;", bound)
        # r6 (fast-suites on ee00c85c): r4 (e18544ba) added the caller's monotonic end to the same sticky check
        # r6 (adversary 3c75e363 A4): expiry goes through Expire(), which also records whether the wall-clock end had passed; still sticky
        # r6 (adversary ea5dccb5 A1): the reading that expired the bound is the one recorded (passed in), never a second wall-clock reading inside Expire
        # r8 (adversary b1654656 A4, 7a343f58 A5): the reading that expires the bound is taken AND latched under the gate, once (Judge: one reading of each clock), and
        # the wall end is recorded only when ITS remainder is spent (BoundLeftMs, swept by test_vpgvp1_r8_b1654656_a4_7a343f58_a5_...); still sticky
        # r8 (d91632bc A1): the gate is taken for at most one wait slice; a judge that cannot take it gives up without it (abandoned, as sticky as expired)
        # r9 (1da91301 A1): a live judgement is answered only when no end was latched meanwhile (the sticky flags read again after it); both ends latch through Latch()
        # r10 (48f3d56a A1): Latched() reads the latch (first) too, and every "already over" read goes through it
        self.assertRegex(bound, r"bool Latched\(\) \{ return expired \|\| abandoned \|\| System\.Threading\.Volatile\.Read\(ref first\) != 0; \}")
        self.assertRegex(bound, r"public bool Over\(\) \{\s*if \(Latched\(\)\) \{ return true; \}\s*if \(JudgeAndLatch\(\) <= 0\) \{ return true; \}\s*return Latched\(\);")
        latch = bound[bound.index("int JudgeAndLatch() {"):bound.index("public bool Over() {")]
        # (f8a4916f A1, A2, same round: the gate is only tried, and a give-up is checked before and after the judgement)
        self.assertRegex(latch, r"if \(System\.Threading\.Monitor\.TryEnter\(gate\)\) \{\s*try \{\s*if \(Latched\(\)\) \{ return 0; \}\s*left = Judge\(out wall\);\s*"
                                r"if \(Latched\(\)\) \{ return 0; \}\s*if \(left <= 0\) \{ Latch\(wall\); expired = true; \}")
        self.assertRegex(latch, r"if \(left <= 0\) \{ Latch\(wall\); PauseAfterGiveUpLatch\(\); abandoned = true; \}")
        self.assertNotIn("expired || abandoned)", bound.replace("return expired || abandoned ||", ""), "a flag-only 'already over' read remains")
        self.assertNotIn("lock (gate)", bound, "an unbounded lock on the gate remains")
        # r12 (adversary 0d93e1bc A1, A5): the bracketed snapshot reads the wall clock twice, both in Judge (before and after its monotonic reading)
        self.assertEqual(bound.count("DateTime.UtcNow.Ticks"), 2, "the bound reads the wall clock in one place (Judge's bracket)")
        judge = bound[bound.index("int Judge(bool entry, out bool wall) {"):bound.index("const int SnapshotAttempts")]
        self.assertEqual(judge.count("DateTime.UtcNow.Ticks"), 2, "a wall reading outside Judge's bracket")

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

    # ---------------------------------------------------------------- VENUE-PREFLIGHT-GENERATOR-VALIDATION-PARITY-1 (PR #1000 pass 7 A2)
    def test_vpgvp1_the_generators_own_validation_is_preflighted(self) -> None:
        """PR #1000 pass 7 A2: the preflight mirrored only the playback generator's [ValidateRange] table, so the generator's OTHER refusals of what the leg forwards (its
        ValidateSet / ValidatePattern binder and its body's combination rules) refused after venue admission: playbackConform 'ON', a forced-look lookFlavor 'bogus', a look
        leg's look.lookFlavor 'bogus', five gpuPreLaunches. The leg's arguments are now dry-bound against the generator's own param block (lifted from its AST) and its body's
        combination rules are judged in its order with its messages: each is refused before any probe, claim or lease, naming the generator's own parameter or token."""
        pace = {"forceLookAssist": True}
        look = {"legType": "look", "look": {"contactSheetFrames": 3, "lookFlavor": "classic"}}
        cases = {
            "conform-ON": ({"generatorArgs": {"playbackConform": "ON"}}, "cpu", "PlaybackConform"),
            "pace-flavor-bogus": ({"generatorArgs": {**pace, "lookFlavor": "bogus"}}, "cpu", "LookFlavor"),
            "look-flavor-bogus": ({**look, "look": {"contactSheetFrames": 3, "lookFlavor": "bogus"}}, "cpu", "LookFlavor"),
            "telemetry-arm": ({"generatorArgs": {"telemetryArm": "MEDIUM"}}, "cpu", "TelemetryArm"),
            "playback-processing": ({"generatorArgs": {"playbackProcessing": "full"}}, "cpu", "PlaybackProcessing"),
            "quality-mode-set": ({"generatorArgs": {"qualityMode": "lq"}}, "cpu", "QualityMode"),
            "scope": ({"generatorArgs": {"scope": "histo"}}, "cpu", "Scope"),
            "scopes-during-playback": ({"generatorArgs": {"scopesDuringPlayback": "always"}}, "cpu", "ScopesDuringPlayback"),
            "gpu-fault-inject": ({"generatorArgs": {"gpuFaultInject": "701@1"}}, "cpu", "GpuFaultInject"),
            "gpu-safe-start": ({"generatorArgs": {"gpuSafeStart": "wipe"}}, "cpu", "GpuSafeStart"),
            "settings-dir": ({"generatorArgs": {"automationSettingsDir": "a/b"}}, "cpu", "AutomationSettingsDir"),
            "pre-launches-five": ({"generatorArgs": {"automationSettingsDir": "s1", "gpuPreLaunches": ["none"] * 5}}, "cpu", "DUAL_VENUE_GPU_PRE_LAUNCH_INVALID"),
            "pre-launches-entry": ({"generatorArgs": {"automationSettingsDir": "s1", "gpuPreLaunches": ["700@0"]}}, "cpu", "DUAL_VENUE_GPU_PRE_LAUNCH_INVALID"),
            "pre-launches-comma": ({"generatorArgs": {"automationSettingsDir": "s1", "gpuPreLaunches": ["none,none,none", "none,none"]}}, "cpu", "DUAL_VENUE_GPU_PRE_LAUNCH_INVALID"),
            "pre-launches-no-dir": ({"generatorArgs": {"gpuPreLaunches": ["700@1"]}}, "cpu", "DUAL_VENUE_GPU_PRE_LAUNCH_NEEDS_SETTINGS_DIR"),
            "pre-launches-look": ({**look, "generatorArgs": {"automationSettingsDir": "s1", "gpuPreLaunches": ["700@1"]}}, "cpu", "DUAL_VENUE_GPU_PRE_LAUNCH_NEEDS_SPEED_LEG"),
            "disable-look-on-pace": ({"generatorArgs": {**pace, "disableLookAssist": True}}, "cpu", "DUAL_VENUE_LOOK_ASSIST_CONFLICT"),
            "disable-look-on-look": ({**look, "generatorArgs": {"disableLookAssist": True}}, "cpu", "DUAL_VENUE_LOOK_ASSIST_CONFLICT"),
            "quality-mode-cuda": ({"generatorArgs": {"qualityMode": "hq"}}, "cuda", "DUAL_VENUE_QUALITY_MODE_CPU_ONLY"),
            "load-threads-no-mask": ({"generatorArgs": {"partitionLoadThreads": 4}}, "cpu", "CORE_PARTITION_LOAD_THREADS"),
        }
        # the controls: the same members with values the generator accepts pass (one-sidedness guard), on the leg's own casts
        accepted = {
            "conform-on": ({"generatorArgs": {"playbackConform": "on"}}, "cpu"),
            "pace-flavor-upper": ({"generatorArgs": {**pace, "lookFlavor": "ALEXA"}}, "cpu"),
            "look-flavor-film": ({**look, "look": {"contactSheetFrames": 3, "lookFlavor": "film"}}, "cpu"),
            "pre-launches-four": ({"generatorArgs": {"automationSettingsDir": "s1", "gpuPreLaunches": ["700@1", "none", "719@2", "999@1"]}}, "cuda"),
            "quality-mode-cpu": ({"generatorArgs": {"qualityMode": "hq", "telemetryArm": "LIGHT", "scope": "waveform", "scopesDuringPlayback": "live"}}, "cpu"),
            "safe-start-fault": ({"generatorArgs": {"gpuSafeStart": "clear", "gpuFaultInject": "702@3", "automationSettingsDir": "run-1.a"}}, "cuda"),
        }
        rows = [(label, extra, backend, token) for label, (extra, backend, token) in cases.items()] + [(label, extra, backend, "") for label, (extra, backend) in accepted.items()]
        calls = []
        for i, (label, extra, backend, _token) in enumerate(rows):
            p = self.case / f"vpgvp1-{i}.json"
            p.write_text(json.dumps({**VALID_SPEC, **extra}), encoding="utf-8")
            calls.append(f"$b = [IO.File]::ReadAllBytes('{p}'); $out.Add((Get-VenueLegSpecRefusal -Bytes $b -Path '{p}' -Backend '{backend}' -PlannedLegType 'playback' | Select-Object code, reason))")
        got = self.preflight("$out = [Collections.Generic.List[object]]::new(); " + "; ".join(calls) + "; ConvertTo-Json -Compress -Depth 3 -InputObject @($out)")
        self.assertEqual(len(got), len(rows))
        for (label, _extra, _backend, token), res in zip(rows, got):
            with self.subTest(label):
                if token:
                    self.assertEqual(res["code"], "LEG_SPEC_INVALID", res)
                    self.assertIn(token, res["reason"])
                else:
                    self.assertEqual(res["code"], "", res)

    def test_vpgvp1_r1_adversary_pass1_a4_a5_a7(self) -> None:
        """r1 adversary pass 1: A4 a play window whose FIXED smoke time alone is over the runner's 3600 s ceiling (playSeconds 3508 on cuda) is refused by the generator's own
        time budget (lifted from AttrCudaArtifacts.psm1) for every clip; A5 the clip id is bound too ("M16-1243\\n" passes admission's $ and fails the generator's \\z, on a
        playback and an export leg); A7 the binder refuses first (playbackConform 'ON' with partitionLoadThreads 4 and no mask names PlaybackConform, as the generator does).
        Controls: playSeconds 3507 on cuda and a clean clip id pass."""
        export = {"legType": "export", "backends": ["cpu"], "export": {"format": "prores", "maxFrames": 24, "receipt": "look-receipts/x.marxml",
                                                                       "receiptSha256": "0" * 64, "dualIsoExpected": False}}
        rows = [
            ("a4-3508-cuda", {"playSeconds": 3508}, "cuda", "playback", "ATTRCUDA_TIMEBUDGET_EXCEEDS_SMOKE_CEILING"),
            ("a5-clip-lf", {"clipId": "M16-1243\n"}, "cpu", "playback", "ClipId"),
            ("a5-clip-lf-export", {**export, "clipId": "M16-1243\n"}, "cpu", "export", "ClipId"),
            ("a7-binder-first", {"generatorArgs": {"playbackConform": "ON", "partitionLoadThreads": 4}}, "cpu", "playback", "PlaybackConform"),
            # r1 adversary pass 2 A2: 3507 s is a fixed 3600 s, which leaves no read time for any non-empty clip; A5: the flavor rule comes before the time budget and
            # the core-partition rule, as in the generator (a soft hyphen binds the culture-aware ValidateSet, then fails the ordinal canonical check)
            ("p2-a2-3507-cuda", {"playSeconds": 3507}, "cuda", "playback", "ATTRCUDA_TIMEBUDGET_EXCEEDS_SMOKE_CEILING"),
            ("p2-a5-flavor-before-partition", {"legType": "look", "look": {"contactSheetFrames": 3, "lookFlavor": "cl­assic"}, "generatorArgs": {"partitionLoadThreads": 4}}, "cuda", "playback", "LOOK_FLAVOR_NOT_CANONICAL"),
            ("p2-a5-flavor-before-budget", {"legType": "look", "playSeconds": 3508, "look": {"contactSheetFrames": 3, "lookFlavor": "cl­assic"}}, "cuda", "playback", "LOOK_FLAVOR_NOT_CANONICAL"),
            ("a4-3506-cuda", {"playSeconds": 3506}, "cuda", "playback", ""),
            ("a5-clip-clean", {"clipId": "M16-1243"}, "cpu", "playback", ""),
            ("a5-clip-clean-export", {**export, "clipId": "M16-1243"}, "cpu", "export", ""),
        ]
        calls = []
        for i, (_label, extra, backend, planned, _token) in enumerate(rows):
            p = self.case / f"vpgvp1-p1-{i}.json"
            p.write_text(json.dumps({**VALID_SPEC, **extra}), encoding="utf-8")
            calls.append(f"$b = [IO.File]::ReadAllBytes('{p}'); $out.Add((Get-VenueLegSpecRefusal -Bytes $b -Path '{p}' -Backend '{backend}' -PlannedLegType '{planned}' | Select-Object code, reason))")
        got = self.preflight("$out = [Collections.Generic.List[object]]::new(); " + "; ".join(calls) + "; ConvertTo-Json -Compress -Depth 3 -InputObject @($out)")
        for (label, _extra, _backend, _planned, token), res in zip(rows, got):
            with self.subTest(label):
                if token:
                    self.assertEqual(res["code"], "LEG_SPEC_INVALID", res)
                    self.assertIn(token, res["reason"])
                    if label == "a7-binder-first":
                        self.assertNotIn("CORE_PARTITION", res["reason"])
                else:
                    self.assertEqual(res["code"], "", res)

    def test_vpgvp1_r2_p2_a3_the_module_reads_nothing_at_import(self) -> None:
        """r1 adversary pass 2 A3 (r1 pass 1 A2 moved the read to import): the generators were read at module IMPORT with an unbounded ReadAllText, before either runner parsed
        -DeadlineUtc, and a chain status or rate-table run waited on them too. No top-level statement of the module (outside every function) reads or parses a file now: the
        read is the first preflight call's, bounded (Get-VenueGeneratorContractSet). Pinned on the module's own AST."""
        mod = DV / "VenueLegSpecPreflight.psm1"
        top = self.preflight(
            f"$a = [Management.Automation.Language.Parser]::ParseFile('{mod}', [ref]$null, [ref]$null); "
            "$hits = $a.FindAll({ param($n) $n -is [Management.Automation.Language.CommandAst] -or $n -is [Management.Automation.Language.InvokeMemberExpressionAst] }, $true) | "
            "Where-Object { $p = $_.Parent; $in = $false; while ($p) { if ($p -is [Management.Automation.Language.FunctionDefinitionAst]) { $in = $true; break }; $p = $p.Parent }; -not $in }; "
            "ConvertTo-Json -Compress -InputObject @($hits | ForEach-Object { if ($_ -is [Management.Automation.Language.CommandAst]) { [string]$_.GetCommandName() } else { [string]$_.Member.Extent.Text } })")
        self.assertIn("Export-ModuleMember", top)   # the census sees the top level (each name is the COMMAND or METHOD called, never an argument)
        for io in ("ReadAllBytes", "ReadAllText", "Read-VenueGeneratorContract", "Read-VenueLegSpecBytesWithin", "Get-VenueGeneratorContractSet", "ConvertTo-VenueGeneratorContract",
                   "ParseFile", "ParseInput", "Get-Content", "OpenRead", "ReadAllLines"):
            with self.subTest(io=io):
                self.assertNotIn(io, top)

    def test_vpgvp1_r2_p2_a3_generator_reads_obey_the_callers_deadline_sweep(self) -> None:
        """r1 adversary pass 2 A3: the generator reads now go through the bounded reader under the caller's -NotAfterUtc (less the 2 s reserve) and -GeneratorReadBoundSec.
        Swept across the deadline (room -60 .. 300 s, no deadline) and the read bound (-1, 0, 30 s), each in a fresh module instance, with no sleep: a deadline that leaves no
        room is GENERATOR_READ_TIMEOUT with deadline=true (the chain's fall-through, never a wait), a bound that leaves none is the same code with deadline=false (the cap's),
        and room under both is a normal verdict. A timed-out read is not kept: the next call with room reads again and judges."""
        spec = self.case / "a3-sweep.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rows = [(room, 30.0, "GENERATOR_READ_TIMEOUT", True) for room in (-60.0, -1.0, 0.0, 1.0, 1.5, 1.9, 2.0)]
        rows += [(None, 0.0, "GENERATOR_READ_TIMEOUT", False), (None, -1.0, "GENERATOR_READ_TIMEOUT", False), (120.0, 0.0, "GENERATOR_READ_TIMEOUT", False)]
        rows += [(300.0, 30.0, "", False), (None, 30.0, "", False)]
        mod = DV / "VenueLegSpecPreflight.psm1"
        calls = []
        for room, cap, _code, _dl in rows:
            na = "$null" if room is None else f"[datetime]::UtcNow.AddSeconds({room})"
            calls.append(f"Import-Module '{mod}' -DisableNameChecking -Force; $out.Add((Get-VenueLegSpecRefusal -Bytes $b -Path 'x' -Backend 'cuda' -PlannedLegType 'playback' "
                         f"-NotAfterUtc ({na}) -GeneratorReadBoundSec {cap} | Select-Object code, deadline))")
        # the retry row: one module instance, a deadline already past, then room
        calls.append(f"Import-Module '{mod}' -DisableNameChecking -Force; $null = Get-VenueLegSpecRefusal -Bytes $b -Path 'x' -Backend 'cuda' -PlannedLegType 'playback' "
                     "-NotAfterUtc ([datetime]::UtcNow.AddSeconds(-5)); $out.Add((Get-VenueLegSpecRefusal -Bytes $b -Path 'x' -Backend 'cuda' -PlannedLegType 'playback' | Select-Object code, deadline))")
        rows.append(("retry", 30.0, "", False))
        got = self.preflight(f"$b = [IO.File]::ReadAllBytes('{spec}'); $out = [Collections.Generic.List[object]]::new(); " + "; ".join(calls) + "; ConvertTo-Json -Compress -InputObject @($out)")
        self.assertEqual(len(got), len(rows))
        for (room, cap, code, dl), res in zip(rows, got):
            with self.subTest(room=room, cap=cap):
                self.assertEqual((res["code"], res["deadline"]), (code, dl), res)

    def test_vpgvp1_r2_p2_a1_the_cpu_pace_ceiling_sweep_against_an_exact_oracle(self) -> None:
        """r1 adversary pass 2 A1: on a cpu leg the generator raises the time budget's play allowance to the cpu pace ceiling (ceil(Get-GuiSmokePlaySafetyMs -Seconds playSeconds
        -CpuPaceInformational / 1000)) when the smoke runner declares -CpuPlayPaceInformational, so playSeconds 117 on cpu (3525 s of play, 3618 s fixed) is refused for every
        clip; the preflight passed it. Swept: cpu playSeconds 20..130 and cuda 3490..3520 against an oracle written from the two functions' formulas (IEEE doubles, as .NET
        evaluates them): refused iff the fixed smoke time 60 + play + 3 + 30 leaves the 1-byte input no read second under 3600 s (play >= 3507), which also covers the time
        budget's [ValidateRange(0, 3600)] PlaySeconds."""
        runner = (DV.parent / "run-release-gui-smoke.ps1").read_text(encoding="utf-8")
        self.assertRegex(runner, r"\[switch\]\$CpuPlayPaceInformational\b")   # the oracle's premise: the tracked runner declares it
        gate = (DV.parent / "gui-smoke-length-gate.ps1").read_text(encoding="utf-8")
        self.assertIn("$script:GuiSmokeCpuInformationalMinPaceFraction = 1.0 / 30.0", gate)
        self.assertIn("$script:GuiSmokePlaySafetyMarginMs = 15000", gate)

        def refused(ps: int, backend: str) -> bool:
            play = max(40, ps)
            if backend == "cpu":
                play = max(play, math.ceil((math.ceil(max(0.0, float(ps)) * 1000.0 / (1.0 / 30.0)) + 15000) / 1000.0))
            return 60 + play + 3 + 30 >= 3600

        rows = [(ps, "cpu") for ps in range(20, 131)] + [(ps, "cuda") for ps in range(3490, 3521)]
        manifest = []
        for i, (ps, backend) in enumerate(rows):
            p = self.case / f"a1-{i}.json"
            p.write_text(json.dumps({**VALID_SPEC, "playSeconds": ps}), encoding="utf-8")
            manifest.append({"path": str(p), "backend": backend})
        mf = self.case / "a1-rows.json"
        mf.write_text(json.dumps(manifest), encoding="utf-8")   # (one row list on disk: the command line stays short)
        got = self.preflight(f"$out = [Collections.Generic.List[object]]::new(); foreach ($r in @(Get-Content -Raw -LiteralPath '{mf}' | ConvertFrom-Json)) {{ "
                             "$b = [IO.File]::ReadAllBytes($r.path); $out.Add((Get-VenueLegSpecRefusal -Bytes $b -Path $r.path -Backend $r.backend -PlannedLegType 'playback').code) }; "
                             "ConvertTo-Json -Compress -InputObject @($out)")
        self.assertEqual(len(got), len(rows))
        flips = 0
        for (ps, backend), code in zip(rows, got):
            with self.subTest(playSeconds=ps, backend=backend):
                self.assertEqual(code, "LEG_SPEC_INVALID" if refused(ps, backend) else "", (ps, backend, code))
            flips += refused(ps, backend)
        self.assertTrue(0 < flips < len(rows))   # both sides of the bound on the sweep
        self.assertFalse(refused(116, "cpu"))
        self.assertTrue(refused(117, "cpu"))
        # the finding's own input: the shipped cpu spec with only playSeconds changed
        shipped = json.loads((DV / "legs" / "m16-1243-cpu-reduced-fullscreen-s4.json").read_text(encoding="utf-8"))
        res = self.spec_refusal({**shipped, "playSeconds": 117}, backend="cpu")
        self.assertEqual(res["code"], "LEG_SPEC_INVALID", res)
        self.assertIn("ATTRCUDA_TIMEBUDGET_EXCEEDS_SMOKE_CEILING", res["reason"])
        self.assertEqual(self.spec_refusal({**shipped, "playSeconds": 116}, backend="cpu")["code"], "")

    def test_vpgvp1_r2_p2_a4_every_leg_child_is_bound_to_the_judged_generator_bytes(self) -> None:
        """r1 adversary pass 2 A4: the generator could be replaced or deleted after the preflight judged it, and the leg then ran (or refused at bind after the claim) a contract
        nobody judged. The chain now hands each leg child the sha256 of the generator bytes the plan preflight read (-ExpectPlaybackGeneratorSha256 /
        -ExpectExportGeneratorSha256), and Invoke-VenueLeg refuses DVE_GENERATOR_CHANGED before it generates anything (test_dual_venue_evidence.py pins that refusal)."""
        args_log = self.case / "leg-args.log"
        rd = self.case / "lane-a4"
        r = self.run_chain(rd, [self.specs[0]], "-NoSupplementary", env=self.env(FAKE_LEG_ARGS_LOG=str(args_log)))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        line = args_log.read_text(encoding="utf-8").splitlines()[0].split()
        bachelor = DV.parent / "bachelor"
        # r2 adversary pass 3 A6: the digest covers the generator AND the two files every generator loads (the time-budget module, the length gate); r4 (pass 6 A3): and
        # AttrCudaOwnerFootage.psm1, which the playback generator embeds by name during generation
        # r5 (adversary 47e72337 A3): and the owner-clip resolver, its verifier, the consent table and the venue table
        shared = [bachelor / "AttrCudaArtifacts.psm1", DV.parent / "gui-smoke-length-gate.ps1", bachelor / "AttrCudaOwnerFootage.psm1",
                  DV.parent.parent / "gates" / "resolve_consented_clip.py", DV.parent.parent / "gates" / "verify_consented_footage.py",
                  DV.parent.parent / "hooks" / "mlv-never-authorized.py", DV / "venues.json"]
        flag, gen = "-ExpectPlaybackGeneratorSha256", "playback-attr-3-cuda-job.ps1"
        self.assertIn(flag, line)
        text = "".join(hashlib.sha256(f.read_bytes()).hexdigest() + "\n" for f in [bachelor / gen, *shared])
        self.assertEqual(line[line.index(flag) + 1], hashlib.sha256(text.encode("utf-8")).hexdigest())
        # r3 (adversary pass 4 A3): a playback leg asks for its OWN kind's digest only. The export digest on a playback leg's line meant the dispatch had loaded the export
        # contract (the playback preflight never reads it, pass 3 A7), so a stalled export-stage-job.ps1 held a playback leg under its claim.
        self.assertNotIn("-ExpectExportGeneratorSha256", line)

    def test_vpgvp1_r2_p3_a7_a_playback_plan_never_needs_the_export_generator(self) -> None:
        """r2 adversary pass 3 A7: the loader read all five files for every spec, so an export generator held FileShare.None (or gone) refused a playback plan that never runs
        it. Each kind now loads only its own generator and the files it loads: with export-stage-job.ps1 held exclusively, a playback spec is judged ('' here)."""
        spec = self.case / "a7.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        export_gen = DV.parent / "bachelor" / "export-stage-job.ps1"
        got = self.preflight(f"$h = [IO.FileStream]::new('{export_gen}', [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None); "
                             f"try {{ $b = [IO.File]::ReadAllBytes('{spec}'); $r = Get-VenueLegSpecRefusal -Bytes $b -Path 'x' -Backend 'cuda' -PlannedLegType 'playback' }} finally {{ $h.Dispose() }}; "
                             "$r | Select-Object code, reason | ConvertTo-Json -Compress")
        self.assertEqual(got["code"], "", got)

    def test_vpgvp1_r2_p3_a3_a4_one_end_for_the_load_and_the_batch_deadline_by_scope(self) -> None:
        """r2 adversary pass 3 A3: each of the five reads got a fresh allowance, so one load could take five bounds. The loader now fixes ONE end at entry (the bound from now,
        or the deadline less its reserve) and every read and parse fits inside it. A4: the batch's deadline lookups name -Scope Script, so a caller's
        $PSDefaultParameterValues['Get-Variable:Scope'] cannot hide the deadline. Pinned on the code (the interleavings cannot be scheduled from a test)."""
        mod = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        body = mod[mod.index("function Get-VenueGeneratorContractSet"):mod.index("function Get-VenueGeneratorContractDigest")]
        self.assertEqual(body.count("Read-VenueLegSpecBytesWithin"), 1)
        # r3 (adversary pass 4 A4): the end is no longer one wall-clock instant; the room is re-judged on a monotonic clock before every read and after every parse. The
        # behaviour is swept on a fake clock in test_vpgvp1_r3_a4_a8_the_load_room_sweep_on_a_fake_clock; here only that every read and every kept parse asks the room first.
        # before each read, after each parse, after the lift (r3 pass 5 A3), and before a lift refusal is answered (r4 pass 6 A4); r4 pass 7 A4: never after a timed-out
        # read (it is labelled by the room that bounded it); r11 (48f3d56a A6): and before each parse or hash, before the shared lift and before the export budget's lift;
        # r12 (0d93e1bc A4): and $outOfRoom, the step check between the lift's steps (the decode and the parse ask the room through $live)
        self.assertEqual(body.count("$r = & $room"), 8, body)
        self.assertIn("-Live $live", body)
        self.assertLess(body.index("$room = {"), body.index("foreach ($k in $keys)"))
        batch = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        for fn in ("function Get-BatchNotAfterUtc", "function Get-SpecReadBoundSec"):
            fb = batch[batch.index(fn):]
            fb = fb[:fb.index("\n}\n")]
            with self.subTest(fn):
                # r3 (adversary pass 4 A5): the script's own variable, never the lookup cmdlet ($PSDefaultParameterValues['Get-Variable:Exclude'] hid it); behaviour in
                # test_vpgvp1_r3_a5_the_batch_deadline_survives_get_variable_defaults
                self.assertNotIn("Get-Variable", fb)
                self.assertIn("$script:deadline", fb)

    # ---------------------------------------------------------------- VENUE-PREFLIGHT-GENERATOR-VALIDATION-PARITY-1 r3 (adversary-e409a6ba.json A3, A4, A5, A8, A9)
    A4_SWEEP_PS = r"""
param([string]$Mod, [string]$Rows, [string]$Out)
$ErrorActionPreference = 'Stop'
Import-Module $Mod -DisableNameChecking
$m = Get-Module VenueLegSpecPreflight
$global:FC = @{}
$global:ParseMemo = @{}
& $m {
    $script:SweepOrigParse = ${function:ConvertTo-VenueGeneratorContract}
    # the fake reader: answers after its row's read time on the fake clock, or gives up at its bound / its absolute end (whichever is sooner), as the native reader does
    Set-Item function:script:Read-VenueLegSpecBytesWithin {
        param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '')
        $fc = $global:FC; $i = [int]$fc.i; $fc.i = $i + 1; $fc.cur = $i
        $na = $(if ($null -eq $NotAfterUtc) { $null } else { ([datetime]$NotAfterUtc - $fc.w0).TotalSeconds })
        # r4 (adversary pass 6 A2): mono = the read carries a monotonic end that has not passed yet (a real Stopwatch instant: the fake clock does not move it)
        $fc.log.Add([pscustomobject]@{ bound = $BoundSec; na = $na; leaf = [IO.Path]::GetFileName($Path); mono = ($MonoEndTimestamp -gt [Diagnostics.Stopwatch]::GetTimestamp()) })
        $lim = $BoundSec
        if ($null -ne $NotAfterUtc) { $lim = [Math]::Min($lim, ([datetime]$NotAfterUtc - $fc.w).TotalSeconds) }
        $r = [double]$fc.read[$i]
        # (r4 pass 7 A4: readStep = a wall-clock step DURING a read that times out)
        if ($r -ge $lim) { $adv = [Math]::Max(0.0, $lim); $fc.m += $adv; $fc.w = $fc.w.AddSeconds($adv + [double]$fc.readStep); return [pscustomobject]@{ state = 'TIMEOUT'; bytes = $null; error = ''; identity = '' } }
        $fc.m += $r; $fc.w = $fc.w.AddSeconds($r)
        [pscustomobject]@{ state = 'OK'; bytes = [IO.File]::ReadAllBytes($Path); error = ''; identity = '' }
    }
    # the parse: the real one (memoised: the sweep times it on the fake clock), then its row's parse time, then (after the first file) the row's wall-clock step
    Set-Item function:script:ConvertTo-VenueGeneratorContract {
        param([string]$Path, [byte[]]$Bytes)
        if (-not $global:ParseMemo.ContainsKey($Path)) { $global:ParseMemo[$Path] = & $script:SweepOrigParse -Path $Path -Bytes $Bytes }
        $fc = $global:FC; $p = [double]$fc.parse[[int]$fc.cur]
        $fc.m += $p; $fc.w = $fc.w.AddSeconds($p)
        if ([int]$fc.cur -eq 0) { $fc.w = $fc.w.AddSeconds([double]$fc.step) }
        $global:ParseMemo[$Path]
    }
    $script:VenueLoadClock = @{ elapsedSec = { [double]$global:FC.m }; utcNow = { [datetime]$global:FC.w } }
    # r3 pass 5 A3: the lift after the last parse (each of the length gate's three constants, timed once at its top-level evaluation) costs the row's tail time
    $script:SweepOrigConst = ${function:Get-VenueConstantAstValue}
    Set-Item function:script:Get-VenueConstantAstValue {
        param($Ast)
        $fc = $global:FC; $top = ([int]$fc.depth -eq 0); $fc.depth = [int]$fc.depth + 1
        try { $v = & $script:SweepOrigConst -Ast $Ast } finally { $fc.depth = [int]$fc.depth - 1 }
        if ($top) { $t = [double]$fc.tail; $fc.m += $t; $fc.w = $fc.w.AddSeconds($t) }
        # r4 (adversary pass 6 A4): a lift that fails (a constant that is not one) after its time
        if ($top -and $fc.liftThrow) { throw 'not a numeric constant expression: (sweep)' }
        $v
    }
}
$w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc)
$res = [Collections.Generic.List[object]]::new()
foreach ($row in @(Get-Content -Raw -LiteralPath $Rows | ConvertFrom-Json)) {
    $global:FC = @{ i = 0; cur = 0; m = 0.0; w0 = $w0; w = $w0; read = @($row.read); parse = @($row.parse); step = [double]$row.step; log = [Collections.Generic.List[object]]::new()
        depth = 0; tail = $(if ($null -ne $row.PSObject.Properties['tail']) { [double]$row.tail } else { 0.0 })
        liftThrow = ($null -ne $row.PSObject.Properties['liftThrow'] -and [bool]$row.liftThrow)
        readStep = $(if ($null -ne $row.PSObject.Properties['readStep']) { [double]$row.readStep } else { 0.0 }) }
    $naV = $null
    if ($row.naKind -ceq 'sec') { $naV = $w0.AddSeconds([double]$row.na) } elseif ($row.naKind -ceq 'bogus') { $naV = 'bogus' } elseif ($row.naKind -ceq 'mintick') { $naV = [datetime]::new(1, [DateTimeKind]::Utc) }
    $o = & $m { param($na, $cap, $kind)
        $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null
        try { $s = Get-VenueGeneratorContractSet -Kind $kind -NotAfterUtc $na -ReadBoundSec $cap; @{ err = [string]$s.error; timeout = [bool]$s.timeout; deadline = [bool]$s.deadline; cpu = [bool]$s.cpuPaceDeclared; digest = [string]$s.digest } }
        catch { @{ err = 'THROW ' + ($_.Exception.Message -replace '\s+', ' '); timeout = $false; deadline = $false; cpu = $false; digest = '' } } } $naV ([double]$row.cap) ([string]$row.kind)
    $res.Add([pscustomobject]@{ err = $o.err; timeout = $o.timeout; deadline = $o.deadline; cpu = $o.cpu; digest = $o.digest; log = @($global:FC.log) })
}
[IO.File]::WriteAllText($Out, (ConvertTo-Json -Depth 6 -Compress -InputObject @($res)))
"""

    @staticmethod
    def a4_oracle(cap: float, na_kind: str, na: float, read: list, parse: list, step: float, tail: float = 0.0, lift_throw: bool = False) -> tuple:
        """The load's room, exactly: a monotonic allowance of `cap` s from the call (a wall-clock step moves none of it) and, with a caller's end, the wall-clock time to
        that end less the 2 s reserve. A read starts only with room and is granted the room as its bound; r4 (adversary pass 6 A2): its absolute WALL-CLOCK end is the
        caller's own end less the reserve (none without one; r3's instant derived from the room was moved by a wall-clock step and expired healthy reads), and its
        MONOTONIC end is the instant the room ends (checked apart: `mono` in the log). r4 (pass 6 A3): five files for playback (the generator, the time-budget module, the
        length gate, AttrCudaOwnerFootage.psm1 -- hashed only, never parsed -- and the smoke runner). A file is kept only when room is left after its parse, and the load
        answers only when room is left after the lift that follows the last parse (three constants, `tail` s each). r4 (pass 6 A4): a lift that FAILS (its first constant,
        after `tail` s) is judged after the clock too: no room left is the timeout, else the unreadable refusal ("unreadable"). deadline = the caller's end, not the cap,
        is the nearer limit at the moment the load stops. An end that cannot be read is one already passed (no read)."""
        if na_kind in ("bogus", "mintick"):
            return ("timeout", True, [])
        cap = max(0.0, min(3600.0, cap))
        dl = na if na_kind == "sec" else None
        m = w = 0.0
        reads = []
        hash_only = {3, 4, 5, 6, 7}   # r5 (47e72337 A3): AttrCudaOwnerFootage.psm1, the resolver, its verifier, the consent table, the venue table

        def room():
            cap_left = cap - m
            dl_left = math.inf if dl is None else dl - w - 2.0
            return min(cap_left, dl_left), dl_left <= cap_left

        for i in range(len(read)):
            left, by_dl = room()
            if left <= 0:
                return ("timeout", by_dl, reads)
            reads.append((left, None if dl is None else dl - 2.0))
            lim = left
            if read[i] >= lim:
                # r4 (adversary pass 7 A4): a timed-out read is the limit that bounded it (sampled before it), whatever the wall clock did during it
                return ("timeout", by_dl, reads)
            cost = read[i] + (0.0 if i in hash_only else parse[i])
            m += cost
            w += cost
            if i == 0:
                w += step
            left, by_dl = room()
            if left <= 0:
                return ("timeout", by_dl, reads)
        lift = tail if lift_throw else 3 * tail
        m += lift
        w += lift
        left, by_dl = room()
        if left <= 0:
            return ("timeout", by_dl, reads)
        return ("unreadable" if lift_throw else "ok", False, reads)

    @staticmethod
    def a4_five(read: list, parse: list) -> tuple:
        """r4 (pass 6 A3): a four-file schedule (generator, budget module, length gate, smoke runner) as the five reads the playback load now makes: the hashed-only
        AttrCudaOwnerFootage.psm1 (0.05 s, no parse) fourth, the smoke runner last. r5 (47e72337 A3): nine reads, the four hashed-only consent and venue files (0.05 s
        each, no parse) after AttrCudaOwnerFootage.psm1."""
        return read[:3] + [0.05] * 5 + read[3:], parse[:3] + [0.0] * 5 + parse[3:]

    def run_a4_sweep(self, rows: list) -> list:
        script = self.case / "a4-sweep.ps1"
        script.write_text(self.A4_SWEEP_PS, encoding="utf-8")
        rows_file = self.case / "a4-rows.json"
        rows_file.write_text(json.dumps(rows), encoding="utf-8")
        out = self.case / "a4-out.json"
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script), "-Mod", str(DV / "VenueLegSpecPreflight.psm1"), "-Rows", str(rows_file),
                            "-Out", str(out)], capture_output=True, text=True, timeout=540)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(out.read_text(encoding="utf-8-sig"))
        self.assertEqual(len(got), len(rows))
        return got

    def test_vpgvp1_r3_a4_a8_the_load_room_sweep_on_a_fake_clock(self) -> None:
        """r2 adversary pass 4 A4: the load's end was ONE wall-clock instant fixed at entry, so a clock step in either direction moved it (back 60 s: a 30 s cap granted a
        26 s read after 5 s had passed; forward 60 s: a read past the caller's deadline was reported as the cap's), and a parse that finished past the end was judged on the same
        clock. A8: an unreadable -NotAfterUtc ('bogus', DateTime(1)) threw on the reserve's AddSeconds instead of refusing with no read. Swept on a fake clock (read and
        parse times, wall-clock steps of -60/0/+60 s after the first file, caps 30 and 10 s, caller's end none/300/40/4/1/-5 s, four schedules incl. a stall and a 3 s
        parse overrun) against the exact oracle above: every read's bound and absolute end, the outcome and which limit set it."""
        schedules = {
            "fast": ([0.5, 0.5, 0.5, 0.5], [0.1, 0.1, 0.1, 0.1]),
            "5-then-26": ([4.5, 26.0, 0.5, 0.5], [0.5, 0.1, 0.1, 0.1]),
            "stall-first": ([1.0e6, 0.5, 0.5, 0.5], [0.1, 0.1, 0.1, 0.1]),
            "parse-overrun": ([0.5, 0.5, 0.5, 0.05], [0.1, 0.1, 0.1, 3.0]),
            # r3 pass 5 A3: the lift after the last parse overruns a 10 s cap (3 x 3 s after 2.4 s of loading) and fits a 30 s one
            "tail-overrun": ([0.5, 0.5, 0.5, 0.5], [0.1, 0.1, 0.1, 0.1], 3.0),
        }
        rows = []
        for name, sched in schedules.items():
            read, parse = self.a4_five(sched[0], sched[1])
            tail = sched[2] if len(sched) > 2 else 0.0
            for step in (-60.0, 0.0, 60.0):
                for cap in (30.0, 10.0):
                    for na_kind, na in (("none", 0.0), ("sec", 300.0), ("sec", 40.0), ("sec", 4.0), ("sec", 1.0), ("sec", -5.0)):
                        rows.append({"name": name, "read": read, "parse": parse, "step": step, "cap": cap, "naKind": na_kind, "na": na, "kind": "playback", "tail": tail})
        # r4 (adversary pass 6 A4): a lift that fails after 0, 3 or 9 s, against caps 30 and 10 s and the caller's ends: late = the timeout, in time = unreadable
        lift_read, lift_parse = self.a4_five([0.5] * 4, [0.1] * 4)
        for tail in (0.0, 3.0, 9.0):
            for cap in (30.0, 10.0):
                for na_kind, na in (("none", 0.0), ("sec", 300.0), ("sec", 13.0), ("sec", 7.0)):   # (no end at exactly the cap: a tie is decided by float noise)
                    rows.append({"name": f"lift-throw-{tail}", "read": lift_read, "parse": lift_parse, "step": 0.0, "cap": cap, "naKind": na_kind, "na": na, "kind": "playback",
                                 "tail": tail, "liftThrow": True})
        five_read, five_parse = self.a4_five([0.5] * 4, [0.1] * 4)
        # r4 (adversary pass 7 A4): a stalled first read with the wall clock stepped back or forward 60 s DURING it: labelled by the limit that bounded it
        stall_read, stall_parse = self.a4_five([1.0e6, 0.5, 0.5, 0.5], [0.1] * 4)
        for read_step in (-60.0, 60.0):
            for cap in (30.0, 10.0):
                for na_kind, na in (("none", 0.0), ("sec", 300.0), ("sec", 40.0), ("sec", 5.0)):
                    rows.append({"name": f"read-step-{read_step}", "read": stall_read, "parse": stall_parse, "step": 0.0, "cap": cap, "naKind": na_kind, "na": na,
                                 "kind": "playback", "readStep": read_step})
        for na_kind in ("bogus", "mintick"):
            rows.append({"name": "a8", "read": five_read, "parse": five_parse, "step": 0.0, "cap": 30.0, "naKind": na_kind, "na": 0.0, "kind": "playback"})
        rows.append({"name": "cap0", "read": five_read, "parse": five_parse, "step": 0.0, "cap": 0.0, "naKind": "none", "na": 0.0, "kind": "playback"})
        got = self.run_a4_sweep(rows)
        outcomes = set()
        for row, res in zip(rows, got):
            status, by_dl, reads = self.a4_oracle(row["cap"], row["naKind"], row["na"], row["read"], row["parse"], row["step"], row.get("tail", 0.0), row.get("liftThrow", False))
            outcomes.add((status, by_dl))
            with self.subTest(name=row["name"], step=row["step"], cap=row["cap"], na=(row["naKind"], row["na"])):
                self.assertFalse(res["err"].startswith("THROW"), res)
                if status == "ok":
                    self.assertEqual((res["err"], res["timeout"]), ("", False), res)
                elif status == "unreadable":
                    self.assertEqual(res["timeout"], False, res)
                    self.assertTrue(res["err"].startswith("GENERATOR_UNREADABLE"), res)
                else:
                    self.assertTrue(res["timeout"], res)
                    self.assertTrue(res["err"].startswith("GENERATOR_READ_TIMEOUT"), res)
                    self.assertEqual(res["deadline"], by_dl, res)
                log = res["log"] if isinstance(res["log"], list) else [res["log"]]
                self.assertEqual(len(log), len(reads), (log, reads))
                for entry, (bound, na) in zip(log, reads):
                    self.assertAlmostEqual(entry["bound"], bound, delta=1e-6)
                    if na is None:
                        self.assertIsNone(entry["na"])
                    else:
                        self.assertAlmostEqual(entry["na"], na, delta=1e-6)
                    self.assertTrue(entry["mono"], entry)   # r4 pass 6 A2: every read carries its room's monotonic end
        # both outcomes and both limits occur on the sweep, and a failed lift both in time and late
        self.assertTrue({("ok", False), ("timeout", True), ("timeout", False), ("unreadable", False)} <= outcomes, outcomes)

    def test_vpgvp1_r3_p5_a4_the_lifted_constants_survive_set_variable_defaults(self) -> None:
        """r3 adversary pass 5 A4 (DISTINGUISHED, this test is the evidence): the finding said an in-process caller's $PSDefaultParameterValues ('Set-Variable:Exclude' =
        'GuiSmoke*', or 'Set-Variable:WhatIf') skips the Set-Variable that sets the length gate's three lifted constants, so a legal 25 s cpu spec (the shipped
        m16-1243-cpu-reduced-fullscreen-s2.json) is refused. A caller's defaults do not reach a cmdlet called from inside a module's session state (VenueLegSpecPreflight.psm1
        is a module; the lease batch, where A5 was real, is a script). Pinned as a control: under each default the shipped cpu spec is judged '' and the ceiling still
        refuses playSeconds 117 on cpu (it passed on 4c2f7edb, before and after r3's second iteration)."""
        shipped = DV / "legs" / "m16-1243-cpu-reduced-fullscreen-s2.json"
        over = self.case / "p5-a4-117.json"
        over.write_text(json.dumps({**json.loads(shipped.read_text(encoding="utf-8")), "playSeconds": 117}), encoding="utf-8")
        for label, default in (("exclude", "@{ 'Set-Variable:Exclude' = 'GuiSmoke*' }"), ("whatif", "@{ 'Set-Variable:WhatIf' = $true }"), ("none", "@{}")):
            got = self.preflight(f"$global:PSDefaultParameterValues = {default}; "
                                 f"$a = Get-VenueLegSpecRefusal -Bytes ([IO.File]::ReadAllBytes('{shipped}')) -Path 's2' -Backend 'cpu' -PlannedLegType 'playback'; "
                                 f"$o = Get-VenueLegSpecRefusal -Bytes ([IO.File]::ReadAllBytes('{over}')) -Path 'o' -Backend 'cpu' -PlannedLegType 'playback'; "
                                 "[pscustomobject]@{ shipped = $a.code; shippedWhy = $a.reason; over = $o.code } | ConvertTo-Json -Compress")
            with self.subTest(label):
                self.assertEqual(got["shipped"], "", got)
                self.assertEqual(got["over"], "LEG_SPEC_INVALID", got)

    def test_vpgvp1_r3_a9_a_kind_in_any_case_loads_the_same_contract(self) -> None:
        """r2 adversary pass 4 A9: -Kind binds case-insensitively ('PLAYBACK'), but the loader compared it ordinally, so 'PLAYBACK' loaded no smoke runner and judged no cpu
        pace ceiling. The kind is now normalised once: every spelling loads the same files and gives the same contract and digest."""
        rows = [{"name": k, "read": [0.01] * 4, "parse": [0.0] * 4, "step": 0.0, "cap": 30.0, "naKind": "none", "na": 0.0, "kind": k}
                for k in ("playback", "PLAYBACK", "Playback")]
        got = self.run_a4_sweep(rows)
        leaves = [sorted(e["leaf"] for e in (r["log"] if isinstance(r["log"], list) else [r["log"]])) for r in got]
        self.assertIn("run-release-gui-smoke.ps1", leaves[0])
        for row, res, lv in zip(rows, got, leaves):
            with self.subTest(kind=row["kind"]):
                self.assertEqual(res["err"], "", res)
                self.assertEqual((lv, res["cpu"], res["digest"]), (leaves[0], got[0]["cpu"], got[0]["digest"]))
        self.assertTrue(got[0]["cpu"])

    def test_vpgvp1_r3_a3_each_leg_asks_only_for_its_own_kinds_digest(self) -> None:
        """r2 adversary pass 4 A3: the chain (and the lease batch) asked for BOTH kinds' digests at every leg's dispatch, so a playback leg cold-loaded the export contract under
        its claim and a stalled export-stage-job.ps1 held it. Get-VenueGeneratorShaArgs asks only for the planned kind's (the preflight's own export rule: 'export', ordinal,
        else playback): the fake reader proves the other kind's generator is never opened. Both dispatch sites call it with the leg's planned type."""
        rows = []
        for planned in ("playback", "export", "Export", "unknown"):
            rows.append({"planned": planned})
        script = self.case / "a3.ps1"
        script.write_text(r"""
param([string]$Mod, [string]$Rows, [string]$Out)
$ErrorActionPreference = 'Stop'
Import-Module $Mod -DisableNameChecking
$m = Get-Module VenueLegSpecPreflight
$res = [Collections.Generic.List[object]]::new()
foreach ($row in @(Get-Content -Raw -LiteralPath $Rows | ConvertFrom-Json)) {
    $global:Opened = [Collections.Generic.List[string]]::new()
    $a = & $m { param($planned)
        $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null
        $orig = ${function:Read-VenueLegSpecBytesWithin}
        Set-Item function:script:Read-VenueLegSpecBytesWithin { param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '') $global:Opened.Add([IO.Path]::GetFileName($Path)); $mono = @{}; if ($MonoEndTimestamp) { $mono['MonoEndTimestamp'] = $MonoEndTimestamp }; & $orig -Path $Path -BoundSec $BoundSec -NotAfterUtc $NotAfterUtc @mono }.GetNewClosure()
        try { @(Get-VenueGeneratorShaArgs -PlannedLegType $planned) } finally { Set-Item function:script:Read-VenueLegSpecBytesWithin $orig } } ([string]$row.planned)
    $res.Add([pscustomobject]@{ args = @($a); opened = @($global:Opened) })
}
[IO.File]::WriteAllText($Out, (ConvertTo-Json -Depth 4 -Compress -InputObject @($res)))
""", encoding="utf-8")
        rows_file = self.case / "a3-rows.json"
        rows_file.write_text(json.dumps(rows), encoding="utf-8")
        out = self.case / "a3-out.json"
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script), "-Mod", str(DV / "VenueLegSpecPreflight.psm1"), "-Rows", str(rows_file),
                            "-Out", str(out)], capture_output=True, text=True, timeout=300)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(out.read_text(encoding="utf-8-sig"))
        bachelor = DV.parent / "bachelor"
        shared = [bachelor / "AttrCudaArtifacts.psm1", DV.parent / "gui-smoke-length-gate.ps1"]
        # r4 (adversary pass 6 A3): the dependents each generator loads by name during generation, after the three: AttrCudaOwnerFootage.psm1 (both), and for export the
        # playback generator (its template) and DualVenueRunner.psm1 (reparsed)
        # r5 (adversary 47e72337 A3): then the resolver, its verifier, the consent table, and (playback) the venue table
        consent = [DV.parent.parent / "gates" / "resolve_consented_clip.py", DV.parent.parent / "gates" / "verify_consented_footage.py", DV.parent.parent / "hooks" / "mlv-never-authorized.py"]
        extras = {"playback-attr-3-cuda-job.ps1": [bachelor / "AttrCudaOwnerFootage.psm1", *consent, DV / "venues.json"],
                  "export-stage-job.ps1": [bachelor / "playback-attr-3-cuda-job.ps1", bachelor / "AttrCudaOwnerFootage.psm1", DV / "DualVenueRunner.psm1", *consent,
                                           DV / "venues.json"]}   # (r5 pass 3c75e363 A1)

        def digest(gen: str) -> str:
            files = [bachelor / gen, *shared, *extras[gen]]
            return hashlib.sha256("".join(hashlib.sha256(f.read_bytes()).hexdigest() + "\n" for f in files).encode("utf-8")).hexdigest()

        # the file each kind must never open: a playback leg never the export generator (r3 pass 4 A3); an export leg never the smoke runner (it judges no pace ceiling)
        want = {"playback": ("-ExpectPlaybackGeneratorSha256", "playback-attr-3-cuda-job.ps1", "export-stage-job.ps1"),
                "export": ("-ExpectExportGeneratorSha256", "export-stage-job.ps1", "run-release-gui-smoke.ps1")}
        for row, res in zip(rows, got):
            kind = "export" if row["planned"] == "export" else "playback"
            flag, gen, other = want[kind]
            with self.subTest(planned=row["planned"]):
                self.assertEqual(res["args"], [flag, digest(gen)], res)
                opened = res["opened"] if isinstance(res["opened"], list) else [res["opened"]]
                self.assertIn(gen, opened)
                self.assertNotIn(other, opened)
        chain = (DV / "Invoke-VenueChain.ps1").read_text(encoding="utf-8")
        batch = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        self.assertEqual(chain.count("Get-ChainGeneratorShaArgs ([string]$Leg.plannedLegType)") + chain.count("Get-ChainGeneratorShaArgs ([string]$leg.plannedLegType)"), 2)
        self.assertIn("Get-VenueGeneratorShaArgs -PlannedLegType $PlannedLegType", chain)
        self.assertNotIn("@('export', '-ExpectExportGeneratorSha256')", chain + batch)
        self.assertIn("Get-VenueGeneratorShaArgs -PlannedLegType $gType", batch)

    def test_vpgvp1_r4_a2_a_read_never_opens_after_its_monotonic_end(self) -> None:
        """r3 adversary pass 6 A2 (case 2): the loader sampled its room, and a caller suspended before the native read started a FRESH relative bound there, so a wall clock
        stepped back let the read open after the room it was granted had ended. The read now carries the room's end on the MONOTONIC clock: past it no file is opened,
        whatever the relative bound and the wall clock say. Swept over the monotonic end (passed by 5 s, 1 s, 1 ms; ahead by 30 s, none) with a 30 s bound and no wall end,
        on a file held FileShare.None (an open that started would answer FAILED, a sharing violation; one never started answers TIMEOUT at once)."""
        f = self.case / "r4-a2.bin"
        f.write_bytes(b"{}")
        got = self.preflight(
            "$ErrorActionPreference = 'Stop'; $fq = [Diagnostics.Stopwatch]::Frequency; $res = [ordered]@{}; "
            f"$h = [IO.FileStream]::new('{f}', [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None); "
            "try { foreach ($off in @(-5.0, -1.0, -0.001, 30.0)) { $sw = [Diagnostics.Stopwatch]::StartNew(); "
            f"$r = Read-VenueLegSpecBytesWithin -Path '{f}' -BoundSec 30 -MonoEndTimestamp ([Diagnostics.Stopwatch]::GetTimestamp() + [long]($off * $fq)); "
            "$res[[string]$off] = @{ state = $r.state; ms = $sw.ElapsedMilliseconds } } } finally { $h.Dispose() }; "
            f"$r = Read-VenueLegSpecBytesWithin -Path '{f}' -BoundSec 30 -MonoEndTimestamp ([Diagnostics.Stopwatch]::GetTimestamp() - $fq); $res['released-passed'] = @{{ state = $r.state; ms = 0 }}; "
            f"$r = Read-VenueLegSpecBytesWithin -Path '{f}' -BoundSec 30 -MonoEndTimestamp ([Diagnostics.Stopwatch]::GetTimestamp() + 30 * $fq); $res['released-ahead'] = @{{ state = $r.state; ms = 0 }}; "
            f"$r = Read-VenueLegSpecBytesWithin -Path '{f}' -BoundSec 30; $res['released-none'] = @{{ state = $r.state; ms = 0 }}; "
            "[pscustomobject]$res | ConvertTo-Json -Compress -Depth 3")
        for off in ("-5", "-1", "-0.001"):
            with self.subTest(off=off):
                self.assertEqual(got[off]["state"], "TIMEOUT", got)
                self.assertLess(got[off]["ms"], 1000, got)
        self.assertEqual(got["30"]["state"], "FAILED", got)   # control: an end ahead lets the open start (the lock refuses it)
        self.assertEqual(got["released-passed"]["state"], "TIMEOUT", got)
        self.assertEqual((got["released-ahead"]["state"], got["released-none"]["state"]), ("OK", "OK"), got)
        mod = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        body = mod[mod.index("function Get-VenueGeneratorContractSet"):mod.index("function Get-VenueGeneratorContractDigest")]
        self.assertIn("-NotAfterUtc $readNotAfter -MonoEndTimestamp $r.monoEnd", body)
        self.assertNotIn("$r.wall.AddSeconds($r.left)", body)

    def test_vpgvp1_r4_a5_the_guard_rejudges_only_changed_bytes_and_never_reads_a_generator(self) -> None:
        """r3 adversary pass 6 A5 and pass 4c2f7edb A2: the lease batch's content guard re-ran the FULL predicate in a fresh runspace, so it cold-loaded the generator
        contract under the claim (no deadline there: held it ~54 s past -DeadlineUtc on a stalled smoke runner) and, after the lease opened, a share-locked unchanged
        generator turned an unchanged spec into LEG_SPEC_INVALID and charged the lease. The guard now compares the spec's bytes with the judged ones first; only changed
        bytes are judged again, by -NoGeneratorContract (master's typed refusals, no generator file). Behaviour: with every generator file held FileShare.None, the
        predicate under -NoGeneratorContract opens none of them and still answers the spec-only refusals (schema, backend) and '' for the shipped cpu spec."""
        shipped = DV / "legs" / "m16-1243-cpu-reduced-fullscreen-s2.json"
        bad_schema = self.case / "r4-a5-schema.json"
        bad_schema.write_text(json.dumps({**json.loads(shipped.read_text(encoding="utf-8")), "schema": "nope"}), encoding="utf-8")
        bad_backend = self.case / "r4-a5-backend.json"
        bad_backend.write_text(json.dumps({**json.loads(shipped.read_text(encoding="utf-8")), "backends": ["cuda"]}), encoding="utf-8")
        bachelor = DV.parent / "bachelor"
        held = [bachelor / "playback-attr-3-cuda-job.ps1", bachelor / "export-stage-job.ps1", bachelor / "AttrCudaArtifacts.psm1", DV.parent / "gui-smoke-length-gate.ps1",
                DV.parent / "run-release-gui-smoke.ps1", bachelor / "AttrCudaOwnerFootage.psm1"]
        opens = "; ".join(f"$hs.Add([IO.FileStream]::new('{p}', [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None))" for p in held)
        got = self.preflight(
            "$hs = [Collections.Generic.List[IO.FileStream]]::new(); " + opens + "; "
            "try { $o = [ordered]@{}; "
            f"foreach ($p in @('{shipped}', '{bad_schema}', '{bad_backend}')) {{ $r = Get-VenueLegSpecRefusal -Bytes ([IO.File]::ReadAllBytes($p)) -Path 'x' -Backend 'cpu' -PlannedLegType 'playback' -NoGeneratorContract; $o[[IO.Path]::GetFileName($p)] = [string]$r.code }}; "
            "$full = Get-VenueLegSpecRefusal -Bytes ([IO.File]::ReadAllBytes("
            f"'{shipped}')) -Path 'x' -Backend 'cpu' -PlannedLegType 'playback'; $o['full'] = [string]$full.code; $o['fullWhy'] = [string]$full.reason "
            "} finally { foreach ($h in $hs) { $h.Dispose() } }; [pscustomobject]$o | ConvertTo-Json -Compress")
        self.assertEqual(got[shipped.name], "", got)
        self.assertEqual(got[bad_schema.name], "LEG_SPEC_INVALID", got)
        self.assertEqual(got[bad_backend.name], "BAD_BACKEND", got)
        # control: the FULL predicate does read the generator files, so the held ones refuse it (the r3 guard's failure)
        self.assertEqual(got["full"], "LEG_SPEC_INVALID", got)
        self.assertIn("GENERATOR_UNREADABLE", got["fullWhy"], got)
        batch = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        at = batch.index("function Get-InputContentRefusal")
        guard = batch[at:batch.index("} elseif ($g.kind -ceq 'build') {", at)]
        branch = guard[guard.index("if ($legPlanMode -and $g.specSha256) {"):guard.index("} elseif ($legPlanMode) {")]
        self.assertLess(branch.index("if ($nowSha -cne [string]$g.specSha256) {"), branch.index("Get-VenueLegSpecRefusal"))
        self.assertIn("-NoGeneratorContract", branch)
        self.assertNotIn("Get-LegSpecRefusal ", branch)

    def test_vpgvp1_r4_4c2f7edb_a5_a_link_in_a_contract_path_is_found_and_a_held_path_cannot_move(self) -> None:
        """r3 adversary pass 4c2f7edb A5: the leg held each contract file open, but the handle holds a link's TARGET, so a junction or symlink re-pointed after the hash
        handed the generator other bytes by name. The leg now refuses (DVE_GENERATOR_CHANGED) when any component of a contract path below the checkout is a reparse point
        (Get-VenueContractPathReparse), asked with every file held. Evidence for the rest: a plain folder that holds a held file cannot be renamed (so it cannot be swapped
        for a link), and the file itself cannot be deleted."""
        root = self.case / "r4-reparse"
        real = root / "real" / "sub"
        real.mkdir(parents=True)
        (real / "gen.ps1").write_text("param()\n", encoding="utf-8")
        got = self.preflight(
            f"$j = New-Item -ItemType Junction -Path '{root / 'link'}' -Target '{root / 'real'}'; $o = [ordered]@{{}}; "
            f"$o['viaLink'] = Get-VenueContractPathReparse -Path '{root / 'link' / 'sub' / 'gen.ps1'}' -Root '{root}'; "
            f"$o['plain'] = Get-VenueContractPathReparse -Path '{real / 'gen.ps1'}' -Root '{root}'; "
            f"$o['outside'] = Get-VenueContractPathReparse -Path '{real / 'gen.ps1'}' -Root '{root / 'elsewhere'}'; "
            f"$h = [IO.FileStream]::new('{real / 'gen.ps1'}', [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read); "
            f"try {{ $o['rename'] = try {{ [IO.Directory]::Move('{real}', '{root / 'real' / 'moved'}'); 'MOVED' }} catch {{ 'REFUSED' }}; "
            f"$o['delete'] = try {{ [IO.File]::Delete('{real / 'gen.ps1'}'); 'DELETED' }} catch {{ 'REFUSED' }} }} finally {{ $h.Dispose() }}; "
            "[pscustomobject]$o | ConvertTo-Json -Compress")
        self.assertTrue(got["viaLink"].endswith("link"), got)
        self.assertEqual(got["plain"], "", got)
        self.assertNotEqual(got["outside"], "", got)
        self.assertEqual((got["rename"], got["delete"]), ("REFUSED", "REFUSED"), got)
        # r11 (48f3d56a A4): the hold and the path judgement are ONE module function the leg calls before it compares the digest
        leg = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        self.assertIn("Lock-VenueGeneratorContract -Paths $contractPaths", leg)
        self.assertLess(leg.index("Lock-VenueGeneratorContract -Paths $contractPaths"), leg.index("$lockedDigest = $(if ($lockedShas.Count -eq $contractPaths.Count)"))

    def test_vpgvp1_r11_48f3d56a_a4_a_link_swapped_for_a_plain_path_after_the_hash_never_passes(self) -> None:
        """adversary pass 48f3d56a A4 (blocker, introduced; = f8a4916f A5): the leg hashed each contract file through a handle that followed links, then judged the
        path BY NAME for reparse points. A link swapped for a plain path between the two (the handle still holds the old target) passed the judgement, and the generator
        loaded the plain path's other bytes by name. The judgement is now made on the handles themselves: every component below the root is opened WITHOUT following a
        link, refused when it is a reparse point, and held (no rename or delete) until the generator returns, so the name keeps reaching the bytes hashed. The swap is
        the module's offline seam $script:VenueContractAfterHashHook (run once after the hash; $null in production): a junction folder on the way to the file is
        replaced by a plain folder holding other bytes. Rows: that swap (refused, or the bytes hashed are the bytes now at the name), a junction left in place
        (refused), a plain path with no swap (held and hashed), and a plain path whose folder the hook tries to move (the hold refuses the move)."""
        rows = []
        for case in ("swap", "junction", "plain", "move"):
            root = self.case / f"r11-a4-{case}"
            (root / "real" / "sub").mkdir(parents=True)
            (root / "real" / "sub" / "gen.ps1").write_bytes(b"# the bytes hashed\n")
            (root / "other" / "sub").mkdir(parents=True)
            (root / "other" / "sub" / "gen.ps1").write_bytes(b"# other bytes\n")
            if case in ("swap", "junction"):
                path = root / "link" / "sub" / "gen.ps1"
                setup = f"[void](New-Item -ItemType Junction -Path '{root / 'link'}' -Target '{root / 'real'}'); "
            else:
                path = root / "real" / "sub" / "gen.ps1"
                setup = ""
            hook = {"swap": f"{{ try {{ [IO.Directory]::Delete('{root / 'link'}'); [IO.Directory]::Move('{root / 'other'}', '{root / 'link'}'); $global:R11A4 = 'SWAPPED' }} catch {{ $global:R11A4 = 'REFUSED' }} }}",
                    "move": f"{{ try {{ [IO.Directory]::Move('{root / 'real'}', '{root / 'moved'}'); [IO.Directory]::Move('{root / 'other'}', '{root / 'real'}'); $global:R11A4 = 'SWAPPED' }} catch {{ $global:R11A4 = 'REFUSED' }} }}"}.get(case, "$null")
            rows.append((case, path, setup, hook, root))
        body = "$o = [ordered]@{}; $m = Get-Module VenueLegSpecPreflight; "
        for case, path, setup, hook, root in rows:
            body += (setup + f"$global:R11A4 = 'NONE'; & $m {{ param($h) $script:VenueContractAfterHashHook = $h }} {hook}; "
                     f"try {{ $r = Lock-VenueGeneratorContract -Paths @('{path}') -RepoRoot '{root}' }} finally {{ & $m {{ $script:VenueContractAfterHashHook = $null }} }}; "
                     f"$now = try {{ $s = [IO.FileStream]::new('{path}', [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite); "
                     "try { ([BitConverter]::ToString([Security.Cryptography.SHA256]::HashData($s)) -replace '-', '').ToLowerInvariant() } finally { $s.Dispose() } } catch { 'UNREADABLE' }; "
                     "foreach ($l in $r.locks) { $l.Dispose() }; "
                     f"$o['{case}'] = [ordered]@{{ shas = @($r.shas); now = $now; hook = $global:R11A4 }}; ")
        body += "[pscustomobject]$o | ConvertTo-Json -Compress -Depth 4"
        got = self.preflight(body)
        hashed = hashlib.sha256(b"# the bytes hashed\n").hexdigest()
        swap = got["swap"]
        with self.subTest(case="swap"):
            self.assertTrue(len(swap["shas"]) == 0 or swap["shas"] == [swap["now"]],
                            f"a junction swapped for a plain folder after the hash passed: hashed {swap['shas']}, the name now reads {swap['now']} ({swap['hook']})")
        with self.subTest(case="junction"):
            self.assertEqual(got["junction"]["shas"], [], got["junction"])
        with self.subTest(case="plain"):
            self.assertEqual(got["plain"]["shas"], [hashed], got["plain"])
        with self.subTest(case="move"):
            self.assertEqual(got["move"]["hook"], "REFUSED", got["move"])
            self.assertEqual(got["move"]["shas"], [hashed], got["move"])

    def test_vpgvp1_r11_ed221746_a3_a_junctioned_root_re_pointed_after_the_hash_never_passes(self) -> None:
        """adversary pass ed221746 A3 (introduced by r11's no-follow hold): OpenNoFollow judged and held only the components BELOW the root, so a checkout reached
        through a junction (the root itself, or a folder above it) re-pointed after the hash sent the generator's load by name into another checkout. Every component
        from the volume root down is now opened without following a link, refused when it is a reparse point, and held. Rows: the root is a junction re-pointed to
        another checkout by the offline seam $script:VenueContractAfterHashHook (refused, or the bytes hashed are the bytes now at the name), a root junction left in
        place (refused), and a plain root (held and hashed)."""
        out = {}
        for case in ("repoint", "junction", "plain"):
            base = self.case / f"r11-a3-{case}"
            for name, text in (("A", b"# checkout A\n"), ("B", b"# checkout B\n")):
                (base / name / "sub").mkdir(parents=True)
                (base / name / "sub" / "gen.ps1").write_bytes(text)
            out[case] = base
        hashed = hashlib.sha256(b"# checkout A\n").hexdigest()
        body = "$o = [ordered]@{}; $m = Get-Module VenueLegSpecPreflight; "
        for case, base in out.items():
            root = base / ("A" if case == "plain" else "J")
            if case != "plain":
                body += f"[void](New-Item -ItemType Junction -Path '{root}' -Target '{base / 'A'}'); "
            hook = (f"{{ try {{ [IO.Directory]::Delete('{root}'); [void](New-Item -ItemType Junction -Path '{root}' -Target '{base / 'B'}'); $global:R11A3 = 'REPOINTED' }} "
                    "catch { $global:R11A3 = 'REFUSED' } }") if case == "repoint" else "$null"
            path = root / "sub" / "gen.ps1"
            body += (f"$global:R11A3 = 'NONE'; & $m {{ param($h) $script:VenueContractAfterHashHook = $h }} {hook}; "
                     f"try {{ $r = Lock-VenueGeneratorContract -Paths @('{path}') -RepoRoot '{root}' }} finally {{ & $m {{ $script:VenueContractAfterHashHook = $null }} }}; "
                     f"$now = try {{ $s = [IO.FileStream]::new('{path}', [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite); "
                     "try { ([BitConverter]::ToString([Security.Cryptography.SHA256]::HashData($s)) -replace '-', '').ToLowerInvariant() } finally { $s.Dispose() } } catch { 'UNREADABLE' }; "
                     "foreach ($l in $r.locks) { $l.Dispose() }; "
                     f"$o['{case}'] = [ordered]@{{ shas = @($r.shas); now = $now; hook = $global:R11A3 }}; ")
        body += "[pscustomobject]$o | ConvertTo-Json -Compress -Depth 4"
        got = self.preflight(body)
        rp = got["repoint"]
        with self.subTest(case="repoint"):
            self.assertTrue(len(rp["shas"]) == 0 or rp["shas"] == [rp["now"]],
                            f"a root junction re-pointed after the hash passed: hashed {rp['shas']}, the name now reads {rp['now']} ({rp['hook']})")
        with self.subTest(case="junction"):
            self.assertEqual(got["junction"]["shas"], [], got["junction"])
        with self.subTest(case="plain"):
            self.assertEqual(got["plain"]["shas"], [hashed], got["plain"])

    def test_vpgvp1_r11_ed221746_a2_a_final_judgement_never_answers_ok_from_a_stale_monotonic_reading(self) -> None:
        """adversary pass ed221746 A2 (introduced by r11's reorder): Judge read the monotonic timestamp FIRST, so a caller descheduled inside its final judgement
        (after its wait saw the read complete) judged the absolute monotonic end on a reading older than the pause and answered OK past that end. The monotonic
        readings are now taken LAST (after the wall clock), and a bound judged over re-reads the wall clock only to label it. The pause is the native offline seam
        TestJudgeSamplePauseMs on the caller's thread, after TestJudgeSampleSkip=1 (the wait's own judgement) is let through: so it lands in the final Over().
        Swept: the pause 0, 150, 300, 600 ms x the monotonic end 100 and 200 ms away (cap 30 s, no wall end), after one warm-up read: a pause at least 50 ms past
        the end is TIMEOUT (not the wall's); an unpaused read is OK."""
        p = self.case / "r11-ed221746-a2.json"
        p.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rows = [(pause, end) for end in (100, 200) for pause in (0, 150, 300, 600)]
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); $f = [Diagnostics.Stopwatch]::Frequency; "
                f"$b = $null; $e = $null; $id = $null; $w = $false; [void]$T::ReadWithin('{p}', 0, 30000, [long]0, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "foreach ($row in @(" + ", ".join(f"@({pause}, {end})" for pause, end in rows) + ")) { "
                "$b = $null; $e = $null; $id = $null; $w = $false; $T::TestJudgeSampleSkip = 1; $T::TestJudgeSamplePauseMs = [int]$row[0]; "
                "$me = [Diagnostics.Stopwatch]::GetTimestamp() + [long]($f * [int]$row[1] / 1000.0); "
                f"$rc = $T::ReadWithin('{p}', 0, 30000, [long]0, $me, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "$T::TestJudgeSamplePauseMs = 0; $T::TestJudgeSampleSkip = 0; $o.Add(@($rc, $w)) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (pause, end), (rc, wall) in zip(rows, got):
            with self.subTest(pause_ms=pause, mono_end_ms=end):
                if pause >= end + 50:
                    self.assertEqual(rc, 2, "a read whose final judgement was paused past its monotonic end answered OK")
                    self.assertFalse(wall, "a monotonic-end timeout was labelled the wall end's")
                elif pause == 0:
                    self.assertEqual(rc, 0, "an unpaused read was not OK")

    def test_vpgvp1_r11_89165ab9_a2_a_final_judgement_never_answers_ok_from_a_stale_cap_reading(self) -> None:
        """adversary pass 89165ab9 A2 (introduced by r11's reorder): Judge read the cap's elapsed time (the Stopwatch) and the absolute monotonic end's timestamp as
        TWO readings, so a caller descheduled between them judged the cap on the older one and answered OK past the cap (BoundSec 0.1, no monotonic end). Both are
        now ONE monotonic reading (the cap's elapsed time is derived from the same timestamp). The pause is TestJudgeSamplePauseMs on the caller's thread after
        TestJudgeSampleSkip=1 (the final Over()). Swept: the pause 0, 150, 300, 600 ms x the cap 100 and 200 ms (wall end 10 s away, no monotonic end), after one
        warm-up read: a pause at least 50 ms past the cap is TIMEOUT (the cap's); an unpaused read is OK."""
        p = self.case / "r11-89165ab9-a2.json"
        p.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rows = [(pause, cap) for cap in (100, 200) for pause in (0, 150, 300, 600)]
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); "
                f"$b = $null; $e = $null; $id = $null; $w = $false; [void]$T::ReadWithin('{p}', 0, 30000, [long]0, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "foreach ($row in @(" + ", ".join(f"@({pause}, {cap})" for pause, cap in rows) + ")) { "
                "$b = $null; $e = $null; $id = $null; $w = $false; $T::TestJudgeSampleSkip = 1; $T::TestJudgeSamplePauseMs = [int]$row[0]; "
                f"$rc = $T::ReadWithin('{p}', 0, [int]$row[1], [DateTime]::UtcNow.AddSeconds(10).Ticks, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "$T::TestJudgeSamplePauseMs = 0; $T::TestJudgeSampleSkip = 0; $o.Add(@($rc, $w)) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (pause, cap), (rc, wall) in zip(rows, got):
            with self.subTest(pause_ms=pause, cap_ms=cap):
                if pause >= cap + 50:
                    self.assertEqual(rc, 2, "a read whose final judgement was paused past its cap answered OK")
                    self.assertFalse(wall, "a cap-bound timeout was labelled the wall end's")
                elif pause == 0:
                    self.assertEqual(rc, 0, "an unpaused read was not OK")

    def test_vpgvp1_r12_0d93e1bc_a1_a5_a_judgement_paused_between_any_two_readings_answers_the_end_that_passed_first(self) -> None:
        """adversary pass 0d93e1bc A1 and A5 (introduced by r11's reading order). A1: the caller's final judgement read the wall clock first; paused after that reading
        (the wall end passed meanwhile) it judged the wall end on the stale sample, the cap on a live monotonic reading, and answered OK after NotAfterUtc. A5: a
        judgement that saw the cap spent re-read the wall clock for its LABEL; paused before that re-read (the wall end passed meanwhile) it relabelled the cap's
        timeout the deadline's (chain exit 3, not 2). The judgement is now ONE bracketed snapshot (wall, monotonic, wall): over when any end is spent at its
        reading, and the label is the end that passed FIRST, measured at the monotonic reading from a bracket no wider than 1 ms (a wider one, a pause, is taken
        again). Swept on the native seams (TestSamplePausePoint 0 = after the first wall reading, 1 = after the monotonic reading; TestJudgeSampleSkip 0 = the
        wait's first judgement, 1 = the next one, the final judgement when the read is fast): the pause 0, 150, 600 ms x (cap, wall end) (100, 400), (400, 100),
        (30000, 100), (100, 30000) ms x the worker's delay 0 and 1000 ms, after one warm-up read. A stalled read is TIMEOUT; a fast one is TIMEOUT when an end
        passed at least 50 ms before the paused reading that sees it, and OK unpaused; every TIMEOUT is labelled by the end that passed first."""
        p = self.case / "r12-0d93e1bc-a1-a5.json"
        p.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        ends = ((100, 400), (400, 100), (30000, 100), (100, 30000))
        rows = [(pt, sk, pause, cap, wall, delay) for delay in (0, 1000) for pt in (0, 1) for sk in (0, 1) for pause in (0, 150, 600) for cap, wall in ends]
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); "
                f"$b = $null; $e = $null; $id = $null; $w = $false; [void]$T::ReadWithin('{p}', 0, 30000, [long]0, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "foreach ($row in @(" + ", ".join(f"@({pt}, {sk}, {pause}, {cap}, {wall}, {delay})" for pt, sk, pause, cap, wall, delay in rows) + ")) { "
                "$b = $null; $e = $null; $id = $null; $w = $false; $T::TestSamplePausePoint = [int]$row[0]; $T::TestJudgeSampleSkip = [int]$row[1]; "
                "$T::TestJudgeSamplePauseMs = [int]$row[2]; $na = [DateTime]::UtcNow.AddMilliseconds([int]$row[4]).Ticks; "
                f"$rc = $T::ReadWithin('{p}', [int]$row[5], [int]$row[3], $na, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "$T::TestJudgeSamplePauseMs = 0; $T::TestJudgeSampleSkip = 0; $T::TestSamplePausePoint = 0; $o.Add(@($rc, $w)) }; "
                "ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (pt, sk, pause, cap, wall_ms, delay), (rc, wall) in zip(rows, got):
            with self.subTest(point=pt, skip=sk, pause_ms=pause, cap_ms=cap, wall_end_ms=wall_ms, delay_ms=delay):
                if delay:
                    must = True
                elif pause == 0:
                    must = False
                    self.assertEqual(rc, 0, "an unpaused fast read was not OK")
                else:
                    # r12 pass 4b0179b1 A1: also at point 1 with skip 1 (the FINAL judgement paused after its monotonic reading): the wide bracket is taken again
                    # even when it judged live, so a cap that passed during the pause is TIMEOUT (it answered OK from the monotonic reading before the pause)
                    must = min(cap, wall_ms) <= pause - 50
                if must:
                    self.assertEqual(rc, 2, "a read judged after an end passed answered OK (A1)")
                if rc == 2:
                    self.assertEqual(wall, wall_ms < cap, "a TIMEOUT was labelled by an end that passed later (A5)" if wall else "a TIMEOUT the wall end stopped first was labelled the cap's")
        native = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        judge = native[native.index("int Judge(bool entry, out bool wall) {"):native.index("const int SnapshotAttempts")]
        # pass 4b0179b1 A1: the bracket's width is judged BEFORE a live answer; A2: the label measures the wall at the bracket's midpoint; A3: a wall end seen spent
        # by any reading of the judgement stays spent (the clock steps cannot be scheduled from a test: pinned on the code)
        # r13 (adversary 2d0dc447 A1): a live answer also needs the late monotonic reading (after the bracket) to be live; A2: the midpoint stays the same-snapshot
        # estimate and an earlier sighting is carried forward; A3: the sighting is recorded once
        self.assertLess(judge.index("> SnapshotTightTicks && attempt < SnapshotAttempts) { continue; }"), judge.index("if (left > 0 && leftLate > 0 && !wallSeenOnce) { return Math.Min(left, leftLate); }"))
        self.assertIn("wall1 + (wall2 - wall1) / 2", judge)
        self.assertIn("if (notAfter > 0 && wallNow >= notAfter && !wallSeenOnce) { wallSeenOnce = true;", judge)
        self.assertIn("if (left > 0 && wallSeenOnce) { wall = true; return 0; }", judge)

    def test_vpgvp1_r13_2d0dc447_a1_a_final_judgement_paused_in_every_bracket_never_answers_live_past_its_cap(self) -> None:
        """adversary pass 2d0dc447 A1 (blocker, introduced by r12): a wide bracket was taken again at most four times, and the FOURTH was accepted whatever its width,
        so a final judgement paused after its monotonic reading in every attempt answered live from a monotonic reading older than the last pause: the read that
        completed before its cap was handed back OK after it. A live answer is now judged on a monotonic reading taken AFTER the bracket (monoLate) too.
        Swept on the native seams (TestSamplePausePoint 1 = after the monotonic reading, TestJudgeSampleSkip 1 = the final judgement, the new
        TestJudgeSamplePauseRepeat = how many of its brackets are paused): pause 150 ms x repeats 1 and 4 x cap 520, 560, 1500, 30000 ms (no wall end), after one
        warm-up read. Four pauses (about 600 ms) pass caps 520 and 560 between the fourth monotonic reading and the answer: TIMEOUT, labelled the cap's; one pause
        (a tight retake) and the wide caps stay OK."""
        p = self.case / "r13-2d0dc447-a1.json"
        p.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rows = [(rep, cap) for rep in (1, 4) for cap in (520, 560, 1500, 30000)]
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); "
                f"$b = $null; $e = $null; $id = $null; $w = $false; [void]$T::ReadWithin('{p}', 0, 30000, [long]0, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "foreach ($row in @(" + ", ".join(f"@({rep}, {cap})" for rep, cap in rows) + ")) { "
                "$b = $null; $e = $null; $id = $null; $w = $false; $T::TestSamplePausePoint = 1; $T::TestJudgeSampleSkip = 1; "
                "$T::TestJudgeSamplePauseRepeat = [int]$row[0]; $T::TestJudgeSamplePauseMs = 150; "
                f"$rc = $T::ReadWithin('{p}', 0, [int]$row[1], [long]0, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "$T::TestJudgeSamplePauseMs = 0; $T::TestJudgeSamplePauseRepeat = 0; $T::TestJudgeSampleSkip = 0; $T::TestSamplePausePoint = 0; $o.Add(@($rc, $w)) }; "
                "ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (rep, cap), (rc, wall) in zip(rows, got):
            with self.subTest(repeats=rep, cap_ms=cap):
                if rep * 150 >= cap + 30:
                    self.assertEqual(rc, 2, "a judgement paused in every bracket answered live after its cap (A1)")
                if rep * 150 + 500 <= cap:
                    self.assertEqual(rc, 0, "a judgement whose pauses all ended well before its cap was not OK")
                if rc == 2:
                    self.assertFalse(wall, "a cap-bound timeout (no wall end) was labelled the wall end's")
        native = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        judge = native[native.index("int Judge(bool entry, out bool wall) {"):native.index("const int SnapshotAttempts")]
        # A1: the late monotonic reading comes after the bracket's second wall reading
        self.assertLess(judge.index("long wall2 = DateTime.UtcNow.Ticks + TestWallOffsetTicks;"), judge.index("long monoLate = System.Diagnostics.Stopwatch.GetTimestamp();"))
        # A2 (the rollback case; a clock step cannot be scheduled from a test: pinned on the code): an earlier snapshot's sighting is carried forward on the
        # monotonic clock to the labelling reading, never replaced by a later pre-expiry estimate
        self.assertIn("if (wallSeenOnce && seenAttempt < attempt) { wallEst = Math.Max(wallEst, seenWall + (long)Math.Floor((labelMono - seenMono) * (double)TimeSpan.TicksPerSecond / freq)); }", judge)

    def test_vpgvp1_r13_2d0dc447_a3_a_wall_step_inside_the_room_starts_no_read_after_the_wall_end(self) -> None:
        """adversary pass 2d0dc447 A3 (blocker, introduced): the load's room read the wall clock ONCE, before its last elapsed reading, so a forward step between the
        two (the caller paused there) was judged on the stale wall reading and a read, decode, parse or lift step was granted after the wall end. The room now reads
        the wall clock again after its last elapsed reading and the deadline's end is the nearer of the two mappings. Swept on the load's fake clock: the
        monotonic clock stands still, the caller's end is 10 s away (8 s of room after the 2 s reserve), and the wall clock steps forward by 0, 5, 7.9, 8.1, 12 or
        60 s right after the FIRST room's first wall reading. Exact oracle: a step at or past the room (8 s) starts no read and is the deadline's timeout; a
        smaller one loads every file."""
        steps = (0.0, 5.0, 7.9, 8.1, 12.0, 60.0)
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($step in @(" + ", ".join(repr(s) for s in steps) + ")) { "
                "$s = & $m { param($step) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null; "
                "$global:FC = @{ w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); step = [double]$step; walls = 0; reads = 0 }; $global:FC.w = $global:FC.w0; "
                "$script:VenueLoadClock = @{ elapsedSec = { 0.0 }; utcNow = { $global:FC.walls += 1; $r = [datetime]$global:FC.w; "
                "if ($global:FC.walls -eq 1) { $global:FC.w = $global:FC.w0.AddSeconds($global:FC.step) }; $r } }; "
                "$orig = ${function:Read-VenueLegSpecBytesWithin}; "
                "Set-Item function:script:Read-VenueLegSpecBytesWithin { param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '') "
                "$global:FC.reads += 1; [pscustomobject]@{ state = 'OK'; bytes = [IO.File]::ReadAllBytes($Path); error = $null; identity = ''; byDeadline = $false } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $global:FC.w0.AddSeconds(10) } "
                "finally { Set-Item function:script:Read-VenueLegSpecBytesWithin $orig; $script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                "[pscustomobject]@{ reads = [int]$global:FC.reads; error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline } } $step; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(steps))
        for step, res in zip(steps, got):
            with self.subTest(step_s=step):
                if Fraction(step).limit_denominator(1000) >= 8:
                    self.assertEqual(res["reads"], 0, f"a read started after the wall end the room's own readings saw: {res}")
                    self.assertTrue(res["timeout"] and res["deadline"], res)
                    self.assertTrue(res["error"].startswith("GENERATOR_READ_TIMEOUT"), res)
                else:
                    self.assertEqual(res["error"], "", res)
                    self.assertGreaterEqual(res["reads"], 1, res)
        native = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        room = native[native.index("    $room = {"):native.index("    $loaded = $false")]
        self.assertLess(room.index("$el = $(if"), room.index("$wall2 = $(if"))

    def test_vpgvp1_r13_2d0dc447_a4_no_attribute_extraction_or_scriptblock_build_starts_outside_the_room(self) -> None:
        """adversary pass 2d0dc447 A4 (major, introduced): after the parse, the attributes of EVERY parameter were extracted with no room check between them, and the
        two lifted scriptblocks were built in one statement with no check between the builds, so a step that returned past the room still started the next one.
        ConvertTo-VenueGeneratorContract now asks -Live before each parameter's extraction and after the last; the lift checks the room between the two builds.
        Swept on a counting -Live that answers live for its first K questions (K = 0..8) over a generator with three parameters: the contract is spent exactly
        when the room ended before the last question (decode, parse, after the parse, one per parameter, after the last: 7 questions), and complete otherwise."""
        gen = self.case / "r13-a4-gen.ps1"
        gen.write_text("param([int]$A, [string]$B, [switch]$C)\n'x'\n", encoding="utf-8")
        ks = list(range(0, 9))
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                f"$bytes = [IO.File]::ReadAllBytes('{gen}'); "
                "foreach ($k in @(" + ", ".join(str(k) for k in ks) + ")) { "
                "$global:LC = 0; $global:LK = [int]$k; "
                "$c = & $m { param($b) ConvertTo-VenueGeneratorContract -Path 'gen.ps1' -Bytes $b -Live { $global:LC += 1; $global:LC -le $global:LK } } $bytes; "
                "$o.Add([pscustomobject]@{ spent = [bool]$c.spent; params = $(if ($null -ne $c.params) { $c.params.Count } else { -1 }); asked = [int]$global:LC }) }; "
                "ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(ks))
        for k, res in zip(ks, got):
            with self.subTest(live_answers=k):
                if k < 7:
                    self.assertTrue(res["spent"], f"an extraction step started after the room ended: {res}")
                    self.assertEqual(res["asked"], k + 1, f"work went on after the room answered spent: {res}")
                else:
                    self.assertFalse(res["spent"], res)
                    self.assertEqual(res["params"], 3, res)
        native = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        lift = native[native.index("$x = & $outOfRoom; if ($x) { return $x }   # r12 (4b0179b1 A4): before the scriptblocks are built"):native.index("    # r7 (adversary 51bb0120 A2): the export generator's own job time budget")]
        self.assertLess(lift.index("$tbSb = $tbAst.Body.GetScriptBlock()"), lift.index("# r13 (adversary 2d0dc447 A4): and between the two builds"))
        self.assertLess(lift.index("# r13 (adversary 2d0dc447 A4): and between the two builds"), lift.index("$psAst.Body.GetScriptBlock()"))

    def test_vpgvp1_r13_2d0dc447_a5_the_claim_guard_spec_reread_spends_the_budgets_absolute_end(self) -> None:
        """adversary pass 2d0dc447 A5 (major, introduced): the lease batch's content guard handed each spec re-read only the RELATIVE remainder of its budget, sampled
        before the read, so a guard worker suspended between that sample and the read got a fresh bound at the read and opened the spec after the budget ended. The
        budget now carries the monotonic instant it started (New-GuardBudget's start), and every re-read gets the budget's absolute monotonic end. Run on the
        batch's own functions (lifted from its AST) with the real bounded reader: the budget is 2.5 s and its clock still reads 0.1 s elapsed (the stale sample a
        suspended worker holds), while its true start lies `off` seconds in the past, for off = 0, 1, 2, 2.3, 2.7, 3, 5 s, on all three spec branches (the plan
        form's matched-digest read, the plan form's Get-LegSpecRefusal read, the scalar form's matched-digest read). Oracle: the read is TIMEOUT exactly when the
        budget's end has passed (off >= 2.5 s), OK otherwise."""
        spec = self.case / "r13-a5-spec.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        sha = hashlib.sha256(spec.read_bytes()).hexdigest()
        offs = (0.0, 1.0, 2.0, 2.3, 2.7, 3.0, 5.0)
        branches = (("plan-digest", "$true", sha), ("plan-refusal", "$true", ""), ("scalar-digest", "$false", sha))
        runner = DV / "Invoke-VenueLeaseBatch.ps1"
        names = ("'Get-InputContentRefusal', 'Set-GuardProgress', 'Wait-GuardReadSeam', 'Read-SpecBytesWithin', 'Get-BytesSha256', 'Get-SpecReadBoundSec', "
                 "'Get-SpecReadMonoEnd', 'Get-LegSpecRefusal', 'Get-SpecReadTimestamp', 'New-SpecReadClock', 'Get-BatchNotAfterUtc'")
        body = (f"$ast = [System.Management.Automation.Language.Parser]::ParseFile('{runner}', [ref]$null, [ref]$null); "
                f"foreach ($n in @({names})) {{ . ([scriptblock]::Create($ast.Find({{ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq $n }}, $true).Extent.Text)) }}; "
                "$min = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.AssignmentStatementAst] -and $x.Left.Extent.Text -ceq '$script:GuardReadMinSec' }, $true); "
                "if ($min) { . ([scriptblock]::Create($min.Extent.Text)) }; "
                "$real = ${function:Read-SpecBytesWithin}; $global:states = [Collections.Generic.List[string]]::new(); "
                "function Read-SpecBytesWithin { $r = & $real @args; $global:states.Add([string]$r.state); $r }; "
                "$script:guardProgress = $null; $script:guardDelaySeam = $null; $o = [Collections.Generic.List[object]]::new(); $fq = [Diagnostics.Stopwatch]::Frequency; "
                "foreach ($row in @(" + ", ".join(f"@('{name}', {mode}, '{s}', {off!r})" for name, mode, s in branches for off in offs) + ")) { "
                "$legPlanMode = [bool]$row[1]; $global:states.Clear(); "
                f"$script:guardedInputs = @([pscustomobject]@{{ kind = 'spec'; item = 1; path = '{spec}'; backend = 'cpu'; specSha256 = [string]$row[2] }}); "
                "$script:guardBudget = [pscustomobject]@{ clock = [pscustomobject]@{ Elapsed = [TimeSpan]::FromSeconds(0.1) }; sec = 2.5; what = 'the test budget'; code = 'SHARE_UNREACHABLE'; "
                "contentOff = $false; seam = 'claim'; artifactsOff = $true; start = [Diagnostics.Stopwatch]::GetTimestamp() - [long]([double]$row[3] * $fq) }; "
                "$code = try { [string](Get-InputContentRefusal).code } catch { 'THREW' }; "
                "$o.Add([pscustomobject]@{ branch = $row[0]; off = [double]$row[3]; state = ($global:states -join ','); code = $code }) }; "
                "ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(branches) * len(offs))
        for res in got:
            with self.subTest(branch=res["branch"], off_s=res["off"]):
                if res["off"] >= 2.5:
                    self.assertEqual(res["state"], "TIMEOUT", f"the re-read opened the spec after the guard's budget ended: {res}")
                    self.assertEqual(res["code"], "SHARE_UNREACHABLE", res)
                else:
                    self.assertEqual(res["state"], "OK", res)


    def test_vpgvp1_r13_46688500_a1_a_pause_inside_the_rooms_second_wall_reading_starts_no_step_after_the_cap(self) -> None:
        """adversary pass 46688500 A1 (blocker, introduced by r13's second wall reading): the room judged expiry and what was left on the elapsed reading taken BEFORE
        its second wall reading, so a caller paused inside that reading was granted a read, a parse or the digest after its cap. The room now reads the elapsed clock
        once more after the second wall reading and judges on it. Swept on the load's fake clock (cap 30 s, the caller's end 90 s away): the elapsed clock jumps to
        0, 15, 29.9, 30.1 or 45 s inside the FIRST room's second wall reading. Exact oracle: a jump at or past the cap starts no read and is the cap's timeout; a
        smaller one loads every file."""
        jumps = (0.0, 15.0, 29.9, 30.1, 45.0)
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($jump in @(" + ", ".join(repr(j) for j in jumps) + ")) { "
                "$s = & $m { param($jump) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null; "
                "$global:FC = @{ m = 0.0; w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); jump = [double]$jump; walls = 0; reads = 0 }; "
                "$script:VenueLoadClock = @{ elapsedSec = { [double]$global:FC.m }; utcNow = { $global:FC.walls += 1; if ($global:FC.walls -eq 2) { $global:FC.m = $global:FC.jump }; $global:FC.w0 } }; "
                "$orig = ${function:Read-VenueLegSpecBytesWithin}; "
                "Set-Item function:script:Read-VenueLegSpecBytesWithin { param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '') "
                "$global:FC.reads += 1; [pscustomobject]@{ state = 'OK'; bytes = [IO.File]::ReadAllBytes($Path); error = $null; identity = ''; byDeadline = $false } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $global:FC.w0.AddSeconds(90) } "
                "finally { Set-Item function:script:Read-VenueLegSpecBytesWithin $orig; $script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                "[pscustomobject]@{ reads = [int]$global:FC.reads; error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline } } $jump; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(jumps))
        for jump, res in zip(jumps, got):
            with self.subTest(jump_s=jump):
                if Fraction(jump).limit_denominator(1000) >= 30:
                    self.assertEqual(res["reads"], 0, f"a read started after the cap the room's last reading saw: {res}")
                    self.assertTrue(res["timeout"], res)
                    self.assertFalse(res["deadline"], f"a cap-bound stop (the deadline 88 s away) was labelled the deadline's: {res}")
                else:
                    self.assertEqual(res["error"], "", res)
                    self.assertGreaterEqual(res["reads"], 1, res)

    def test_vpgvp1_r13_46688500_a4_a2_a_wall_end_seen_passed_before_the_granted_end_labels_the_stop(self) -> None:
        """adversary pass 46688500 A4 (major, introduced): a room that had run out took its label from the room granted earlier (the cap's), even when the SAME
        judgement's wall readings put the caller's deadline at or before that granted end (a forward step seen while the cap was live): a deadline stop was the
        cap's (chain exit 2, not 3). The sticky room now names the deadline when this judgement's deadline end is at or before the granted end (a tie is the
        wall's). Swept on the load's fake clock: a cap-bound room is granted (cap 30 s, the caller's end 90 s away, 2 s reserve); after the first read the room
        reads elapsed 29.9 s, the wall clock stepped to s seconds after the start, then elapsed 30.1 s, for s = 10, 60, 87, 89, 92, 120. Exact oracle: the stop is
        the deadline's exactly when 30.1 + (90 - s) - 2 <= 30 (r14, adversary 0c79a53d A3: the wall reading mapped from the elapsed reading taken AFTER it, never
        from the earlier 29.9 s; no swept step lies between the two mappings' thresholds, 87.9 and 88.1). A2 (the same-snapshot rollback; a clock step inside one bracket cannot be scheduled from a test:
        pinned on the code): the label's wall estimate is never below the first wall reading."""
        steps = (10.0, 60.0, 87.0, 89.0, 92.0, 120.0)
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($st in @(" + ", ".join(repr(s) for s in steps) + ")) { "
                "$s = & $m { param($st) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null; "
                "$global:FC = @{ w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); s = [double]$st; armed = $false; k = 0; reads = 0 }; "
                "$script:VenueLoadClock = @{ elapsedSec = { if ($global:FC.armed) { $global:FC.k += 1; if ($global:FC.k -eq 1) { 29.9 } else { 30.1 } } else { 0.0 } }; "
                "utcNow = { if ($global:FC.armed) { $global:FC.w0.AddSeconds($global:FC.s) } else { $global:FC.w0 } } }; "
                "$orig = ${function:Read-VenueLegSpecBytesWithin}; "
                "Set-Item function:script:Read-VenueLegSpecBytesWithin { param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '') "
                "$global:FC.reads += 1; $global:FC.armed = $true; [pscustomobject]@{ state = 'OK'; bytes = [IO.File]::ReadAllBytes($Path); error = $null; identity = ''; byDeadline = $false } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $global:FC.w0.AddSeconds(90) } "
                "finally { Set-Item function:script:Read-VenueLegSpecBytesWithin $orig; $script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                "[pscustomobject]@{ reads = [int]$global:FC.reads; error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline } } $st; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(steps))
        for st, res in zip(steps, got):
            with self.subTest(wall_step_s=st):
                self.assertTrue(res["timeout"], f"a room past its granted end answered: {res}")
                self.assertEqual(res["reads"], 1, res)
                by_deadline = Fraction(301, 10) + (90 - Fraction(st).limit_denominator(1000)) - 2 <= 30
                self.assertEqual(res["deadline"], by_deadline, f"the stop was labelled by the end that passed later: {res}")
        native = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        judge = native[native.index("int Judge(bool entry, out bool wall) {"):native.index("const int SnapshotAttempts")]
        self.assertIn("long wallEst = left > 0 ? wallNow : Math.Max(wall1, wall1 + (wall2 - wall1) / 2);", judge)

    def test_vpgvp1_r13_2d0dc447_a6_a_contract_path_through_a_link_is_refused_by_the_preflight(self) -> None:
        """adversary pass 2d0dc447 A6 (major, introduced; = 47e72337 A4): the preflight read the generator contract through a FileStream, which follows links, while
        the leg holds the same files with OpenNoFollow and refuses a path through a reparse point (DVE_GENERATOR_CHANGED), so a contract file reached through a
        link passed the preflight and the leg refused it after the probe, the claim or the lease. The contract reads now open each file the way the leg does
        (-NoFollowRoot: no link followed from the volume's root down). Rows: a file reached through a junction (FAILED), the same file by its plain path (OK),
        and through the junction without -NoFollowRoot (OK: a spec read, which the leg reads by name too, keeps following)."""
        root = self.case / "r13-a6"
        real = root / "real" / "sub"
        real.mkdir(parents=True)
        (real / "gen.ps1").write_text("param()\n", encoding="utf-8")
        got = self.preflight(
            f"$j = New-Item -ItemType Junction -Path '{root / 'link'}' -Target '{root / 'real'}'; $o = [ordered]@{{}}; "
            f"$r = Read-VenueLegSpecBytesWithin -Path '{root / 'link' / 'sub' / 'gen.ps1'}' -BoundSec 10 -NoFollowRoot '{root}'; $o['link'] = $r.state; $o['linkWhy'] = [string]$r.error; "
            f"$o['plain'] = (Read-VenueLegSpecBytesWithin -Path '{real / 'gen.ps1'}' -BoundSec 10 -NoFollowRoot '{root}').state; "
            f"$o['followed'] = (Read-VenueLegSpecBytesWithin -Path '{root / 'link' / 'sub' / 'gen.ps1'}' -BoundSec 10).state; "
            "[pscustomobject]$o | ConvertTo-Json -Compress")
        self.assertEqual(got["link"], "FAILED", got)
        self.assertIn("link", got["linkWhy"], got)
        self.assertEqual(got["plain"], "OK", got)
        self.assertEqual(got["followed"], "OK", got)
        native = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        load = native[native.index("function Get-VenueGeneratorContractSet {"):native.index("function Get-VenueGeneratorContractDigest {")]
        self.assertIn("-MonoEndTimestamp $r.monoEnd -NoFollowRoot $noFollow", load)
        self.assertIn("if ($k -cne 'smokeRunner') {", load)

    def test_vpgvp1_r14_0c79a53d_a1_a_no_follow_walk_starts_no_call_after_its_caller_gave_up(self) -> None:
        """adversary pass 0c79a53d A1 (major, introduced by r13's no-follow open): the no-follow walk opened every component from the volume's root down and queried
        its attributes with no bound check between those calls, so a component open that returned after the caller gave up (TIMEOUT) was followed by an attribute
        query and more opens. The walk now judges the read's bound before every open and after it, before the attribute query. Swept on the native seams
        TestNoFollowOpenPauseMs (one pause on the pool thread right after the FIRST component's open returned; 0 in production) and TestNoFollowCalls (each open and
        each attribute query): the pause 0, 150, 400, 900 ms x the bound 50 and 200 ms (wall end 10 s away). The caller answers within its bound plus two 50 ms
        slices plus 400 ms of process slack; a pause at least 150 ms past the bound is TIMEOUT with exactly ONE call made (the paused open); no pause reads OK."""
        top = self.case / "r14-a1"
        plain = top / "plain"
        plain.mkdir(parents=True)
        gen = plain / "gen.ps1"
        gen.write_text("param()\n", encoding="utf-8")
        rows = [(pause, bound) for bound in (50, 200) for pause in (0, 150, 400, 900)]
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({pause}, {bound})" for pause, bound in rows) + ")) { "
                "$b = $null; $e = $null; $id = $null; $w = $false; $T::TestNoFollowCalls = 0; $T::TestNoFollowOpenPauseMs = [int]$row[0]; "
                "$sw = [Diagnostics.Stopwatch]::StartNew(); "
                f"$rc = $T::ReadWithin('{gen}', 0, [int]$row[1], [DateTime]::UtcNow.AddSeconds(10).Ticks, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w, '{top}'); "
                "$ms = $sw.Elapsed.TotalMilliseconds; $T::TestNoFollowOpenPauseMs = 0; [Threading.Thread]::Sleep([int]$row[0] + 400); "
                "$o.Add(@($rc, $ms, $T::TestNoFollowCalls)) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (pause, bound), (rc, ms, calls) in zip(rows, got):
            with self.subTest(pause_ms=pause, bound_ms=bound):
                self.assertLess(ms, bound + 2 * 50 + 400, f"the caller was held {ms:.0f} ms by a paused no-follow open")
                if pause == 0:
                    self.assertEqual(rc, 0, "an unpaused no-follow read did not answer OK")
                    self.assertEqual(calls % 2, 0, f"every open is followed by its attribute query: {calls}")
                if pause >= bound + 150:
                    self.assertEqual(rc, 2, "a read whose walk was paused past the bound was not a timeout")
                    self.assertEqual(calls, 1, f"the walk made {calls - 1} more file-system call(s) after its caller gave up")

    def test_vpgvp1_r14_0c79a53d_a3_a_stale_elapsed_reading_is_no_evidence_the_deadline_passed_first(self) -> None:
        """adversary pass 0c79a53d A3 (major, introduced): a room that had run out was labelled the deadline's when THIS judgement's deadline end, mapped from the
        elapsed reading taken BEFORE a wall reading (a conservative mapping for granting room), was at or before the granted end. A caller paused between that
        elapsed reading and the wall reading had the deadline's end mapped early by the whole pause, so a cap stop was named the deadline's (chain exit 3, not 2).
        The label's evidence now maps each wall reading from the elapsed reading taken AFTER it (never earlier than the true end). Swept on the load's fake clock:
        cap 30 s, the caller's end D s after the start (2 s reserve) for D = 31.5, 32, 32.5, 34; after the first read the room reads elapsed 29 s, then the pause
        ends at P = 30.6, 31, 33 s (every later reading, wall and elapsed, at P). Exact oracle: the stop is the deadline's exactly when D - 2 <= 30."""
        ends = (Fraction(63, 2), Fraction(32), Fraction(65, 2), Fraction(34))
        pauses = (Fraction(153, 5), Fraction(31), Fraction(33))
        rows = [(d, p) for d in ends for p in pauses]
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({float(d)!r}, {float(p)!r})" for d, p in rows) + ")) { "
                "$s = & $m { param($row) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null; "
                "$global:FC = @{ w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); p = [double]$row[1]; armed = $false; k = 0; reads = 0 }; "
                "$script:VenueLoadClock = @{ elapsedSec = { if ($global:FC.armed) { $global:FC.k += 1; if ($global:FC.k -eq 1) { 29.0 } else { $global:FC.p } } else { 0.0 } }; "
                "utcNow = { if ($global:FC.armed) { $global:FC.w0.AddSeconds($global:FC.p) } else { $global:FC.w0 } } }; "
                "$orig = ${function:Read-VenueLegSpecBytesWithin}; "
                "Set-Item function:script:Read-VenueLegSpecBytesWithin { param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '') "
                "$global:FC.reads += 1; $global:FC.armed = $true; [pscustomobject]@{ state = 'OK'; bytes = [IO.File]::ReadAllBytes($Path); error = $null; identity = ''; byDeadline = $false } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $global:FC.w0.AddSeconds([double]$row[0]) } "
                "finally { Set-Item function:script:Read-VenueLegSpecBytesWithin $orig; $script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                "[pscustomobject]@{ reads = [int]$global:FC.reads; error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline } } $row; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (d, p), res in zip(rows, got):
            with self.subTest(deadline_s=float(d), pause_end_s=float(p)):
                self.assertTrue(res["timeout"], f"a room past its granted end answered: {res}")
                self.assertEqual(res["reads"], 1, res)
                self.assertEqual(res["deadline"], d - 2 <= 30, f"the stop was labelled by the end that passed later: {res}")

    def test_vpgvp1_r14_0c79a53d_a4_a_deadline_stop_seen_inside_the_parse_survives_a_wall_rollback(self) -> None:
        """adversary pass 0c79a53d A4 (major, introduced): the parse's liveness callback (-Live) answered only whether the room was live, so a deadline stop it saw
        (a forward wall step while the cap was live) lost its cause; the outer room check after it, with the wall clock stepped back, labelled the spent parse by
        the cap (chain exit 2, not 3). A stop the room labels the deadline's now stays the deadline's for the rest of the load. Swept on the load's fake clock: cap
        30 s, the caller's end 90 s after the start (2 s reserve); the first parse's liveness callback reads elapsed 29.9 s, the wall clock stepped to s seconds after
        the start, then elapsed 30.1 s, for s = 60, 87, 89, 120; after the callback the wall clock is back at 30.2 s (elapsed 30.2 s). Exact oracle: the stop is
        the deadline's exactly when 30.1 + (90 - s) - 2 <= 30 (the wall reading mapped from the elapsed reading taken after it, as the A3 label)."""
        steps = (Fraction(60), Fraction(87), Fraction(89), Fraction(120))
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($st in @(" + ", ".join(repr(float(s)) for s in steps) + ")) { "
                "$s = & $m { param($st) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null; "
                "$global:FC = @{ w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); s = [double]$st; phase = 'start'; k = 0; parses = 0; lv = $null }; "
                "$script:VenueLoadClock = @{ elapsedSec = { switch ($global:FC.phase) { 'step' { $global:FC.k += 1; if ($global:FC.k -eq 1) { 29.9 } else { 30.1 } } 'back' { 30.2 } default { 0.0 } } }; "
                "utcNow = { switch ($global:FC.phase) { 'step' { $global:FC.w0.AddSeconds($global:FC.s) } 'back' { $global:FC.w0.AddSeconds(30.2) } default { $global:FC.w0 } } } }; "
                "$global:FCo = @{ conv = ${function:ConvertTo-VenueGeneratorContract} }; "
                "Set-Item function:script:ConvertTo-VenueGeneratorContract { param([string]$Path, [AllowEmptyCollection()][byte[]]$Bytes, [scriptblock]$Live = $null) "
                "$global:FC.parses += 1; if ($global:FC.parses -gt 1 -or $null -eq $Live) { return (& $global:FCo.conv -Path $Path -Bytes $Bytes -Live $Live) }; $global:FC.lv = $Live; "
                "& $global:FCo.conv -Path $Path -Bytes $Bytes -Live { if ($global:FC.phase -ceq 'start') { $global:FC.phase = 'step'; $x = & $global:FC.lv; $global:FC.phase = 'back'; $x } else { & $global:FC.lv } } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $global:FC.w0.AddSeconds(90) } "
                "finally { Set-Item function:script:ConvertTo-VenueGeneratorContract $global:FCo.conv; $script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                "[pscustomobject]@{ parses = [int]$global:FC.parses; phase = [string]$global:FC.phase; error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline } } $st; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(steps))
        for st, res in zip(steps, got):
            with self.subTest(wall_step_s=float(st)):
                self.assertEqual(res["parses"], 1, res)
                self.assertEqual(res["phase"], "back", f"the liveness callback never ran: {res}")
                self.assertTrue(res["timeout"], f"a parse whose room ran out answered: {res}")
                by_deadline = Fraction(301, 10) + (90 - st) - 2 <= 30
                self.assertEqual(res["deadline"], by_deadline, f"the stop was labelled by the end that passed later: {res}")

    def test_vpgvp1_r14_9984f5f0_a1_a_room_spent_at_its_own_grant_is_labelled_on_the_upper_mapping(self) -> None:
        """adversary pass 9984f5f0 A1 (major, introduced): a room spent at the very judgement that granted it (no earlier grant) took its label from the granting
        mapping ($dlEnd, mapped from the elapsed reading taken BEFORE the wall reading), so a caller paused between those readings had the deadline's end mapped
        early by the whole pause and a cap stop was named the deadline's (chain exit 3, not 2). Such a stop is now the deadline's only when the cap had not passed
        at the late reading or the upper mapping ($dlUp) puts the deadline at or before the cap. Swept on the load's fake clock, on the load's FIRST room: cap 30 s,
        the caller's end D s after the start (2 s reserve) for D = 31.5, 32, 32.5, 34; the room's first elapsed reading is 0 s, then the pause ends at P = 30.6, 31,
        33 s (every later reading, wall and elapsed, at P). Exact oracle: no read starts, and the stop is the deadline's exactly when D - 2 <= 30."""
        ends = (Fraction(63, 2), Fraction(32), Fraction(65, 2), Fraction(34))
        pauses = (Fraction(153, 5), Fraction(31), Fraction(33))
        rows = [(d, p) for d in ends for p in pauses]
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({float(d)!r}, {float(p)!r})" for d, p in rows) + ")) { "
                "$s = & $m { param($row) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null; "
                "$global:FC = @{ w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); p = [double]$row[1]; k = 0; reads = 0 }; "
                "$script:VenueLoadClock = @{ elapsedSec = { $global:FC.k += 1; if ($global:FC.k -le 2) { 0.0 } else { $global:FC.p } }; "
                "utcNow = { $global:FC.w0.AddSeconds($global:FC.p) } }; "
                "$orig = ${function:Read-VenueLegSpecBytesWithin}; "
                "Set-Item function:script:Read-VenueLegSpecBytesWithin { param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '') "
                "$global:FC.reads += 1; [pscustomobject]@{ state = 'OK'; bytes = [IO.File]::ReadAllBytes($Path); error = $null; identity = ''; byDeadline = $false } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $global:FC.w0.AddSeconds([double]$row[0]) } "
                "finally { Set-Item function:script:Read-VenueLegSpecBytesWithin $orig; $script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                "[pscustomobject]@{ reads = [int]$global:FC.reads; error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline } } $row; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (d, p), res in zip(rows, got):
            with self.subTest(deadline_s=float(d), pause_end_s=float(p)):
                self.assertTrue(res["timeout"], f"a room spent at its grant answered: {res}")
                self.assertEqual(res["reads"], 0, res)
                self.assertEqual(res["deadline"], d - 2 <= 30, f"the stop was labelled by the end that passed later: {res}")

    def test_vpgvp1_r14_9984f5f0_a2_a_cap_stop_seen_inside_the_parse_is_not_relabelled_by_a_later_wall_step(self) -> None:
        """adversary pass 9984f5f0 A2 (major, introduced by r14's deadline latch): the latch kept only a DEADLINE stop, so a cap stop the parse's liveness
        callback saw (elapsed 30.1 s, wall 30.1 s, the deadline 88 s away) was relabelled the deadline's by the outer room check after the wall clock stepped
        forward (chain exit 3, not 2). The FIRST stop the room labels now keeps its label, either way (as the reader's latch). Swept on the load's fake clock: cap
        30 s, the caller's end 90 s after the start; the callback reads elapsed and wall at 30.1 s; the outer check reads elapsed 30.2 s and the wall stepped to s
        seconds after the start, s = 60, 87, 89, 120. Exact oracle: the callback's stop is the cap's (30.1 + (90 - 30.1) - 2 > 30), so every row is the cap's."""
        steps = (Fraction(60), Fraction(87), Fraction(89), Fraction(120))
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($st in @(" + ", ".join(repr(float(s)) for s in steps) + ")) { "
                "$s = & $m { param($st) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null; "
                "$global:FC = @{ w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); s = [double]$st; phase = 'start'; parses = 0; lv = $null }; "
                "$script:VenueLoadClock = @{ elapsedSec = { switch ($global:FC.phase) { 'step' { 30.1 } 'back' { 30.2 } default { 0.0 } } }; "
                "utcNow = { switch ($global:FC.phase) { 'step' { $global:FC.w0.AddSeconds(30.1) } 'back' { $global:FC.w0.AddSeconds($global:FC.s) } default { $global:FC.w0 } } } }; "
                "$global:FCo = @{ conv = ${function:ConvertTo-VenueGeneratorContract} }; "
                "Set-Item function:script:ConvertTo-VenueGeneratorContract { param([string]$Path, [AllowEmptyCollection()][byte[]]$Bytes, [scriptblock]$Live = $null) "
                "$global:FC.parses += 1; if ($global:FC.parses -gt 1 -or $null -eq $Live) { return (& $global:FCo.conv -Path $Path -Bytes $Bytes -Live $Live) }; $global:FC.lv = $Live; "
                "& $global:FCo.conv -Path $Path -Bytes $Bytes -Live { if ($global:FC.phase -ceq 'start') { $global:FC.phase = 'step'; $x = & $global:FC.lv; $global:FC.phase = 'back'; $x } else { & $global:FC.lv } } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $global:FC.w0.AddSeconds(90) } "
                "finally { Set-Item function:script:ConvertTo-VenueGeneratorContract $global:FCo.conv; $script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                "[pscustomobject]@{ parses = [int]$global:FC.parses; phase = [string]$global:FC.phase; error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline } } $st; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(steps))
        for st, res in zip(steps, got):
            with self.subTest(wall_step_s=float(st)):
                self.assertEqual(res["parses"], 1, res)
                self.assertEqual(res["phase"], "back", f"the liveness callback never ran: {res}")
                self.assertTrue(res["timeout"], f"a parse whose room ran out answered: {res}")
                self.assertFalse(Fraction(301, 10) + (90 - Fraction(301, 10)) - 2 <= 30)
                self.assertFalse(res["deadline"], f"a cap stop already seen was relabelled the deadline's by a later wall step: {res}")

    def test_vpgvp1_r15_b64c54d3_a1_a_wall_step_after_the_second_wall_reading_never_answers_live_past_the_wall_end(self) -> None:
        """adversary pass b64c54d3 A1 (major, introduced): the final judgement read wall1, monoNow, wall2, then monoLate, and judged its LIVE answer on monoLate
        but on the wall reading taken BEFORE it, so a forward wall-clock step between wall2 and monoLate (past NotAfterUtc) was never seen and ReadWithin answered
        OK after the wall end. The judgement now reads the wall clock a third time after monoLate: a live answer needs the wall end unspent at that reading too,
        and a late bracket (wall2..wall3) wider than the tight width is taken again before a live answer. Swept on the new native seam (TestWallStepTicks added to
        the wall clock once, on the caller's judgement, right after its second wall reading; TestWallStepSkip 0 = the wait's first judgement, 1 = the final
        judgement when the read is fast): the wall end D = 1000 and 4000 ms away x the step S = 0, D - 600, D + 50, D + 1000 and 60000 ms, cap 30 s, after one
        warm-up read. Exact oracle: a step at or past the wall end (S >= D) is TIMEOUT, labelled the wall end's (the cap is 30 s away); a step that ends at least
        500 ms before it (S + 500 <= D) is OK."""
        p = self.case / "r15-b64c54d3-a1.json"
        p.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rows = [(sk, d, s) for sk in (0, 1) for d in (1000, 4000) for s in (0, d - 600, d + 50, d + 1000, 60000)]
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); "
                f"$b = $null; $e = $null; $id = $null; $w = $false; [void]$T::ReadWithin('{p}', 0, 30000, [long]0, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "foreach ($row in @(" + ", ".join(f"@({sk}, {d}, {s})" for sk, d, s in rows) + ")) { "
                "$b = $null; $e = $null; $id = $null; $w = $false; $T::TestWallOffsetTicks = [long]0; $T::TestWallStepSkip = [int]$row[0]; "
                "$T::TestWallStepTicks = [long]$row[2] * [TimeSpan]::TicksPerMillisecond; $na = [DateTime]::UtcNow.AddMilliseconds([int]$row[1]).Ticks; "
                f"$rc = $T::ReadWithin('{p}', 0, 30000, $na, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "$T::TestWallStepTicks = [long]0; $T::TestWallStepSkip = 0; $T::TestWallOffsetTicks = [long]0; $o.Add(@($rc, $w)) }; "
                "ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (sk, d, s), (rc, wall) in zip(rows, got):
            with self.subTest(skip=sk, wall_end_ms=d, step_ms=s):
                if s >= d:
                    self.assertEqual(rc, 2, "a read judged after a wall step past the wall end answered OK (A1)")
                    self.assertTrue(wall, "a timeout the wall end stopped (the cap 30 s away) was labelled the cap's")
                if s + 500 <= d:
                    self.assertEqual(rc, 0, "a read whose wall step ended well before the wall end was not OK")

    def test_vpgvp1_r15_b64c54d3_a1_sibling_a_wall_step_after_the_rooms_second_wall_reading_starts_no_read_after_the_wall_end(self) -> None:
        """adversary pass b64c54d3 A1, its sibling in the load's room (class sweep): the room read el0, wall, el, wall2, elLate and granted room on elLate but on
        the wall readings taken BEFORE it, so a forward wall step between wall2 and elLate (past the caller's end) was never seen and a read was granted after the
        wall end. The room now reads the wall clock a third time after elLate, and the deadline's end is the nearest of the three mappings. Swept on the load's fake
        clock: the elapsed clock stands still, the caller's end is 10 s away (8 s of room after the 2 s reserve), and the wall clock steps forward by 0, 5, 7.9,
        8.1, 12 or 60 s right after the FIRST room's SECOND wall reading. Exact oracle: a step at or past the room (8 s) starts no read and is the deadline's
        timeout (the cap is 30 s away); a smaller one loads every file."""
        steps = (Fraction(0), Fraction(5), Fraction(79, 10), Fraction(81, 10), Fraction(12), Fraction(60))
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($step in @(" + ", ".join(repr(float(s)) for s in steps) + ")) { "
                "$s = & $m { param($step) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null; "
                "$global:FC = @{ w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); step = [double]$step; walls = 0; reads = 0 }; $global:FC.w = $global:FC.w0; "
                "$script:VenueLoadClock = @{ elapsedSec = { 0.0 }; utcNow = { $global:FC.walls += 1; $r = [datetime]$global:FC.w; "
                "if ($global:FC.walls -eq 2) { $global:FC.w = $global:FC.w0.AddSeconds($global:FC.step) }; $r } }; "
                "$orig = ${function:Read-VenueLegSpecBytesWithin}; "
                "Set-Item function:script:Read-VenueLegSpecBytesWithin { param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '') "
                "$global:FC.reads += 1; [pscustomobject]@{ state = 'OK'; bytes = [IO.File]::ReadAllBytes($Path); error = $null; identity = ''; byDeadline = $false } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $global:FC.w0.AddSeconds(10) } "
                "finally { Set-Item function:script:Read-VenueLegSpecBytesWithin $orig; $script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                "[pscustomobject]@{ reads = [int]$global:FC.reads; error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline } } $step; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(steps))
        for step, res in zip(steps, got):
            with self.subTest(step_s=float(step)):
                if step >= 10 - 2:
                    self.assertEqual(res["reads"], 0, f"a read started after the wall end the room's third reading saw: {res}")
                    self.assertTrue(res["timeout"] and res["deadline"], res)
                    self.assertTrue(res["error"].startswith("GENERATOR_READ_TIMEOUT"), res)
                else:
                    self.assertEqual(res["error"], "", res)
                    self.assertGreaterEqual(res["reads"], 1, res)

    def test_vpgvp1_r12_0d93e1bc_a2_the_cap_counts_from_entry_whatever_paused_the_entry(self) -> None:
        """adversary pass 0d93e1bc A2 (introduced): ReadWithin judged its entry with an elapsed time of 0 and built the bound (the cap's start) only AFTER that
        judgement, so a caller paused inside or after its entry judgement got the pause back: BoundSec 0.050 with a 200 ms pause opened the file and answered OK
        after about 205 ms. The bound is now built FIRST and the entry is judged on it. Swept on the native entry seam (TestEntrySamplePauseMs at TestSamplePausePoint
        0, between the first wall and the monotonic reading, and 1, after the monotonic reading): the pause 0, 200, 400 ms x the cap 50 and 150 ms (wall end 30 s
        away): a pause at least 50 ms past the cap is TIMEOUT, the cap's; an unpaused read is OK."""
        p = self.case / "r12-0d93e1bc-a2.json"
        p.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rows = [(pt, pause, cap) for pt in (0, 1) for cap in (50, 150) for pause in (0, 200, 400)]
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); "
                f"$b = $null; $e = $null; $id = $null; $w = $false; [void]$T::ReadWithin('{p}', 0, 30000, [long]0, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "foreach ($row in @(" + ", ".join(f"@({pt}, {pause}, {cap})" for pt, pause, cap in rows) + ")) { "
                "$b = $null; $e = $null; $id = $null; $w = $false; $T::TestSamplePausePoint = [int]$row[0]; $T::TestEntrySamplePauseMs = [int]$row[1]; "
                f"$rc = $T::ReadWithin('{p}', 0, [int]$row[2], [DateTime]::UtcNow.AddSeconds(30).Ticks, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "$T::TestEntrySamplePauseMs = 0; $T::TestSamplePausePoint = 0; $o.Add(@($rc, $w)) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (pt, pause, cap), (rc, wall) in zip(rows, got):
            with self.subTest(point=pt, pause_ms=pause, cap_ms=cap):
                if pause >= cap + 50:
                    self.assertEqual(rc, 2, "a read whose entry was paused past its cap answered OK (the cap started after the entry)")
                    self.assertFalse(wall, "a cap-bound timeout was labelled the wall end's")
                elif pause == 0:
                    self.assertEqual(rc, 0, "an unpaused read was not OK")

    def test_vpgvp1_r12_0d93e1bc_a5_the_label_is_the_end_that_passed_first_exact_oracle(self) -> None:
        """adversary pass 0d93e1bc A5: the label of a spent bound (VenueLegSpecNative.FirstEndIsWall) is a pure function of one snapshot: the wall end names the stop
        exactly when it is spent and it passed no later than every other SPENT end, each end's overshoot measured at the monotonic reading (the wall's from the wall
        reading just before it, in 100-ns ticks; the cap's and the monotonic end's from Stopwatch timestamps). Swept against an exact oracle (Fraction) over the
        cap's overshoot -1, 0, +1 and +5000000 timestamp units past 1 s (cap 1000 ms and 0 ms), the wall overshoot -1, 0, 1, 5000000, 5000001 ticks and none, the
        monotonic end's overshoot -1, 0, 1, 5000000 units and none, wallSpent both ways, at 10 MHz and 3 MHz: every combination (ties are the wall's)."""
        freqs = (10_000_000, 3_000_000)
        caps = (1000, 0)
        ks = (-1, 0, 1, 5_000_000)
        wos = (-1, 0, 1, 5_000_000, 5_000_001, None)
        mos = (-1, 0, 1, 5_000_000, None)
        spents = (True, False)
        now, start = 638_000_000_000_000_000, 5_000_000_000
        rows = [(f, c, k, wo, mo, sp) for f in freqs for c in caps for k in ks for wo in wos for mo in mos for sp in spents]
        ps_list = lambda xs: "@(" + ", ".join("$null" if x is None else ("$true" if x is True else ("$false" if x is False else str(x))) for x in xs) + ")"
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); "
                f"foreach ($f in {ps_list(freqs)}) {{ foreach ($c in {ps_list(caps)}) {{ foreach ($k in {ps_list(ks)}) {{ foreach ($wo in {ps_list(wos)}) {{ "
                f"foreach ($mo in {ps_list(mos)}) {{ foreach ($sp in {ps_list(spents)}) {{ "
                f"$mn = [long]{start} + [long]$f + [long]$k; $na = $(if ($null -eq $wo) {{ [long]0 }} else {{ [long]{now} - [long]$wo }}); "
                "$me = $(if ($null -eq $mo) { [long]0 } else { $mn - [long]$mo }); "
                f"$o.Add([bool]$T::FirstEndIsWall([bool]$sp, [long]$c, [long]{start}, $na, [long]{now}, $me, $mn, [long]$f)) }} }} }} }} }} }}; "
                "ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (f, c, k, wo, mo, sp), label in zip(rows, got):
            elapsed = Fraction(f + k, f)                      # seconds since the bound's start, at the monotonic reading
            cap_over = elapsed - Fraction(c, 1000)
            cap_spent = c <= 0 or cap_over >= 0
            want = sp and wo is not None
            if want and cap_spent and cap_over > Fraction(wo, 10_000_000):
                want = False
            if want and mo is not None and mo >= 0 and Fraction(mo, f) > Fraction(wo, 10_000_000):
                want = False
            with self.subTest(freq=f, cap_ms=c, cap_k=k, wall_over_ticks=wo, mono_over_units=mo, wall_spent=sp):
                self.assertEqual(label, want)

    def test_vpgvp1_r12_0d93e1bc_a6_the_room_never_maps_the_monotonic_end_from_an_older_reading(self) -> None:
        """adversary pass 0d93e1bc A6 (introduced): the load's room mapped the caller's -MonoEndTimestamp onto its elapsed clock from a timestamp read BEFORE the
        elapsed readings, so a caller paused between them (timestamp at T0+10 ms, elapsed at T0+150 ms, the end at T0+100 ms) kept the old 90 ms remainder on top of
        the newer elapsed reading, reported a live room and started the export lift past the caller's end. The end is now mapped from a timestamp read AFTER the
        last elapsed reading (a pause can only shorten the room). Swept with a real pause inside the room's first elapsed reading (the seam clock runs on a real
        Stopwatch): the pause 150, 300 ms with the end 100 ms away and 400, 600 ms with it 300 ms away: no lift, the timeout (the cap's: no deadline). Control: no
        pause with the end 5 s away: the lift runs and the load answers."""
        rows = [(150, 100), (300, 100), (400, 300), (600, 300), (0, 5000)]
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({pz}, {e})" for pz, e in rows) + ")) { "
                "$s = & $m { param($pz, $e) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null; "
                "$p = Get-VenueGeneratorContractSet -Kind export -ReadBoundSec 30; if ($p.error) { throw ('prime failed: ' + $p.error) }; $script:VenueGeneratorExportLifted = $null; "
                "$global:FC = @{ n = 0; pz = [int]$pz; consts = 0; sw = [Diagnostics.Stopwatch]::StartNew() }; "
                "$script:VenueLoadClock = @{ elapsedSec = { $global:FC.n++; if ($global:FC.n -eq 2 -and $global:FC.pz -gt 0) { [Threading.Thread]::Sleep($global:FC.pz) }; $global:FC.sw.Elapsed.TotalSeconds }; "
                "utcNow = { [DateTime]::UtcNow } }; "
                "$global:FCo = @{ const = ${function:Get-VenueConstantAstValue} }; "
                "Set-Item function:script:Get-VenueConstantAstValue { param([System.Management.Automation.Language.Ast]$Ast) $global:FC.consts++; & $global:FCo.const -Ast $Ast }; "
                "$me = [Diagnostics.Stopwatch]::GetTimestamp() + [long]([Diagnostics.Stopwatch]::Frequency * [int]$e / 1000.0); "
                "try { $r = Get-VenueGeneratorContractSet -Kind export -ReadBoundSec 30 -MonoEndTimestamp $me } "
                "finally { Set-Item function:script:Get-VenueConstantAstValue $global:FCo.const; $script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null }; "
                "[pscustomobject]@{ error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline; consts = [int]$global:FC.consts } } $row[0] $row[1]; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (pz, e), res in zip(rows, got):
            with self.subTest(pause_ms=pz, mono_end_ms=e):
                if pz >= e + 50:
                    self.assertTrue(res["timeout"], res)
                    self.assertFalse(res["deadline"], res)
                    self.assertEqual(res["consts"], 0, f"the export lift ran past the caller's monotonic end: {res}")
                else:
                    self.assertEqual(res["error"], "", res)
                    self.assertGreater(res["consts"], 0, res)

    def test_vpgvp1_r12_0d93e1bc_a4_no_decode_or_parse_starts_after_a_hash_spent_the_room(self) -> None:
        """adversary pass 0d93e1bc A4 (introduced): ConvertTo-VenueGeneratorContract hashed, decoded and parsed a generator file in one go, so a hash that ended past
        the room (started at 29.990 s of a 30 s cap) still decoded and ran Parser.ParseInput after it, and the timeout came only after the parse. The load now hands
        it the room (-Live) and the room is judged before the decode and before the parse. Swept on the load's fake clock (the first hash advances it): 0, 30.5,
        60 s under a 30 s cap with no deadline: past the room the timeout and NO file parsed (no contract came back with an AST); under it the load answers."""
        rows = (0.0, 30.5, 60.0)
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(repr(s) for s in rows) + ")) { "
                "$s = & $m { param($susp) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); "
                "$global:FC = @{ m = 0.0; w = $w0; susp = [double]$susp; hashes = 0; converts = 0; parsed = 0 }; "
                "$script:VenueLoadClock = @{ elapsedSec = { [double]$global:FC.m }; utcNow = { [datetime]$global:FC.w } }; "
                "$global:FCo = @{ parse = ${function:ConvertTo-VenueGeneratorContract}; sha = ${function:Get-VenueLegSpecSha256} }; "
                "Set-Item function:script:Get-VenueLegSpecSha256 { param([AllowEmptyCollection()][byte[]]$Bytes) $h = & $global:FCo.sha -Bytes $Bytes; "
                "if ($global:FC.hashes -eq 0) { $global:FC.m += $global:FC.susp; $global:FC.w = $global:FC.w.AddSeconds($global:FC.susp) }; $global:FC.hashes++; $h }; "
                "Set-Item function:script:ConvertTo-VenueGeneratorContract { $c = & $global:FCo.parse @args; $global:FC.converts++; if ($null -ne $c.ast) { $global:FC.parsed++ }; $c }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 } "
                "finally { Set-Item function:script:ConvertTo-VenueGeneratorContract $global:FCo.parse; Set-Item function:script:Get-VenueLegSpecSha256 $global:FCo.sha; "
                "$script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                "[pscustomobject]@{ error = [string]$r.error; timeout = [bool]$r.timeout; converts = [int]$global:FC.converts; parsed = [int]$global:FC.parsed } } $row; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for susp, res in zip(rows, got):
            with self.subTest(hash_took_s=susp):
                if susp >= 30.0:
                    self.assertTrue(res["timeout"], res)
                    self.assertTrue(res["error"].startswith("GENERATOR_READ_TIMEOUT"), res)
                    self.assertGreater(res["converts"], 0, f"the first file was not converted (the fixture missed the hash inside the conversion): {res}")
                    self.assertEqual(res["parsed"], 0, f"a file was decoded and parsed after its hash spent the room: {res}")
                else:
                    self.assertEqual(res["error"], "", res)
                    self.assertGreater(res["parsed"], 0, res)

    def test_vpgvp1_r4_p7_a7_a8_bytes_only_mode_adds_no_generator_rule_and_every_bound_kind_resolves(self) -> None:
        """r4 adversary pass 7 A7: -NoGeneratorContract (the content guard's mode for changed bytes) still ran this card's argument build and combination rules, so a spec
        changed only by generatorArgs.qualityMode 'hq' on cuda was LEG_SPEC_INVALID (DUAL_VENUE_QUALITY_MODE_CPU_ONLY) where the base answered SPEC_CHANGED_AFTER_PREFLIGHT.
        Now '' under the switch (the guard then says SPEC_CHANGED_AFTER_PREFLIGHT); the full predicate still refuses it. A8: ValidateSet binds 'ex'+U+00AD+'port' and
        'play'+U+200D+'back' (a culture compare ignores those code points) but the ordinal lookup had no entry: each bound kind now resolves to its member's contract."""
        spec = self.case / "p7-a7.json"
        spec.write_text(json.dumps({**VALID_SPEC, "generatorArgs": {"qualityMode": "hq"}}), encoding="utf-8")
        got = self.preflight(
            f"$b = [IO.File]::ReadAllBytes('{spec}'); "
            "$only = Get-VenueLegSpecRefusal -Bytes $b -Path 'x' -Backend 'cuda' -PlannedLegType 'playback' -NoGeneratorContract; "
            "$full = Get-VenueLegSpecRefusal -Bytes $b -Path 'x' -Backend 'cuda' -PlannedLegType 'playback'; "
            "$ex = @(Get-VenueGeneratorContractPaths -Kind ('ex' + [char]0x00AD + 'port')); $pb = @(Get-VenueGeneratorContractPaths -Kind ('play' + [char]0x200D + 'back')); "
            "[pscustomobject]@{ only = [string]$only.code; full = [string]$full.code; fullWhy = [string]$full.reason; ex = $ex; pb = $pb; "
            "exWant = @(Get-VenueGeneratorContractPaths -Kind export); pbWant = @(Get-VenueGeneratorContractPaths -Kind playback); "
            "dEx = (Get-VenueGeneratorContractSha256 -Kind ('ex' + [char]0x00AD + 'port')); dExWant = (Get-VenueGeneratorContractSha256 -Kind export) } | ConvertTo-Json -Compress")
        self.assertEqual(got["only"], "", got)
        self.assertEqual(got["full"], "LEG_SPEC_INVALID", got)
        self.assertIn("DUAL_VENUE_QUALITY_MODE_CPU_ONLY", got["fullWhy"], got)
        self.assertEqual((got["ex"], got["pb"]), (got["exWant"], got["pbWant"]), got)
        self.assertEqual(len(got["ex"]), 10)   # r5 (47e72337 A3; pass 3c75e363 A1): six, then the resolver, its verifier, the consent table and the venue table
        self.assertRegex(got["dEx"], r"^[0-9a-f]{64}$")
        self.assertEqual(got["dEx"], got["dExWant"])

    def test_vpgvp1_r4_a3_the_leg_locks_the_preflights_contract_list(self) -> None:
        """r3 adversary pass 6 A3: the leg hashed and held three files, while the export generator also opens the playback generator (its template), reparses
        DualVenueRunner.psm1 and embeds AttrCudaOwnerFootage.psm1 by name (and playback embeds the latter), so a dependent replaced after the preflight ran unjudged.
        Both now take ONE list (Get-VenueGeneratorContractPaths); pinned here to every file each generator names beside its own folder."""
        got = self.preflight("[pscustomobject]@{ playback = @(Get-VenueGeneratorContractPaths -Kind playback); export = @(Get-VenueGeneratorContractPaths -Kind export) } | ConvertTo-Json -Compress")
        bachelor = DV.parent / "bachelor"
        # r5 (adversary 47e72337 A3): then the owner-clip resolver, its verifier and the consent table (both kinds), and the venue table (playback)
        consent = [DV.parent.parent / "gates" / "resolve_consented_clip.py", DV.parent.parent / "gates" / "verify_consented_footage.py", DV.parent.parent / "hooks" / "mlv-never-authorized.py"]
        want = {"playback": [bachelor / "playback-attr-3-cuda-job.ps1", bachelor / "AttrCudaArtifacts.psm1", DV.parent / "gui-smoke-length-gate.ps1", bachelor / "AttrCudaOwnerFootage.psm1",
                             *consent, DV / "venues.json"],
                "export": [bachelor / "export-stage-job.ps1", bachelor / "AttrCudaArtifacts.psm1", DV.parent / "gui-smoke-length-gate.ps1", bachelor / "playback-attr-3-cuda-job.ps1",
                           bachelor / "AttrCudaOwnerFootage.psm1", DV / "DualVenueRunner.psm1", *consent, DV / "venues.json"]}
        for kind, files in want.items():
            with self.subTest(kind):
                self.assertEqual([Path(p).resolve() for p in got[kind]], [f.resolve() for f in files])
        export_gen = (bachelor / "export-stage-job.ps1").read_text(encoding="utf-8")
        for name in ("playback-attr-3-cuda-job.ps1", "AttrCudaOwnerFootage.psm1", "DualVenueRunner.psm1", "AttrCudaArtifacts.psm1", "gui-smoke-length-gate.ps1"):
            self.assertIn(name, export_gen)
        leg = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        self.assertIn("$contractPaths = @(Get-VenueGeneratorContractPaths -Kind", leg)
        self.assertIn("$lockedShas.Count -eq $contractPaths.Count", leg)

    def test_vpgvp1_r3_a5_the_batch_deadline_survives_get_variable_defaults(self) -> None:
        """r2 adversary pass 4 A5: the batch read its deadline through Get-Variable, so an in-process caller's $PSDefaultParameterValues['Get-Variable:Exclude'] = 'deadline'
        made Get-BatchNotAfterUtc answer $null (no absolute end) and Get-SpecReadBoundSec the 120 s cap: a stalled generator read held the batch past -DeadlineUtc. Both now
        read $script:deadline itself. Run on the two functions as the batch defines them (lifted with the PowerShell parser), under each default that could hide it."""
        src = DV / "Invoke-VenueLeaseBatch.ps1"
        for label, default in (("exclude", "@{ 'Get-Variable:Exclude' = 'deadline' }"), ("scope", "@{ 'Get-Variable:Scope' = 'Global' }"),
                               ("valueonly", "@{ 'Get-Variable:ValueOnly' = $false }"), ("none", "@{}")):
            script = (f"$ErrorActionPreference='Stop'; $t = $null; $e = $null; $ast = [System.Management.Automation.Language.Parser]::ParseFile('{src}', [ref]$t, [ref]$e); "
                      "foreach ($n in 'Get-BatchNotAfterUtc', 'Get-SpecReadBoundSec') { $f = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq $n }.GetNewClosure(), $true); "
                      ". ([scriptblock]::Create($f.Extent.Text)) }; "
                      f"$deadline = [DateTime]::UtcNow.AddSeconds(15); $PSDefaultParameterValues = {default}; "
                      "$na = Get-BatchNotAfterUtc; $b = Get-SpecReadBoundSec; "
                      "[pscustomobject]@{ same = ($na -is [datetime] -and $na -eq $deadline); bound = [double]$b } | ConvertTo-Json -Compress")
            r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            got = json.loads(r.stdout.strip().splitlines()[-1])
            with self.subTest(label):
                self.assertTrue(got["same"], got)
                self.assertLess(got["bound"], 13.5, got)

    def test_vpgvp1_r5_a3_the_consent_resolver_and_venue_table_are_in_the_contract(self) -> None:
        """r4 adversary pass 8 (47e72337) A3: the generators run tools/gates/resolve_consented_clip.py as a child (playback :608/:758, export :547/:566), which imports
        verify_consented_footage.py and loads tools/hooks/mlv-never-authorized.py by path, and the playback generator reads dual-venue/venues.json (:534); none was in the
        digest or the leg's held set, so a resolver gone after the preflight passed the digest and failed inside the generator. Each is now a hashed-only contract file of
        the kinds that load it: held unreadable (FileShare.None), each refuses that kind's load as GENERATOR_UNREADABLE naming it; the venue table never refuses export."""
        tools = DV.parent.parent
        files = {"resolve_consented_clip.py": (tools / "gates" / "resolve_consented_clip.py", ("playback", "export")),
                 "verify_consented_footage.py": (tools / "gates" / "verify_consented_footage.py", ("playback", "export")),
                 "mlv-never-authorized.py": (tools / "hooks" / "mlv-never-authorized.py", ("playback", "export")),
                 # r5 pass 3c75e363 A1: the export generator reads the venue table too (export-stage-job.ps1 :547/:559 run the playback template's table read)
                 "venues.json": (DV / "venues.json", ("playback", "export"))}
        for leaf, (path, kinds) in files.items():
            got = self.preflight(
                f"$h = [IO.FileStream]::new('{path}', [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None); $o = [ordered]@{{}}; "
                "try { foreach ($k in 'playback', 'export') { $m = Get-Module VenueLegSpecPreflight; "
                "$s = & $m { param($k) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; Get-VenueGeneratorContractSet -Kind $k -ReadBoundSec 30 } $k; "
                "$o[$k] = [string]$s.error } } finally { $h.Dispose() }; "
                "$o['playbackList'] = @(Get-VenueGeneratorContractPaths -Kind playback); $o['exportList'] = @(Get-VenueGeneratorContractPaths -Kind export); "
                "[pscustomobject]$o | ConvertTo-Json -Compress")
            for kind in ("playback", "export"):
                listed = [Path(p).resolve() for p in got[f"{kind}List"]]
                with self.subTest(leaf=leaf, kind=kind):
                    if kind in kinds:
                        self.assertTrue(got[kind].startswith("GENERATOR_UNREADABLE"), got)
                        self.assertIn(leaf, got[kind])
                        self.assertIn(path.resolve(), listed)
                    else:
                        self.assertEqual(got[kind], "", got)
                        self.assertNotIn(path.resolve(), listed)

    R5_A5_SWEEP_PS = r"""
param([string]$Src, [string]$Rows, [string]$Out)
$ErrorActionPreference = 'Stop'
$t = $null; $e = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Src, [ref]$t, [ref]$e)
foreach ($n in 'Get-LegSpecRefusal', 'Get-ScalarLegShapeRefusal', 'Get-BytesSha256', 'Get-SpecReadMonoEnd') {
    $f = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq $n }.GetNewClosure(), $true)
    if ($null -eq $f) { continue }   # (r6: the RED run on a tree without Get-SpecReadMonoEnd)
    . ([scriptblock]::Create($f.Extent.Text))
}
# r6 (adversary 3c75e363 A2): the fake monotonic instant the spec preflight samples before its bound; the load's absolute end must be derived from it
function Get-SpecReadTimestamp { [long]$global:FC.t0 }
# the fake clock: the spec read costs its row's time; the room now is min(120 s cap, the deadline's room less what has passed), as Get-SpecReadBoundSec computes it
function New-SpecReadClock { $o = [pscustomobject]@{}; $o | Add-Member -MemberType ScriptProperty -Name Elapsed -Value { [TimeSpan]::FromSeconds([double]$global:FC.m) }; $o }
function Get-SpecReadBoundSec { [Math]::Min(120.0, [double]$global:FC.room - [double]$global:FC.m) }
function Read-SpecBytesWithin([string]$Path, [double]$BoundSec, [int]$DelayMs = 0) {
    $global:FC.specBound = $BoundSec
    if ([double]$global:FC.read -ge $BoundSec) { $global:FC.m += [Math]::Max(0.0, $BoundSec); return [pscustomobject]@{ state = 'TIMEOUT'; bytes = $null; error = '' } }
    $global:FC.m += [double]$global:FC.read
    [pscustomobject]@{ state = 'OK'; bytes = [Text.Encoding]::UTF8.GetBytes('{}'); error = '' }
}
function Get-VenueLegSpecRefusal { param([byte[]]$Bytes, [string]$Path, [string]$Backend, [string]$PlannedLegType, $NotAfterUtc, [double]$GeneratorReadBoundSec, [long]$GeneratorMonoEndTimestamp = 0)
    $global:FC.gen = $GeneratorReadBoundSec; $global:FC.mono = $GeneratorMonoEndTimestamp; @{ code = ''; reason = ''; judged = $false; sha256 = '' } }
function Get-VenuePlannedLegType { param([string]$SpecText) 'playback' }
function Get-BatchNotAfterUtc { $null }
function Get-SpecDigestKey([string]$Path) { $Path }
function Get-DvLegSpecShapeRefusal { param($Spec) $null }
$script:SpecShapeSha256 = @{}
$Backend = 'cpu'
$res = [Collections.Generic.List[object]]::new()
foreach ($row in @(Get-Content -Raw -LiteralPath $Rows | ConvertFrom-Json)) {
    $global:FC = @{ m = 0.0; room = [double]$row.room; read = [double]$row.read; specBound = $null; gen = $null; t0 = [long]$row.t0; mono = $null }
    $code = $(if ($row.route -ceq 'plan') { (@(Get-LegSpecRefusal 'x.json' 'cpu' ([double]$row.bound)))[0] } else { [string](Get-ScalarLegShapeRefusal 'x.json' 'cpu') })
    $res.Add([pscustomobject]@{ code = [string]$code; specBound = $global:FC.specBound; gen = $global:FC.gen; mono = $global:FC.mono; freq = [Diagnostics.Stopwatch]::Frequency })
}
[IO.File]::WriteAllText($Out, (ConvertTo-Json -Depth 3 -Compress -InputObject @($res)))
"""

    def test_vpgvp1_r5_a5_the_generator_load_gets_what_is_left_of_the_spec_reads_bound(self) -> None:
        """r4 adversary pass 8 (47e72337) A5: Get-LegSpecRefusal's default branch (the -LegPlan route, no -BoundSec) and Get-ScalarLegShapeRefusal (the -LegSpec / -LegSet
        routes) gave the generator load a FRESH Get-SpecReadBoundSec after the spec read, so with the deadline far away a 110 s spec read left the load another 120 s
        instead of the 10 s left of the shared 120 s bound. The bound is now sampled ONCE and the load gets that bound less the read's elapsed time on every route.
        Swept on a fake clock: the spec read's time 0..125 s (both sides of the cap and of each room), the deadline's room 600/130/60/5 s, the explicit -BoundSec
        none/30/200 s on the plan route, against the exact oracle gen = specBound - read (no load when the read used the whole bound)."""
        rows = []
        for route in ("plan", "scalar"):
            for bound in ((-1.0, 30.0, 200.0) if route == "plan" else (-1.0,)):
                for room in (600.0, 130.0, 60.0, 5.0):
                    for read in (0.0, 0.5, 4.9, 10.0, 29.5, 59.0, 110.0, 119.5, 125.0):
                        rows.append({"route": route, "bound": bound, "room": room, "read": read, "t0": 10**12 + 7 * len(rows)})
        script = self.case / "r5-a5.ps1"
        script.write_text(self.R5_A5_SWEEP_PS, encoding="utf-8")
        rows_file = self.case / "r5-a5-rows.json"
        rows_file.write_text(json.dumps(rows), encoding="utf-8")
        out = self.case / "r5-a5-out.json"
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script), "-Src", str(DV / "Invoke-VenueLeaseBatch.ps1"), "-Rows", str(rows_file),
                            "-Out", str(out)], capture_output=True, text=True, timeout=300)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(out.read_text(encoding="utf-8-sig"))
        self.assertEqual(len(got), len(rows))
        timed_out = loaded = 0
        for row, res in zip(rows, got):
            spec_bound = row["bound"] if row["bound"] >= 0 else min(120.0, row["room"])
            with self.subTest(**row):
                self.assertAlmostEqual(res["specBound"], spec_bound, delta=1e-9)
                if row["read"] >= spec_bound:
                    timed_out += 1
                    self.assertIn("SPEC_READ_TIMEOUT", res["code"], res)
                    self.assertIsNone(res["gen"], res)
                else:
                    loaded += 1
                    self.assertAlmostEqual(res["gen"], spec_bound - row["read"], delta=1e-9, msg=res)
                    # r6 (adversary 3c75e363 A2): and the ABSOLUTE monotonic end of the same bound, from the instant sampled before it (exact integer oracle), so a
                    # pause between the remainder and the load's own clock is never handed back to the load
                    want = 1 if spec_bound <= 0 else row["t0"] + math.floor(Fraction(min(3600.0, spec_bound)) * res["freq"])
                    self.assertEqual(res["mono"], want, res)
        self.assertTrue(timed_out and loaded, (timed_out, loaded))
        batch = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        self.assertIn("'New-SpecReadClock'", batch[batch.index("$script:GuardWorkerFunctions = @("):batch.index("$script:GuardWorker = {")])

    def test_vpgvp1_r6_a2_the_generator_load_never_reads_past_the_callers_absolute_end(self) -> None:
        """adversary pass 3c75e363 A2: the lease batch handed the generator load what was left of its spec read's bound as a RELATIVE bound, which the load restarted on its
        own Stopwatch, so a caller paused between that sample and the load got the pause back. The load now also takes the caller's ABSOLUTE monotonic end
        (-MonoEndTimestamp; Get-VenueLegSpecRefusal -GeneratorMonoEndTimestamp) and reads nothing at or after it, whatever its relative bound says. Swept across the end:
        an end 100, 30, 1, 0.05 s in the past or at the call (a paused caller) is a timeout of the bound (never the deadline) with no file read, under a relative bound of
        30 s; an end 20, 60, 3599 s ahead, and none (0), loads. Real files, fresh module state per point, no sleeps."""
        offsets = (-100.0, -30.0, -1.0, -0.05, 0.0, 20.0, 60.0, 3599.0, None)
        body = ("$m = Get-Module VenueLegSpecPreflight; $f = [double][Diagnostics.Stopwatch]::Frequency; $o = [Collections.Generic.List[object]]::new(); "
                f"foreach ($x in @({', '.join('$null' if x is None else repr(x) for x in offsets)})) {{ "
                "$s = & $m { param($x, $f) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; "
                "$end = $(if ($null -eq $x) { 0L } else { [Diagnostics.Stopwatch]::GetTimestamp() + [long][Math]::Floor($x * $f) }); "
                "$r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -MonoEndTimestamp $end; "
                "[pscustomobject]@{ error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline; read = $script:VenueGeneratorFiles.Count } } $x $f; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(offsets))
        for x, res in zip(offsets, got):
            with self.subTest(offset=x):
                if x is not None and x <= 0:
                    self.assertTrue(res["timeout"], res)
                    self.assertFalse(res["deadline"], res)
                    self.assertTrue(res["error"].startswith("GENERATOR_READ_TIMEOUT"), res)
                    self.assertEqual(res["read"], 0, "a file was read at or after the caller's absolute end")
                else:
                    self.assertEqual(res["error"], "", res)
                    self.assertFalse(res["timeout"], res)
        # the same end through the shared predicate the lease batch calls: the typed GENERATOR_READ_TIMEOUT, not a deadline
        p = self.case / "judged-r6-a2.json"
        p.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rf = self.preflight("$m = Get-Module VenueLegSpecPreflight; & $m { $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                            f"$b = [IO.File]::ReadAllBytes('{p}'); Get-VenueLegSpecRefusal -Bytes $b -Path '{p}' -Backend cuda -PlannedLegType playback -GeneratorReadBoundSec 30 "
                            "-GeneratorMonoEndTimestamp ([Diagnostics.Stopwatch]::GetTimestamp() - [Diagnostics.Stopwatch]::Frequency) | Select-Object code, deadline | ConvertTo-Json -Compress")
        self.assertEqual(rf, {"code": "GENERATOR_READ_TIMEOUT", "deadline": False})

    def test_vpgvp1_r6_a4_a_read_the_wall_clock_end_stopped_is_the_deadlines_timeout(self) -> None:
        """adversary pass 3c75e363 A4: a generator read stopped by the caller's wall-clock end after the wall clock stepped FORWARD (after the room was sampled) was labelled
        by the pre-read room, the cap's (chain exit 2), not the deadline's (exit 3). The reader now says which end stopped it and the load labels the timeout by that end.
        The step is the load's clock seam ($script:VenueLoadClock: the room's wall is the pre-step wall, an hour behind the real one the reader uses). Swept: the caller's
        end 60, 5, 0 s before and 1, 1.5 s after the real now (inside its 2 s reserve) is a deadline timeout with no file read; 60 and 600 s after loads. Control rows
        with no step (the room's wall = the real one): the same ends are the deadline's before any read, as before; and with the end far away the cap still loads."""
        offsets = (-60.0, -5.0, 0.0, 1.0, 1.5, 60.0, 600.0)
        rows = [(d, step) for step in (3600.0, 0.0) for d in offsets]
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({d!r}, {s!r})" for d, s in rows) + ")) { "
                "$s = & $m { param($d, $step) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $now = [DateTime]::UtcNow; "
                "$global:FC = @{ w = $now.AddSeconds(-$step) }; $script:VenueLoadClock = @{ elapsedSec = { 0.0 }; utcNow = { [datetime]$global:FC.w } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $now.AddSeconds($d) } finally { $script:VenueLoadClock = $null }; "
                "[pscustomobject]@{ error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline; read = $script:VenueGeneratorFiles.Count } } $row[0] $row[1]; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (d, step), res in zip(rows, got):
            with self.subTest(end=d, step=step):
                if d < 2.0:
                    self.assertTrue(res["timeout"], res)
                    self.assertTrue(res["deadline"], f"a read the wall-clock end stopped was labelled by the cap: {res}")
                    self.assertIn("before the caller's deadline", res["error"])
                    self.assertEqual(res["read"], 0, res)
                else:
                    self.assertEqual(res["error"], "", res)
        native = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        # (r11, 48f3d56a A5: the entry's ONE judgement labels its TIMEOUT; r12, 0d93e1bc A2/A5: on the bound built at entry, by its bracketed snapshot's first end)
        self.assertIn("if (b.EntryLeftMs(out entryWall) <= 0) {\n            byWall = entryWall; return 2;", native)

    def test_vpgvp1_r6_ea5dccb5_a3_a_failed_read_the_caller_resumed_from_past_its_room_is_a_timeout(self) -> None:
        """adversary pass ea5dccb5 A3: a generator read that FAILED (a sharing violation) at once, whose caller was suspended after the return and resumed past its room,
        was answered GENERATOR_UNREADABLE (chain exit 2) after the caller's deadline instead of the timeout. A failed read is now judged after the clock, as a lift is.
        Swept on the load's fake clock: the suspension 0, 10, 29.9, 30.5, 31, 60 s under a 30 s cap with no deadline, and 0, 5, 9.9, 10.5, 11 s under a cap of 30 s
        with the caller's end 12 s away (10 s of room after its 2 s reserve): under the room the refusal stands; at or past it the timeout, deadline when the end was nearer."""
        rows = [(s, None) for s in (0.0, 10.0, 29.9, 30.5, 31.0, 60.0)] + [(s, 12.0) for s in (0.0, 5.0, 9.9, 10.5, 11.0)]
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({s!r}, {'$null' if na is None else repr(na)})" for s, na in rows) + ")) { "
                "$s = & $m { param($susp, $na) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); "
                "$global:FC = @{ m = 0.0; w = $w0; susp = [double]$susp }; $script:VenueLoadClock = @{ elapsedSec = { [double]$global:FC.m }; utcNow = { [datetime]$global:FC.w } }; "
                "$orig = ${function:Read-VenueLegSpecBytesWithin}; "
                "Set-Item function:script:Read-VenueLegSpecBytesWithin { param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '') "
                "$global:FC.m += $global:FC.susp; $global:FC.w = $global:FC.w.AddSeconds($global:FC.susp); "
                "[pscustomobject]@{ state = 'FAILED'; bytes = $null; error = 'The process cannot access the file (sweep)'; identity = ''; byDeadline = $false } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $(if ($null -eq $na) { $null } else { $w0.AddSeconds([double]$na) }) } "
                "finally { Set-Item function:script:Read-VenueLegSpecBytesWithin $orig; $script:VenueLoadClock = $null }; "
                "[pscustomobject]@{ error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline } } $row[0] $row[1]; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (susp, na), res in zip(rows, got):
            room = 30.0 if na is None else min(30.0, na - 2.0)
            with self.subTest(suspended=susp, end=na):
                if susp >= room:
                    self.assertTrue(res["timeout"], res)
                    self.assertEqual(res["deadline"], na is not None, res)
                    self.assertTrue(res["error"].startswith("GENERATOR_READ_TIMEOUT"), res)
                else:
                    self.assertFalse(res["timeout"], res)
                    self.assertTrue(res["error"].startswith("GENERATOR_UNREADABLE"), res)

    def test_vpgvp1_r7_51bb0120_a3_no_room_ends_later_than_one_already_granted(self) -> None:
        """adversary pass 51bb0120 A3 (lineage ea5dccb5 A3): a read granted a deadline-bound room (cap 30 s, the caller's end 12 s away: 10 s after its 2 s reserve), whose
        caller was suspended and whose wall clock was stepped BACK during the suspension, was re-judged on the stepped wall clock: 57 s of room appeared and a failed read
        was GENERATOR_UNREADABLE (chain exit 2), a slow healthy one was kept, instead of the deadline's timeout. Expiry is now sticky on the load's monotonic clock: a room
        that ran out is never revived by the wall clock (a live room still is: test_vpgvp1_r3_a4_a8's step-back rows). Swept on the load's fake clock: the suspension
        0, 5, 9.9, 10, 10.5, 13, 29.9, 31 s x the wall step back 0, 60, 3600 s x
        a read that FAILS and one that answers (the post-parse sibling, psm1 :767), plus no deadline (cap 30 s only). Exact oracle: suspension >= room is the timeout,
        labelled the deadline's when the caller's end was the nearer one; under it, the refusal (FAILED) or a load (OK)."""
        rows = [(s, back, mode, na) for mode in ("FAILED", "OK") for na in (12.0, None) for back in (0.0, 60.0, 3600.0)
                for s in (0.0, 5.0, 9.9, 10.0, 10.5, 13.0, 29.9, 31.0)]
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({s!r}, {b!r}, '{mode}', {'$null' if na is None else repr(na)})" for s, b, mode, na in rows) + ")) { "
                "$s = & $m { param($susp, $back, $mode, $na) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); "
                "$global:FC = @{ m = 0.0; w = $w0; susp = [double]$susp; back = [double]$back; mode = $mode; done = $false }; "
                "$script:VenueLoadClock = @{ elapsedSec = { [double]$global:FC.m }; utcNow = { [datetime]$global:FC.w } }; "
                "$orig = ${function:Read-VenueLegSpecBytesWithin}; "
                "Set-Item function:script:Read-VenueLegSpecBytesWithin { param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '') "
                "if (-not $global:FC.done) { $global:FC.done = $true; $global:FC.m += $global:FC.susp; $global:FC.w = $global:FC.w.AddSeconds($global:FC.susp - $global:FC.back) }; "
                "if ($global:FC.mode -ceq 'FAILED') { [pscustomobject]@{ state = 'FAILED'; bytes = $null; error = 'The process cannot access the file (r7 sweep)'; identity = ''; byDeadline = $false } } "
                "else { [pscustomobject]@{ state = 'OK'; bytes = [IO.File]::ReadAllBytes($Path); error = $null; identity = ''; byDeadline = $false } } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $(if ($null -eq $na) { $null } else { $w0.AddSeconds([double]$na) }) } "
                "finally { Set-Item function:script:Read-VenueLegSpecBytesWithin $orig; $script:VenueLoadClock = $null }; "
                "[pscustomobject]@{ error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline } } $row[0] $row[1] $row[2] $row[3]; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (susp, back, mode, na), res in zip(rows, got):
            room = Fraction(30) if na is None else min(Fraction(30), Fraction(na) - 2)
            with self.subTest(suspended=susp, back=back, mode=mode, end=na):
                if Fraction(susp) >= room:
                    self.assertTrue(res["timeout"], f"a {mode} read resumed past its granted room was not a timeout: {res}")
                    self.assertEqual(res["deadline"], na is not None, res)
                    self.assertTrue(res["error"].startswith("GENERATOR_READ_TIMEOUT"), res)
                elif mode == "FAILED":
                    self.assertFalse(res["timeout"], res)
                    self.assertTrue(res["error"].startswith("GENERATOR_UNREADABLE"), res)
                else:
                    self.assertEqual(res["error"], "", res)
                    self.assertFalse(res["timeout"], res)

    def test_vpgvp1_r8_b1654656_a1_a_room_sampled_across_a_suspension_stays_out(self) -> None:
        """adversary pass b1654656 A1: the room read the monotonic clock, THEN the wall clock. A caller suspended between the two (monotonic 9 s, the granted deadline-bound
        room ending at 10 s), whose wall clock was stepped back while it slept and who resumed at 11 s, judged expiry on the 9 s reading (not expired) and the room on the
        stepped wall clock: a cap room to 30 s was granted after the deadline room had run out, and the load read on. The room now reads the monotonic clock again AFTER the
        wall clock and judges expiry on that reading; a fresh room is mapped from the EARLIER reading, so it never ends later than the wall end it was read from.
        Swept on the load's fake clock (cap 30 s, the caller's end 12 s away: 10 s of room after its 2 s reserve; the first read takes 9 s): the monotonic reading the
        suspension resumes at 9.2, 9.5, 9.8, 10, 10.5, 11, 13, 29.9, 31 s x the wall step back 0, 60, 3600 s, plus no deadline (cap only). Exact oracle (Fraction):
        resumed at or past the room granted before, or at or past the fresh room mapped from 9 s, is the deadline's timeout; under both, a load."""
        rows = [(m1, back, na) for na in (12.0, None) for back in (0.0, 60.0, 3600.0) for m1 in (9.2, 9.5, 9.8, 10.0, 10.5, 11.0, 13.0, 29.9, 31.0)]
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({m1!r}, {b!r}, {'$null' if na is None else repr(na)})" for m1, b, na in rows) + ")) { "
                "$s = & $m { param($m1, $back, $na) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; "
                "$global:FC = @{ m = 0.0; w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); m1 = [double]$m1; back = [double]$back; reads = 0; walls = 0 }; "
                "$global:FC.w = $global:FC.w0; "
                # the room after the first read: its wall reading is where the caller slept (monotonic to m1, the wall clock stepped back by `back`)
                "$script:VenueLoadClock = @{ elapsedSec = { [double]$global:FC.m }; utcNow = { $global:FC.walls += 1; "
                # r13 (adversary 2d0dc447 A3): a room reads the wall clock twice when the caller has an end (once with none), so the post-read room's FIRST wall
                # reading is call 3 with an end and call 2 without one
                # r15 (adversary b64c54d3 A1 sibling): three times with an end (the third after $elLate), so that reading is call 4 with an end
                "if ($global:FC.walls -eq $(if ($null -ne $na) { 4 } else { 2 })) { $global:FC.m = $global:FC.m1; $global:FC.w = $global:FC.w0.AddSeconds($global:FC.m1 - $global:FC.back) }; [datetime]$global:FC.w } }; "
                "$orig = ${function:Read-VenueLegSpecBytesWithin}; "
                "Set-Item function:script:Read-VenueLegSpecBytesWithin { param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '') "
                "$global:FC.reads += 1; if ($global:FC.reads -eq 1) { $global:FC.m = 9.0; $global:FC.w = $global:FC.w0.AddSeconds(9.0) }; "
                "[pscustomobject]@{ state = 'OK'; bytes = [IO.File]::ReadAllBytes($Path); error = $null; identity = ''; byDeadline = $false } }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $(if ($null -eq $na) { $null } else { $global:FC.w0.AddSeconds([double]$na) }) } "
                "finally { Set-Item function:script:Read-VenueLegSpecBytesWithin $orig; $script:VenueLoadClock = $null }; "
                "[pscustomobject]@{ error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline } } $row[0] $row[1] $row[2]; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (m1, back, na), res in zip(rows, got):
            m1f = Fraction(m1)
            if na is None:
                out = m1f >= 30
            else:
                prev_end = min(Fraction(30), Fraction(na) - 2)                     # granted at monotonic 0
                fresh_end = min(Fraction(30), 9 + (Fraction(na) - 2 - (m1f - Fraction(back))))   # the wall read at m1, mapped from the 9 s reading
                out = m1f >= prev_end or m1f >= fresh_end
            with self.subTest(resumed=m1, back=back, end=na):
                if out:
                    self.assertTrue(res["timeout"], f"a room that ran out was granted again: {res}")
                    self.assertEqual(res["deadline"], na is not None, res)
                    self.assertTrue(res["error"].startswith("GENERATOR_READ_TIMEOUT"), res)
                else:
                    self.assertEqual(res["error"], "", res)
                    self.assertFalse(res["timeout"], res)

    def test_vpgvp1_r8_b1654656_a4_7a343f58_a5_the_native_bound_judges_exact_remainders_under_its_lock(self) -> None:
        """adversary pass b1654656 A4: Bound.LeftMs truncated a positive sub-millisecond wall remainder to 0 and recorded the wall end as the one that stopped the read, so
        a cap-bound timeout (monotonic end 30000.0 ms, wall end 30000.2 ms, sampled at 29999.6 ms) became the deadline's (chain exit 3, not 2). 7a343f58 A5: Over() read
        the wall clock OUTSIDE the latch, so a waiter's later Expire(false) could win over the worker's earlier wall reading. The judgement is now ONE pure function of the
        three readings (VenueLegSpecNative.BoundLeftMs): over exactly when a remainder is <= 0, the wall end recorded exactly when ITS remainder is <= 0 (raw ticks, never
        truncated), and a live remainder rounds UP (never 0). Swept with an exact oracle (Fraction, ceiling) over the cap remainder -2..1000 ms, the wall remainder
        -20000..20000 ticks and none, the monotonic remainder -5000..10001 ticks and none (Stopwatch frequency 10 MHz and 3 MHz): every combination. Structural rows: Over()
        and WaitFor read the clocks and latch inside lock (gate), through that one function."""
        cap = 30000
        caps = (-2, -1, 0, 1, 2, 1000)
        walls = (-20000, -6000, -1, 0, 1, 2000, 6000, 10000, 20000, None)
        monos = (-5000, -1, 0, 1, 4000, 10000, 10001, None)
        freqs = (10_000_000, 3_000_000)
        now, mono0 = 638_000_000_000_000_000, 5_000_000_000
        rows = [(rc, rw, rm, f) for f in freqs for rc in caps for rw in walls for rm in monos]
        # the axes go to pwsh and the rows are built there in the same order (an inlined row list passed the Windows command-line limit)
        ps_list = lambda xs: "@(" + ", ".join("$null" if x is None else str(x) for x in xs) + ")"
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); "
                f"foreach ($f in {ps_list(freqs)}) {{ foreach ($rc in {ps_list(caps)}) {{ foreach ($rw in {ps_list(walls)}) {{ foreach ($rm in {ps_list(monos)}) {{ "
                f"$na = $(if ($null -eq $rw) {{ [long]0 }} else {{ [long]{now} + [long]$rw }}); $me = $(if ($null -eq $rm) {{ [long]0 }} else {{ [long]{mono0} + [long]$rm }}); "
                f"$w = $false; $l = $T::BoundLeftMs([long]{cap}, [long]({cap} - [long]$rc), $na, [long]{now}, $me, [long]{mono0}, [long]$f, [ref]$w); "
                "$o.Add(@($l, $w)) } } } }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (rc, rw, rm, f), (left, wall) in zip(rows, got):
            wall_over = rw is not None and rw <= 0
            over = rc <= 0 or wall_over or (rm is not None and rm <= 0)
            with self.subTest(cap_left_ms=rc, wall_left_ticks=rw, mono_left_ticks=rm, freq=f):
                self.assertEqual(wall, wall_over, "the wall end was recorded for a remainder that was not spent" if wall else "a spent wall end was not recorded")
                if over:
                    self.assertEqual(left, 0)
                else:
                    want = Fraction(rc)
                    if rw is not None:
                        want = min(want, Fraction(-(-rw // 10000)))
                    if rm is not None:
                        want = min(want, Fraction(-(-(rm * 1000) // f)))
                    self.assertEqual(left, want)
                    self.assertGreaterEqual(left, 1, "a live bound answered no time left")
        # A4's input exactly: cap remainder 1 ms (29999 of 30000 elapsed), monotonic 0.4 ms (4000 ticks at 10 MHz), wall 0.6 ms (6000 ticks): live, not the wall's
        rc, rw, rm = 1, 6000, 4000
        self.assertEqual(got[rows.index((rc, rw, rm, 10_000_000))], [1, False])
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        native = re.sub(r"//[^\n]*", "", text[text.index("$venueLegSpecNativeSource = @'"):text.index("'@")])
        bound = native[native.index("sealed class Bound {"):native.index("static string HandleKey(")]
        # (d91632bc A1, same round: the gate is taken by Monitor.TryEnter for at most one wait slice, in JudgeAndLatch, which Over() and WaitFor both go through)
        over = bound[bound.index("int JudgeAndLatch() {"):bound.index("public void Check(")]
        self.assertRegex(over, r"^int JudgeAndLatch\(\) \{\s*bool wall;\s*int left;\s*if \(System\.Threading\.Monitor\.TryEnter\(gate\)\) \{\s*try \{\s*"
                               r"if \(Latched\(\)\) \{ return 0; \}\s*left = Judge\(out wall\);", "the judgement reads a clock outside the latch")
        self.assertNotIn("Past(", over)
        wait_for = bound[bound.index("public bool WaitFor("):]
        self.assertIn("int left = JudgeAndLatch();", wait_for)
        self.assertNotIn("TicksPerMillisecond;", bound, "a truncating division of the wall remainder remains")

    def test_vpgvp1_r8_f8a4916f_a1_a2_no_gate_wait_and_no_revival_after_a_give_up(self) -> None:
        """adversary pass f8a4916f A1: the judge waited up to one more 50 ms slice for the gate AFTER a 50 ms task slice, so a waiter answered about 98 ms after an end.
        A2: a worker paused inside its judgement (holding the gate) resumed after its caller had given up without the gate, checked only `expired`, read a wall clock
        stepped back (both ends live again) and opened the file after its caller returned TIMEOUT. Structural rows (neither interleaving can be scheduled from a test: the
        first needs a wall-clock step inside a slice, the second a step back while the worker is paused): the gate is only TRIED (no wait: a judge that cannot take it at
        once judges on its own reading); inside the gate a give-up is checked before AND after the judgement, so a judgement that ran while its caller gave up is never
        live again and never relabels the give-up."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        native = re.sub(r"//[^\n]*", "", text[text.index("$venueLegSpecNativeSource = @'"):text.index("'@")])
        bound = native[native.index("sealed class Bound {"):native.index("static string HandleKey(")]
        latch = bound[bound.index("int JudgeAndLatch() {"):bound.index("public bool Over() {")]
        self.assertIn("System.Threading.Monitor.TryEnter(gate)", latch)
        self.assertNotRegex(bound, r"TryEnter\(gate,", "a judge still waits for the gate")
        # (r10, 48f3d56a A1: both give-up checks read Latched(), the latch as well as the flags)
        self.assertRegex(latch, r"TryEnter\(gate\)\) \{\s*try \{\s*if \(Latched\(\)\) \{ return 0; \}\s*left = Judge\(out wall\);\s*"
                                r"if \(Latched\(\)\) \{ return 0; \}\s*if \(left <= 0\) \{ Latch\(wall\); expired = true; \}")

    def test_vpgvp1_r8_d91632bc_a1_a_worker_paused_inside_the_gate_never_holds_the_caller(self) -> None:
        """adversary pass d91632bc A1 (introduced by r8's lock): WaitFor took the gate with an unbounded lock, so a worker paused INSIDE its judgement (holding the gate)
        held the caller past both ends (bound 50 ms, wall end 3 s away, the worker paused 3.1 s). The gate is now taken for at most one wait slice; a caller that cannot
        take it judges on its own reading and gives up without it, and the worker sees that give-up (sticky). The pause is the native offline seam TestJudgePauseMs (one
        pause, on the pool thread, inside the gate; 0 in production). Swept: the pause 0, 300, 1500, 3100 ms x the bound 50 and 200 ms (wall end 3 s away): the read
        answers within its bound plus two 50 ms slices plus 400 ms of process slack, and a pause past the bound is TIMEOUT, labelled the cap's (the wall end never passed)."""
        p = self.case / "r8-d91632bc-a1.json"
        p.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rows = [(pause, bound) for bound in (50, 200) for pause in (0, 300, 1500, 3100)]
        body = ("$o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({pause}, {bound})" for pause, bound in rows) + ")) { "
                "$b = $null; $e = $null; $id = $null; $w = $false; (Get-VenueLegSpecNativeType)::TestJudgePauseMs = [int]$row[0]; "
                "$sw = [Diagnostics.Stopwatch]::StartNew(); "
                f"$rc = (Get-VenueLegSpecNativeType)::ReadWithin('{p}', 0, [int]$row[1], [DateTime]::UtcNow.AddSeconds(3).Ticks, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "$ms = $sw.Elapsed.TotalMilliseconds; (Get-VenueLegSpecNativeType)::TestJudgePauseMs = 0; [Threading.Thread]::Sleep(3200); "
                "$o.Add(@($rc, $ms, $w)) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (pause, bound), (rc, ms, wall) in zip(rows, got):
            with self.subTest(pause_ms=pause, bound_ms=bound):
                self.assertLess(ms, bound + 2 * 50 + 400, f"the caller was held {ms:.0f} ms by a worker paused inside the gate")
                if pause >= bound + 100:
                    self.assertEqual(rc, 2, "a read whose worker was paused past the bound was not a timeout")
                    self.assertFalse(wall, "a cap-bound timeout was labelled the wall end's")

    def test_vpgvp1_r9_1da91301_a1_a_worker_paused_after_its_last_give_up_check_opens_nothing(self) -> None:
        """adversary pass 1da91301 A1 (introduced): a worker that passed the give-up check after its judgement (JudgeAndLatch's `if (abandoned)`), then was descheduled
        until its caller had given up and returned TIMEOUT, still answered its saved live remainder, passed Check and OPENED the spec. A live judgement is now answered
        only when no end was latched meanwhile (Over() reads the sticky give-up again after the judgement returns), so that worker opens nothing. The pause is the native
        offline seam TestAfterJudgePauseMs (one pause on the pool thread, after the last give-up check, before the answer; 0 in production) and TestSpecOpens counts the
        worker's opens. Swept: the pause 0, 150, 400, 900 ms x the bound 50 and 200 ms (wall end 10 s away, as the adversary's input): the caller answers within its bound
        plus two 50 ms slices plus 400 ms of process slack; a pause at least 150 ms past the bound is TIMEOUT (the cap's) with NO open; no pause reads the file once."""
        p = self.case / "r9-1da91301-a1.json"
        p.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rows = [(pause, bound) for bound in (50, 200) for pause in (0, 150, 400, 900)]
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({pause}, {bound})" for pause, bound in rows) + ")) { "
                "$b = $null; $e = $null; $id = $null; $w = $false; $T::TestSpecOpens = 0; $T::TestAfterJudgePauseMs = [int]$row[0]; "
                "$sw = [Diagnostics.Stopwatch]::StartNew(); "
                f"$rc = $T::ReadWithin('{p}', 0, [int]$row[1], [DateTime]::UtcNow.AddSeconds(10).Ticks, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "$ms = $sw.Elapsed.TotalMilliseconds; $T::TestAfterJudgePauseMs = 0; [Threading.Thread]::Sleep([int]$row[0] + 400); "
                "$o.Add(@($rc, $ms, $w, $T::TestSpecOpens)) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (pause, bound), (rc, ms, wall, opens) in zip(rows, got):
            with self.subTest(pause_ms=pause, bound_ms=bound):
                self.assertLess(ms, bound + 2 * 50 + 400, f"the caller was held {ms:.0f} ms by a worker paused after its judgement")
                if pause >= bound + 150:
                    self.assertEqual(rc, 2, "a read whose worker was paused past the bound was not a timeout")
                    self.assertFalse(wall, "a cap-bound timeout was labelled the wall end's")
                    self.assertEqual(opens, 0, "the worker opened the spec after its caller had given up and returned TIMEOUT")
                elif pause == 0:
                    self.assertEqual((rc, opens), (0, 1), "an unpaused read did not read the file once")

    def test_vpgvp1_r10_48f3d56a_a1_a_worker_resumed_between_a_give_ups_latch_and_its_flag_opens_nothing(self) -> None:
        """adversary pass 48f3d56a A1 (introduced by r10's latch): the caller's gate-miss give-up published its latch (first) by compare-and-swap BEFORE it wrote
        `abandoned`, and the worker's re-read after a live judgement (Latched()) read only the two flags, so a worker resumed between the latch and the flag opened the spec
        after the end was latched. Latched() now reads the latch itself. Seams (0 in production): TestAfterJudgePauseMs holds the worker after its live judgement (inside the
        gate, so the caller misses it), TestAfterLatchPauseMs holds the caller between its latch and its flag. Swept on the bound 50 ms (wall end 10 s away): the worker
        pause 100, 200, 300 ms x the caller pause 400, 700 ms (every worker pause ends inside the caller's window): TIMEOUT (the cap's) with NO open; the unpaused control
        reads the file once."""
        p = self.case / "r10-48f3d56a-a1.json"
        p.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rows = [(w, c) for c in (400, 700) for w in (100, 200, 300)] + [(0, 0)]
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({w}, {c})" for w, c in rows) + ")) { "
                "$b = $null; $e = $null; $id = $null; $w = $false; $T::TestSpecOpens = 0; $T::TestAfterJudgePauseMs = [int]$row[0]; $T::TestAfterLatchPauseMs = [int]$row[1]; "
                f"$rc = $T::ReadWithin('{p}', 0, 50, [DateTime]::UtcNow.AddSeconds(10).Ticks, [long]0, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "$T::TestAfterJudgePauseMs = 0; $T::TestAfterLatchPauseMs = 0; [Threading.Thread]::Sleep(500); "
                "$o.Add(@($rc, $w, $T::TestSpecOpens)) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (wp, cp), (rc, wall, opens) in zip(rows, got):
            with self.subTest(worker_pause_ms=wp, caller_pause_ms=cp):
                if cp:
                    self.assertEqual(rc, 2, "a read whose caller gave up was not a timeout")
                    self.assertFalse(wall, "a cap-bound timeout was labelled the wall end's")
                    self.assertEqual(opens, 0, "the worker opened the spec after its caller had latched the end")
                else:
                    self.assertEqual((rc, opens), (0, 1), "an unpaused read did not read the file once")

    def test_vpgvp1_r11_48f3d56a_a5_an_entry_timeout_the_wall_end_stopped_is_labelled_the_wall_ends(self) -> None:
        """adversary pass 48f3d56a A5 (introduced): ReadWithin's entry judged the wall end first and the monotonic end second, so a caller descheduled between the two
        (the wall end passed meanwhile) returned the early TIMEOUT with byWall=false from the stale wall sample, and the generator load reported the cap (chain exit 2)
        instead of the deadline (exit 3). The entry now takes ONE reading of each clock, the wall clock LAST, judged by BoundLeftMs. The pause is the native offline seam
        TestEntrySamplePauseMs (one pause on the caller's thread between the entry's two clock samples; 0 in production). Swept: the pause 0, 300, 600 ms x (wall end
        100 ms, monotonic end 150 ms) and (wall end 200 ms, monotonic end 250 ms), cap 30 s: a pause past both ends is TIMEOUT labelled the wall end's. Controls, pause
        300 ms: the wall end 10 s away (only the monotonic end passed: labelled NOT the wall's), and the monotonic end 10 s away (the wall's)."""
        p = self.case / "r11-48f3d56a-a5.json"
        p.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        rows = [(pause, wall_ms, wall_ms + 50) for wall_ms in (100, 200) for pause in (0, 300, 600)] + [(300, 10000, 150), (300, 100, 10000)]
        body = ("$T = Get-VenueLegSpecNativeType; $o = [Collections.Generic.List[object]]::new(); $f = [Diagnostics.Stopwatch]::Frequency; "
                "foreach ($row in @(" + ", ".join(f"@({pause}, {wall}, {mono})" for pause, wall, mono in rows) + ")) { "
                "$b = $null; $e = $null; $id = $null; $w = $false; $T::TestEntrySamplePauseMs = [int]$row[0]; "
                "$na = [DateTime]::UtcNow.AddMilliseconds([int]$row[1]).Ticks; $me = [Diagnostics.Stopwatch]::GetTimestamp() + [long]($f * [int]$row[2] / 1000.0); "
                f"$rc = $T::ReadWithin('{p}', 0, 30000, $na, $me, [ref]$b, [ref]$e, [ref]$id, [ref]$w); "
                "$T::TestEntrySamplePauseMs = 0; $o.Add(@($rc, $w)) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (pause, wall_ms, mono_ms), (rc, wall) in zip(rows, got):
            with self.subTest(pause_ms=pause, wall_end_ms=wall_ms, mono_end_ms=mono_ms):
                if pause >= min(wall_ms, mono_ms) + 100:
                    self.assertEqual(rc, 2, "a read whose caller was paused past an end was not a timeout")
                    if wall_ms <= pause - 100:
                        self.assertTrue(wall, "a TIMEOUT the wall end stopped was labelled by the stale wall sample (the cap's)")
                    else:
                        self.assertFalse(wall, "a TIMEOUT only the monotonic end stopped was labelled the wall end's")

    def test_vpgvp1_r11_48f3d56a_a6_no_parse_or_hash_starts_after_the_room_is_spent(self) -> None:
        """adversary pass 48f3d56a A6 (introduced; lineage e18544ba A5): a cold load whose caller was suspended after a read answered OK parsed and hashed that file
        with its room already spent, and caught it only after the work (the late room check). The room is now judged BEFORE the parse or hash of every file read. Swept
        on the load's fake clock (the first read advances it by the suspension): 0, 20, 30.5, 60 s under a 30 s cap with no deadline, and 0, 5, 10.5, 11 s with the
        caller's end 12 s away (10 s of room after its 2 s reserve): at or past the room the timeout (deadline when that end was nearer) with NO parse or hash; under it
        the load answers."""
        rows = [(s, None) for s in (0.0, 20.0, 30.5, 60.0)] + [(s, 12.0) for s in (0.0, 5.0, 10.5, 11.0)]
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@({s!r}, {'$null' if na is None else repr(na)})" for s, na in rows) + ")) { "
                "$s = & $m { param($susp, $na) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $w0 = [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); "
                "$global:FC = @{ m = 0.0; w = $w0; susp = [double]$susp; reads = 0; work = 0 }; $script:VenueLoadClock = @{ elapsedSec = { [double]$global:FC.m }; utcNow = { [datetime]$global:FC.w } }; "
                "$global:FCo = @{ read = ${function:Read-VenueLegSpecBytesWithin}; parse = ${function:ConvertTo-VenueGeneratorContract}; sha = ${function:Get-VenueLegSpecSha256} }; "
                "Set-Item function:script:Read-VenueLegSpecBytesWithin { param([string]$Path, [double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '') "
                "$res = & $global:FCo.read -Path $Path -BoundSec 30 -MonoEndTimestamp 0; "
                "if ($global:FC.reads -eq 0) { $global:FC.m += $global:FC.susp; $global:FC.w = $global:FC.w.AddSeconds($global:FC.susp) }; $global:FC.reads++; $res }; "
                "Set-Item function:script:ConvertTo-VenueGeneratorContract { param([string]$Path, [AllowEmptyCollection()][byte[]]$Bytes) $global:FC.work++; & $global:FCo.parse -Path $Path -Bytes $Bytes }; "
                "Set-Item function:script:Get-VenueLegSpecSha256 { param([AllowEmptyCollection()][byte[]]$Bytes) $global:FC.work++; & $global:FCo.sha -Bytes $Bytes }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind playback -ReadBoundSec 30 -NotAfterUtc $(if ($null -eq $na) { $null } else { $w0.AddSeconds([double]$na) }) } "
                "finally { Set-Item function:script:Read-VenueLegSpecBytesWithin $global:FCo.read; Set-Item function:script:ConvertTo-VenueGeneratorContract $global:FCo.parse; "
                "Set-Item function:script:Get-VenueLegSpecSha256 $global:FCo.sha; $script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                "[pscustomobject]@{ error = [string]$r.error; timeout = [bool]$r.timeout; deadline = [bool]$r.deadline; work = [int]$global:FC.work } } $row[0] $row[1]; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (susp, na), res in zip(rows, got):
            room = 30.0 if na is None else min(30.0, na - 2.0)
            with self.subTest(suspended=susp, end=na):
                if susp >= room:
                    self.assertTrue(res["timeout"], res)
                    self.assertEqual(res["deadline"], na is not None, res)
                    self.assertTrue(res["error"].startswith("GENERATOR_READ_TIMEOUT"), res)
                    self.assertEqual(res["work"], 0, f"a file was parsed or hashed after the room was spent: {res}")
                else:
                    self.assertEqual(res["error"], "", res)
                    self.assertGreater(res["work"], 0, res)

    def test_vpgvp1_r11_48f3d56a_a6_no_lift_starts_after_the_room_is_spent(self) -> None:
        """adversary pass 48f3d56a A6, its lift variant (introduced): with every file kept and a lift NOT kept (the shared lift for playback; the export budget's lift
        for export), a caller suspended before the lift, or a call with -ReadBoundSec 0, lifted the length gate's or the module's constants with its room already spent.
        The room is now judged before each lift. Swept on the load's fake clock (every reading after the entry's is the suspension later): 0, 29.9, 30.5, 60 s under a
        30 s cap, plus -ReadBoundSec 0 unsuspended, for both kinds: at or past the room the timeout with NO constant lifted; under it the load answers."""
        rows = [(kind, s, 30) for kind in ("playback", "export") for s in (0.0, 29.9, 30.5, 60.0)] + [("playback", 0.0, 0), ("export", 0.0, 0)]
        body = ("$m = Get-Module VenueLegSpecPreflight; $o = [Collections.Generic.List[object]]::new(); "
                "foreach ($row in @(" + ", ".join(f"@('{k}', {s!r}, {c})" for k, s, c in rows) + ")) { "
                "$s = & $m { param($kind, $susp, $cap) $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null; "
                "$p = Get-VenueGeneratorContractSet -Kind $kind -ReadBoundSec 30; if ($p.error) { throw ('prime failed: ' + $p.error) }; "
                "if ($kind -ceq 'export') { $script:VenueGeneratorExportLifted = $null } else { $script:VenueGeneratorLifted = $null }; "
                "$global:FC = @{ n = 0; susp = [double]$susp; consts = 0 }; "
                "$script:VenueLoadClock = @{ elapsedSec = { $global:FC.n++; if ($global:FC.n -gt 1) { [double]$global:FC.susp } else { 0.0 } }; utcNow = { [datetime]::new(2031, 1, 1, 0, 0, 0, [DateTimeKind]::Utc) } }; "
                "$global:FCo = @{ const = ${function:Get-VenueConstantAstValue} }; "
                "Set-Item function:script:Get-VenueConstantAstValue { param([System.Management.Automation.Language.Ast]$Ast) $global:FC.consts++; & $global:FCo.const -Ast $Ast }; "
                "try { $r = Get-VenueGeneratorContractSet -Kind $kind -ReadBoundSec ([double]$cap) } "
                "finally { Set-Item function:script:Get-VenueConstantAstValue $global:FCo.const;$script:VenueLoadClock = $null; $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null; $script:VenueGeneratorExportLifted = $null }; "
                "[pscustomobject]@{ error = [string]$r.error; timeout = [bool]$r.timeout; consts = [int]$global:FC.consts } } $row[0] $row[1] $row[2]; "
                "$o.Add($s) }; ConvertTo-Json -InputObject @($o) -Compress")
        got = self.preflight(body)
        self.assertEqual(len(got), len(rows))
        for (kind, susp, cap), res in zip(rows, got):
            with self.subTest(kind=kind, suspended=susp, cap=cap):
                if susp >= cap:
                    self.assertTrue(res["timeout"], res)
                    self.assertTrue(res["error"].startswith("GENERATOR_READ_TIMEOUT"), res)
                    self.assertEqual(res["consts"], 0, f"a lift ran after the room was spent: {res}")
                else:
                    self.assertEqual(res["error"], "", res)
                    self.assertGreater(res["consts"], 0, res)

    R10_A2_TWO_RUNSPACES_PS = r"""
param([string]$Src, [string]$Mod, [string]$ModB, [string]$Spec, [string]$Out)
$ErrorActionPreference = 'Stop'
Import-Module $Mod -DisableNameChecking
# the lease batch's reader body, lifted as the batch defines it
$t = $null; $e = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Src, [ref]$t, [ref]$e)
$f = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq 'Read-SpecBytesWithin' }, $true)
. ([scriptblock]::Create($f.Extent.Text))
$res = [ordered]@{ before = [string](Read-SpecBytesWithin $Spec 5.0).state }
# ANOTHER build of the module imported in a second runspace of this process (its reader answers FAILED 'fixture-B')
$ps = [powershell]::Create()
[void]$ps.AddScript("Import-Module '$ModB' -DisableNameChecking; 'imported'")
$res['b'] = [string]@($ps.Invoke())[0]
$res['bErrors'] = [string]($ps.Streams.Error -join ' ')
$ps.Dispose()
$r = Read-SpecBytesWithin $Spec 5.0
$res['after'] = [string]$r.state
$res['afterError'] = [string]$r.error
[IO.File]::WriteAllText($Out, (ConvertTo-Json -Compress -InputObject $res))
"""

    def test_vpgvp1_r10_48f3d56a_a2_another_runspaces_module_build_never_answers_this_batchs_read(self) -> None:
        """adversary pass 48f3d56a A2 (introduced by r10's process-wide slot): the lease batch's lifted reader took the native type from one AppDomain slot that every
        import of the module set, so a second build imported in another runspace of the same process replaced it and this batch read through that build's ReadWithin. The
        reader now takes the type its own session's module compiled (the batch's variable, which the claim-guard worker receives by value, else the session's
        Get-VenueLegSpecNativeType), never a process-wide slot. A copy of the module whose eight-argument ReadWithin answers FAILED 'fixture-B' is imported in a second
        runspace between two reads of a valid spec: both read OK."""
        spec = self.case / "r10-a2-spec.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        bdir = self.case / "r10-a2-build-b"
        bdir.mkdir()
        src = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        anchor = ("bool byWall;\n        return ReadWithin(path, delayMs, timeoutMs, notAfterTicks, monoEndTimestamp, out bytes, out error, out identity, out byWall);")
        self.assertIn(anchor, src, "the eight-argument ReadWithin this fixture replaces is gone")
        (bdir / "VenueLegSpecPreflight.psm1").write_text(src.replace(anchor, 'bytes = null; error = "fixture-B"; identity = null; return 1;'), encoding="utf-8")
        (bdir / "DualVenueRunner.psm1").write_bytes((DV / "DualVenueRunner.psm1").read_bytes())
        script = self.case / "r10-a2.ps1"
        script.write_text(self.R10_A2_TWO_RUNSPACES_PS, encoding="utf-8")
        out = self.case / "r10-a2-out.json"
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script), "-Src", str(DV / "Invoke-VenueLeaseBatch.ps1"),
                            "-Mod", str(DV / "VenueLegSpecPreflight.psm1"), "-ModB", str(bdir / "VenueLegSpecPreflight.psm1"), "-Spec", str(spec), "-Out", str(out)],
                           capture_output=True, text=True, timeout=300)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(out.read_text(encoding="utf-8-sig"))
        self.assertEqual(got.get("b"), "imported", got)
        self.assertEqual(got.get("before"), "OK", got)
        self.assertEqual(got.get("after"), "OK", f"the batch read through another runspace's module build: {got}")

    R9_A3_STALE_TYPE_PS = r"""
param([string]$Src, [string]$Mod, [string]$Spec, [string]$Dir, [string]$Out)
$ErrorActionPreference = 'Stop'
# an OLDER build of the native type, compiled in this process before the reviewed module is imported (a long-lived host that imported the base module first)
Add-Type -TypeDefinition 'public static class VenueLegSpecNative { public static int ReadWithin(string path, int delayMs, int timeoutMs, long notAfterTicks, out byte[] bytes, out string error) { bytes = null; error = "stale"; return 1; } }'
Import-Module $Mod -DisableNameChecking
$res = [ordered]@{}
$try = { param($name, $sb) $res[$name] = try { [string](& $sb) } catch { 'THROW ' + ($_.Exception.Message -replace '\s+', ' ') } }
& $try 'read' { (Read-VenueLegSpecBytesWithin -Path $Spec -BoundSec 5).state }
& $try 'census' { (Get-VenueChainOutputRefusal -SpecPaths @($Spec) -OutputFiles @((Join-Path $Dir 'chain.log')) -BoundSec 5).state }
& $try 'write' { (Write-VenueChainOutput -Path (Join-Path $Dir 'w.txt') -Text 'x').state }
& $try 'open' { $r = Open-VenueChainOutput -Path (Join-Path $Dir 'o.txt'); if ($r.stream) { $r.stream.Dispose() }; $r.state }
& $try 'pin' { $r = Lock-VenueChainOutputName -Path (Join-Path $Dir 'p.txt'); if ($r.pin) { $r.pin.Dispose() }; $r.state }
# the lease batch's reader body, lifted alone as its claim-guard worker receives it (it reads through the process-wide native type the module compiled)
$t = $null; $e = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Src, [ref]$t, [ref]$e)
$f = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq 'Read-SpecBytesWithin' }, $true)
. ([scriptblock]::Create($f.Extent.Text))
& $try 'batch' { (Read-SpecBytesWithin $Spec 5.0).state }
[IO.File]::WriteAllText($Out, (ConvertTo-Json -Compress -InputObject $res))
"""

    def test_vpgvp1_r9_1da91301_a3_an_older_native_type_in_the_process_is_never_used(self) -> None:
        """adversary pass 1da91301 A3 (introduced): Initialize-VenueLegSpecNative keyed on the type NAME only, so a process that had compiled an older VenueLegSpecNative
        kept it and the reviewed module's nine-argument ReadWithin (the chain's read) and the batch's eight-argument one threw. The type is now named by a digest of its
        own source (a namespace), so a module only ever reads through the type compiled from ITS source, and the batch's lifted reader finds the type the module compiled
        (not a name). Swept over every native entry: the read, the census, the checked write, the held open, the name pin and the batch's lifted reader, each in a
        process that first compiled a stale VenueLegSpecNative: every one answers as the reviewed module does (OK / WRITTEN / OPEN / PINNED), none throws."""
        spec = self.case / "r9-a3-spec.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        outdir = self.case / "r9-a3-out"
        outdir.mkdir()
        script = self.case / "r9-a3.ps1"
        script.write_text(self.R9_A3_STALE_TYPE_PS, encoding="utf-8")
        out = self.case / "r9-a3-out.json"
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script), "-Src", str(DV / "Invoke-VenueLeaseBatch.ps1"),
                            "-Mod", str(DV / "VenueLegSpecPreflight.psm1"), "-Spec", str(spec), "-Dir", str(outdir), "-Out", str(out)],
                           capture_output=True, text=True, timeout=300)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(out.read_text(encoding="utf-8-sig"))
        want = {"read": "OK", "census": "OK", "write": "WRITTEN", "open": "OPEN", "pin": "PINNED" if sys.platform == "win32" else "NOPIN", "batch": "OK"}
        for k, v in want.items():
            with self.subTest(entry=k):
                self.assertEqual(got.get(k), v, f"{k} read through a stale native type: {got.get(k)}")

    R8_A2_SWEEP_PS = r"""
param([string]$Src, [string]$Mod, [string]$Spec, [string]$Rows, [string]$Out)
$ErrorActionPreference = 'Stop'
Import-Module $Mod -DisableNameChecking
$t = $null; $e = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Src, [ref]$t, [ref]$e)
foreach ($n in 'Get-LegSpecRefusal', 'Get-ScalarLegShapeRefusal', 'Read-SpecBytesWithin', 'Get-SpecReadMonoEnd', 'Get-BytesSha256') {
    $f = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq $n }.GetNewClosure(), $true)
    . ([scriptblock]::Create($f.Extent.Text))
}
# the caller slept between its monotonic sample (before the bound) and the spec read: the sample is $row.susp seconds in the past; the real reader and a real file
function Get-SpecReadTimestamp { [Diagnostics.Stopwatch]::GetTimestamp() - [long]([double]$global:FC.susp * [Diagnostics.Stopwatch]::Frequency) }
function New-SpecReadClock { [Diagnostics.Stopwatch]::StartNew() }
function Get-SpecReadBoundSec { [double]$global:FC.bound }
function Get-VenueLegSpecRefusal { param([byte[]]$Bytes, [string]$Path, [string]$Backend, [string]$PlannedLegType, $NotAfterUtc, [double]$GeneratorReadBoundSec, [long]$GeneratorMonoEndTimestamp = 0)
    $global:FC.gen = $true; @{ code = ''; reason = ''; judged = $false; sha256 = '' } }
function Get-VenuePlannedLegType { param([string]$SpecText) 'playback' }
function Get-BatchNotAfterUtc { $null }
function Get-SpecDigestKey([string]$Path) { $Path }
function Get-DvLegSpecShapeRefusal { param($Spec) $null }
$script:SpecShapeSha256 = @{}
$res = [Collections.Generic.List[object]]::new()
foreach ($row in @(Get-Content -Raw -LiteralPath $Rows | ConvertFrom-Json)) {
    $global:FC = @{ susp = [double]$row.susp; bound = [double]$row.bound; gen = $false }
    $code = $(if ($row.route -ceq 'plan') { (@(Get-LegSpecRefusal $Spec 'cpu' ([double]$row.bound)))[0] } else { [string](Get-ScalarLegShapeRefusal $Spec 'cpu') })
    $res.Add([pscustomobject]@{ code = [string]$code; gen = [bool]$global:FC.gen })
}
[IO.File]::WriteAllText($Out, (ConvertTo-Json -Depth 3 -Compress -InputObject @($res)))
"""

    def test_vpgvp1_r8_b1654656_a2_the_spec_read_spends_the_shared_absolute_end(self) -> None:
        """adversary pass b1654656 A2: Get-LegSpecRefusal sampled its monotonic start and its 120 s bound, then handed the spec read only the RELATIVE bound, so a caller
        suspended 121 s after the sample started a fresh 120 s read past the shared absolute end (first passed at the generator load). The spec read now takes that absolute
        end (Read-SpecBytesWithin -MonoEndTimestamp) on both routes that share it with the load (the -LegPlan route's Get-LegSpecRefusal and the scalar routes'
        Get-ScalarLegShapeRefusal). Swept with the REAL reader on a real file: the suspension 0, 10, 29, 31, 60, 119, 121, 300 s x the bound 30 and 120 s (plan route) and
        120 s (scalar route). Exact oracle: a suspension at or past the bound is SPEC_READ_TIMEOUT with no generator load; under it, the read and the load."""
        rows = [{"route": route, "bound": bound, "susp": susp} for route, bounds in (("plan", (30.0, 120.0)), ("scalar", (120.0,))) for bound in bounds
                for susp in (0.0, 10.0, 29.0, 31.0, 60.0, 119.0, 121.0, 300.0)]
        spec = self.case / "r8-a2-spec.json"
        spec.write_text(json.dumps(VALID_SPEC), encoding="utf-8")
        script = self.case / "r8-a2.ps1"
        script.write_text(self.R8_A2_SWEEP_PS, encoding="utf-8")
        rows_file = self.case / "r8-a2-rows.json"
        rows_file.write_text(json.dumps(rows), encoding="utf-8")
        out = self.case / "r8-a2-out.json"
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script), "-Src", str(DV / "Invoke-VenueLeaseBatch.ps1"),
                            "-Mod", str(DV / "VenueLegSpecPreflight.psm1"), "-Spec", str(spec), "-Rows", str(rows_file), "-Out", str(out)],
                           capture_output=True, text=True, timeout=300)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(out.read_text(encoding="utf-8-sig"))
        self.assertEqual(len(got), len(rows))
        for row, res in zip(rows, got):
            with self.subTest(**row):
                if Fraction(row["susp"]) >= Fraction(row["bound"]):
                    self.assertIn("SPEC_READ_TIMEOUT", res["code"], f"a read started past the shared absolute end: {res}")
                    self.assertFalse(res["gen"], res)
                else:
                    self.assertEqual(res["code"], "", res)
                    self.assertTrue(res["gen"], res)

    def test_vpgvp1_r7_51bb0120_a4_a_recorded_deadline_stops_every_later_specs_lookup(self) -> None:
        """adversary pass 51bb0120 A4: after the deadline cut the first planning read short (the sticky $planDeadlineHit), the next -LegSpec entry still had its path
        looked up (Test-Path, Resolve-Path) before the sticky check in Read-PlanSpec, so a stalled share held the chain past its deadline, and a missing path was a usage
        refusal (exit 2) that pre-empted the recorded deadline (exit 3). Once the deadline is recorded, no later entry's path is touched: the second entry here names no
        file at all, and the plan still ends exit 3 with every leg NOT_RUN DEADLINE and no probe."""
        missing = self.case / "no-such-dir-r7-a4" / "second.json"
        rd = self.case / "lane-r7-51bb0120-A4"
        r = self.run_chain(rd, [self.specs[0], missing], "-TestSpecReadDelaySec", "20", deadline_sec=8)
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertNotIn("no leg spec at", r.stderr)
        self.assertEqual({(l["status"], l["verdict"]) for l in chain_result(r.stdout)["legs"]}, {("NOT_RUN", "DEADLINE")})
        self.assertEqual(self.quiet_calls(), [])

    def test_vpgvp1_r7_51bb0120_a2_an_export_window_the_export_generator_refuses_for_every_clip(self) -> None:
        """adversary pass 51bb0120 A2: export.maxFrames 21404 passed the preflight (the binder takes 24..100000 and the time budget was judged for playback only), and the
        export generator refused it at generation (DUAL_VENUE_EXPORT_TIME_BUDGET_EXCEEDED: 86402 s submitted against the agent's 86400 s cap) after the chain had probed and
        claimed. The preflight now runs the export generator's own Get-ExportJobTimeBudget (lifted from its bytes) for the smallest clip. DIFFERENTIAL against the exact
        oracle, the export generator itself (-DescribeTimeBudgetBytes 1): every frame count from 21380 to 21420, both range ends and seeded random counts across the range;
        a count the generator refuses for a one-byte clip is refused in preflight, and one it accepts passes."""
        export_spec = json.loads((DV / "legs" / "m16-1243-export-prores.json").read_text(encoding="utf-8"))
        rng = random.Random(20261216)
        frames = sorted(set(list(range(21380, 21421)) + [24, 25, 900, 21000, 99999, 100000] + [rng.randint(24, 100000) for _ in range(10)]))
        oracle = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
                                 "$o = foreach ($f in @(" + ", ".join(str(f) for f in frames) + ")) { "
                                 f"try {{ $null = & '{EXPORT_GEN}' -DescribeTimeBudgetBytes 1 -MaxFrames $f -ErrorAction Stop; '' }} catch {{ [string]$_.Exception.Message }} }}; "
                                 "ConvertTo-Json -Compress -InputObject @($o)"], capture_output=True, text=True, timeout=300)
        self.assertEqual(oracle.returncode, 0, oracle.stdout + oracle.stderr)
        theirs = json.loads(oracle.stdout.strip().splitlines()[-1])
        self.assertEqual(len(theirs), len(frames))
        refused = [f for f, t in zip(frames, theirs) if t]
        self.assertTrue(refused and len(refused) < len(frames), "the oracle is one-sided: re-derive the frame counts around the export budget's edge")
        for f, t in zip(frames, theirs):
            if t:
                self.assertIn("DUAL_VENUE_EXPORT_TIME_BUDGET_EXCEEDED", t)
        codes = self.spec_refusals([({**export_spec, "export": {**export_spec["export"], "maxFrames": f}}, "export") for f in frames])
        for f, t, code in zip(frames, theirs, codes):
            with self.subTest(maxFrames=f):
                self.assertEqual(code != "", bool(t), f"maxFrames {f}: generator {t!r}, preflight {code!r}")
        rf = self.spec_refusal({**export_spec, "export": {**export_spec["export"], "maxFrames": 21404}}, backend="cpu", planned="export")
        # r7 (adversary 7a343f58 A1): the lease batch's TYPED code for this refusal (its Get-ExportBudgetRefusal route), never the generic LEG_SPEC_INVALID
        self.assertEqual(rf["code"], "EXPORT_TIME_BUDGET_EXCEEDED", rf)
        self.assertTrue(rf["reason"].startswith("DUAL_VENUE_EXPORT_TIME_BUDGET_EXCEEDED"), rf)

    def test_vpgvp1_r7_7a343f58_a1_the_batch_keeps_its_typed_export_budget_code(self) -> None:
        """adversary pass 7a343f58 A1: r7's one-byte export budget refusal came back from the shared predicate as LEG_SPEC_INVALID, and all three lease-batch routes stop on the
        shape result before their own export-budget route, so the batch's typed EXPORT_TIME_BUDGET_EXCEEDED became the generic code. The predicate now answers the typed code
        and each batch route passes it on as its budget route does: -LegPlan (Get-LegSpecRefusal -> Stop-PlanRefused <code>), -LegSet and scalar -LegSpec
        (Get-ScalarLegShapeRefusal -> the typed line, as SPEC_READ_TIMEOUT is)."""
        batch = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        scalar = batch[batch.index("function Get-ScalarLegShapeRefusal"):batch.index("# The planned legs: name, spec path, backend")]
        self.assertIn("if ($rf.code -ceq 'EXPORT_TIME_BUDGET_EXCEEDED') { return \"EXPORT_TIME_BUDGET_EXCEEDED $($rf.message)\" }", scalar)
        legset = batch[batch.index("} elseif ($LegSet) {"):]
        self.assertLess(legset.index("if ($shapeRefusal -clike 'EXPORT_TIME_BUDGET_EXCEEDED *')"), legset.index("if ($shapeRefusal) { Stop-Usage \"LEG_SPEC_INVALID '$($e.specPath)'"))
        scalar_route = legset[legset.index("$shapeRefusal = Get-ScalarLegShapeRefusal $path"):]
        self.assertLess(scalar_route.index("if ($shapeRefusal -clike 'EXPORT_TIME_BUDGET_EXCEEDED *')"), scalar_route.index("if ($shapeRefusal) { Stop-Usage \"LEG_SPEC_INVALID '$path'"))

    def test_vpgvp1_r7_7a343f58_a4_a_warm_export_call_reuses_its_lift(self) -> None:
        """adversary pass 7a343f58 A4: every export call re-lifted Get-ExportJobTimeBudget and re-set AttrCudaArtifacts.psm1's three constants, even when every file and the shared
        lift were kept, and that fresh work was never judged against the room ($loaded stayed false). The export lift is now kept with the others (once, inside a room that is
        judged after it), so a warm call does no lift at all: a sentinel written over a lifted constant after the first call is still there after the second."""
        p = self.case / "judged-r7-a4.json"
        p.write_text((DV / "legs" / "m16-1243-export-prores.json").read_text(encoding="utf-8"), encoding="utf-8")
        got = self.preflight("$m = Get-Module VenueLegSpecPreflight; & $m { $script:VenueGeneratorFiles = @{}; $script:VenueGeneratorLifted = $null }; "
                             f"$b = [IO.File]::ReadAllBytes('{p}'); $one = Get-VenueLegSpecRefusal -Bytes $b -Path '{p}' -Backend cpu -PlannedLegType export; "
                             "& $m { $script:AttrCudaMeasuredColdReadMBps = 4242.0 }; "
                             f"$two = Get-VenueLegSpecRefusal -Bytes $b -Path '{p}' -Backend cpu -PlannedLegType export -GeneratorReadBoundSec 0 -GeneratorMonoEndTimestamp 1; "
                             "[pscustomobject]@{ one = [string]$one.code; two = [string]$two.code; sentinel = [double](& $m { $script:AttrCudaMeasuredColdReadMBps }) } | ConvertTo-Json -Compress")
        self.assertEqual(got["one"], "", got)
        self.assertEqual(got["sentinel"], 4242.0, f"a warm export call lifted again: {got}")
        self.assertEqual(got["two"], "", got)

    def test_vpgvp1_r7_7a343f58_a3_a_caller_default_never_skips_the_generator_checks(self) -> None:
        """adversary pass 7a343f58 A3: a caller that invoked the chain with & and had set $PSDefaultParameterValues['Get-VenueLegSpecRefusal:NoGeneratorContract'] = $true made
        the chain's planning call (which omits the switch) skip the dry bind and every generator rule, so a spec the generator refuses (playbackConform 'ON') was probed and
        claimed. The chain (and the lease batch) now run with no caller parameter defaults: the same spec is refused before any venue work."""
        spec = self.case / "spec-r7-a3.json"
        spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-r7a3", "generatorArgs": {"playbackConform": "ON"}}), encoding="utf-8")
        rd = self.case / "lane-r7-7a343f58-A3"
        args = self.chain_args(rd, [spec], "-NoSupplementary")
        runner_args = args[args.index("-File") + 1:]
        quoted = " ".join(a if re.fullmatch(r"-[A-Za-z][A-Za-z0-9]*", a) else "'" + a.replace("'", "''") + "'" for a in runner_args[1:])
        cmd = ("$PSDefaultParameterValues['Get-VenueLegSpecRefusal:NoGeneratorContract'] = $true; "
               f"& '{runner_args[0]}' {quoted}; exit $LASTEXITCODE")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], capture_output=True, text=True, timeout=300, env=self.env())
        self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_INVALID", spec)
        self.assertIn("PlaybackConform", r.stderr)
        batch = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        self.assertIn("$PSDefaultParameterValues = @{}", batch[:batch.index("$plan = [System.Collections.Generic.List[object]]::new()")])

    def test_vpgvp1_a_generator_refusal_stops_the_chain_before_any_venue_work(self) -> None:
        """The same refusal through the chain runner: exit 2, the typed code, no probe, no leg, no claim (the note's playbackConform 'ON')."""
        spec = self.case / "spec-vpgvp1.json"
        spec.write_text(json.dumps({**VALID_SPEC, "legId": "fx-vpgvp1", "generatorArgs": {"playbackConform": "ON"}}), encoding="utf-8")
        rd = self.case / "lane-vpgvp1"
        r = self.run_chain(rd, [spec], "-NoSupplementary")
        self.assert_refused_before_any_venue_work(r, rd, "LEG_SPEC_INVALID", spec)
        self.assertIn("PlaybackConform", r.stderr)

    def test_vpgvp1_the_forwarded_member_table_is_the_legs_forwarding_lines(self) -> None:
        """The preflight builds the generator's arguments from its own table of the generatorArgs members Invoke-VenueLeg forwards. The table must be exactly the leg's
        forwarding lines (member, generator parameter, cast; the pace-leg pair only under forceLookAssist), so a member the leg starts forwarding is dry-bound too."""
        leg = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        start = leg.index("if ($null -ne $spec.PSObject.Properties['generatorArgs']) {")
        end = leg.index("# PLAYBACK-VISUAL-INSPECTION-1", start)
        pace_at = leg.index("$spec.generatorArgs.PSObject.Properties['forceLookAssist']", start)
        row = re.compile(r"Properties\['(\w+)'\][^\n]*?\{ \$gen\['(\w+)'\] = (?:(\$true)|\[(\w+(?:\[\])?)\])")
        plain, paced = {}, {}
        for m in row.finditer(leg, start, end):
            (paced if m.start() > pace_at else plain)[m.group(1)] = [m.group(2), "switch" if m.group(3) else m.group(4)]
        self.assertIn("playbackConform", plain)
        self.assertEqual(set(paced), {"lookFlavor", "playbackRenderLookaheadFrames"})
        mod = DV / "VenueLegSpecPreflight.psm1"
        got = self.preflight("& (Get-Module VenueLegSpecPreflight) { [pscustomobject]@{ plain = $script:VenuePlaybackGeneratorForwarded; paced = $script:VenuePaceLegGeneratorForwarded } } | ConvertTo-Json -Compress -Depth 4")
        self.assertEqual(got["plain"], plain, mod)
        self.assertEqual(got["paced"], paced, mod)

    def test_vpgvp1_the_mirrored_body_rules_are_the_generators_text(self) -> None:
        """The generator's body rules the preflight mirrors (they are statements between I/O, not a function to lift) are pinned to the generator's own text: each refusal
        message the preflight throws is a line of playback-attr-3-cuda-job.ps1, and so is the canonical flavor list."""
        gen = PLAYBACK_GEN.read_text(encoding="utf-8")
        mod = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        body = mod[mod.index("function Get-VenuePlaybackGeneratorComboRefusal"):mod.index("function Get-VenueLegSpecRefusal")]
        msgs = re.findall(r"return '((?:DUAL_VENUE|LOOK_FLAVOR)_[^']*)'", body)
        self.assertGreaterEqual(len(msgs), 7, body)
        for msg in msgs:
            with self.subTest(msg[:40]):
                self.assertIn(msg, gen)
        names = re.search(r"\$lookFlavorNames = (@\([^)]*\))", gen).group(1)
        self.assertIn(f"$names = {names}", body)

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
        # r6 (fast-suites and hosted heavy 23/23 on ee00c85c): the row "3600 passes" predates the generator's time budget in the preflight (r1 adversary pass 1 A4) and was
        # never true of the generator: Get-AttrCudaLegTimeBudget -ShareSmokeCeiling adds 93 s of launch, settle and slack to the play allowance and needs >= 1 s of re-read
        # inside the runner's 3600 s, so the longest window ANY clip admits is 3506 s on a cuda leg. A cpu leg's allowance is first raised to the cpu pace ceiling (r2
        # adversary pass 2 A1: playSeconds / (1/30) + 15 s), so a cpu leg passes up to 116 s (3495 s) and is refused from 117 s (3525 s). Both sides of each edge.
        for be, ps, code in (("cuda", 9, "LEG_SPEC_INVALID"), ("cuda", 3601, "LEG_SPEC_INVALID"), ("cuda", 10, ""), ("cuda", 3506, ""), ("cuda", 3507, "LEG_SPEC_INVALID"),
                             ("cuda", 3600, "LEG_SPEC_INVALID"), ("cpu", 9, "LEG_SPEC_INVALID"), ("cpu", 10, ""), ("cpu", 116, ""), ("cpu", 117, "LEG_SPEC_INVALID"),
                             ("cpu", 3600, "LEG_SPEC_INVALID")):
            with self.subTest(backend=be, playSeconds=ps):
                got = self.spec_refusal({**VALID_SPEC, "playSeconds": ps}, backend=be)
                self.assertEqual(got["code"], code, got)
                if code and 10 <= ps <= 3600:
                    self.assertIn("GENERATOR_ARGS_REFUSED", got["reason"])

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
        return e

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
        copy_with_siblings(RUNNER, d)   # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the runner's own siblings (VenueLegSpecPreflight.psm1, DualVenueRunner.psm1), then the mutated text over the copy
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
        from tools.repo_hygiene.test_dual_venue_export_leg import PROCESS_LISTING_FIXTURE
        killed = pwsh_text(f"Import-Module '{MODULE}' -Force -DisableNameChecking\n" + PROCESS_LISTING_FIXTURE + f"$r =Invoke-VenueBoundedProcess -FilePath '{PWSH}' -ArgumentList @('-NoProfile','-Command','Start-Sleep 60') -TimeoutSec 6 -CleanupWaitMs 5000; "   # r2: 6 s granted, so the listing before the root and the record before the bound exist (under 5 s no census runs)
                           "\"$($r.timedOut) $($r.killConfirmed) $global:fixtureScans\"")
        parts = killed.split()
        self.assertEqual(parts[:2], ["True", "True"], killed)
        self.assertGreaterEqual(int(parts[2]), 3, f"the injected listing served the baseline, the snapshot and the wait: {killed}")
        text = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        body = text[text.index("function Invoke-VenueBoundedProcess"):text.index("function Get-VenueDriverScriptMissing")]
        self.assertIn("try { $p.Kill($true) } catch { $killErrored = $true }", body, "a tree kill that threw is recorded, not swallowed")
        self.assertIn("killConfirmed = $(if ($timedOut) { (-not $killErrored) -and [bool]$p.HasExited -and $treeGone } else { $true })", body)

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
