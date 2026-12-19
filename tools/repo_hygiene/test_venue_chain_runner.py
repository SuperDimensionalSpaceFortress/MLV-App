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
import itertools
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

    def test_r17_p38_a5_the_sibling_set_follows_every_import_form_the_modules_use(self) -> None:
        """VENUE-CHAIN-SUPP-BACKEND-CASE-1 r17 (adversary pass 38 A5 on 13e3dc84): sibling_modules() missed the script-scoped CmdletInfo imports whose module object is
        kept (`$dvMods = @(& $script:VenueCmdletImportModule ([IO.Path]::Combine($PSScriptRoot, 'DualVenueRunner.psm1')) ...`, VenueChain.psm1; `$dvImported = &
        $script:DvCmdletImportModule (...)`, DualVenueRunner.psm1), so a standalone copy of either module lacked the other. Rows: the two real modules name each other;
        and a generated-form differential: every statement prefix (none, `$x = `, `$x = @(`) x invoker (Import-Module, & $<name>ImportModule in no, script: and global:
        scope) x path builder (Join-Path or [IO.Path]::Combine, $PSScriptRoot or $here) is found with its exact module name (oracle: the name written), and a
        commented-out import, a text read of a .psm1 and an import of a module that is no sibling are not."""
        self.assertIn("DualVenueRunner.psm1", [p.name for p in sibling_modules(MODULE)])
        self.assertIn("VenueChain.psm1", [p.name for p in sibling_modules(DV / "DualVenueRunner.psm1")])
        # (pass 38 A3's fix keeps the batch's preflight import object, `$venuePreflightModule = @(Import-Module (...) -PassThru)[0]`: a copy of the batch still carries it)
        self.assertIn("VenueLegSpecPreflight.psm1", [p.name for p in sibling_modules(DV / "Invoke-VenueLeaseBatch.ps1")])
        bad = []
        with tempfile.TemporaryDirectory(prefix="p38-a5-") as tmp:
            folder = Path(os.path.realpath(tmp))
            k = 0
            for prefix, close in (("", ""), ("$m = ", ""), ("$m = @(", ")")):
                for invoker in ("Import-Module", "& $vcImportModule", "& $script:VenueCmdletImportModule", "& $global:DvCmdletImportModule"):
                    for root in ("$PSScriptRoot", "$here"):
                        for build in ("Join-Path {r} '{n}'", "[IO.Path]::Combine({r}, '{n}')"):
                            k += 1
                            name = f"Gen{k}.psm1"
                            src = folder / f"src{k}.psm1"
                            src.write_text("# a generated import form\n"
                                           f"    {prefix}{invoker} ({build.format(r=root, n=name)}) -DisableNameChecking{close}\n"
                                           f"# Import-Module (Join-Path $PSScriptRoot 'Commented{k}.psm1')\n"
                                           f"$t = Get-Content (Join-Path $PSScriptRoot 'Text{k}.psm1')\n"
                                           f"Import-Module (Join-Path $env:TEMP 'Elsewhere{k}.psm1')\n", encoding="utf-8")
                            (folder / name).write_text("# leaf\n", encoding="utf-8")
                            got = [p.name for p in sibling_modules(src)]
                            if got != [name]:
                                bad.append((prefix, invoker, root, build, got))
        self.assertEqual(bad, [], f"{len(bad)} of {k} generated import forms disagree with the oracle")

    def test_r17_p39_a4_an_import_inside_a_block_comment_is_no_sibling(self) -> None:
        """r17 (adversary pass 39 A4 on 7b5ccb49, advisory): an import-shaped line inside a PowerShell block comment (<# ... #>) was matched, and the walk then read a
        module that does not exist. Block comments are taken out before the import, data and neighbouring-folder matchers run. Rows: each import form inside a block
        comment (alone, after code on the opening line, a multi-line comment) is not found and the walk does not fail; the same form outside the comment is found."""
        with tempfile.TemporaryDirectory(prefix="p39-a4-") as tmp:
            folder = Path(os.path.realpath(tmp))
            (folder / "Real.psm1").write_text("# leaf\n", encoding="utf-8")
            forms = ("$mods = @(& $script:VenueCmdletImportModule ([IO.Path]::Combine($PSScriptRoot, 'Missing.psm1')) -PassThru)",
                     "Import-Module (Join-Path $PSScriptRoot 'Missing.psm1')", "$t = Join-Path $PSScriptRoot '..\\bachelor\\Missing.psm1'")
            for k, form in enumerate(forms):
                for wrap in ("<#\n{f}\n#>\n", "$x = 1 <# {f}\n#>\n", "<# a help block\n.SYNOPSIS\n  {f}\n  more text #>\n"):
                    src = folder / f"src{k}-{len(wrap)}.psm1"
                    src.write_text(wrap.format(f=form) + "Import-Module (Join-Path $PSScriptRoot 'Real.psm1')\n", encoding="utf-8")
                    with self.subTest(form=form, wrap=wrap[:12]):
                        self.assertEqual([p.name for p in sibling_modules(src)], ["Real.psm1"])
                        self.assertEqual(cross_tree_modules(src), [])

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
        self.assertIn("sw.ElapsedMilliseconds >= capMs", bound)
        read = text[text.index("out byte[] bytes, out string error, out string identity) {"):text.index("static bool Past(")]
        self.assertRegex(read, r"b\.WaitFor\(t\)[^\n]*\n[^\n]*\n\s*if \(b\.Over\(\)\) \{ return 2; \}")
        collect = text[text.index("public static int CollectWithin("):]
        # (VENUE-CHAIN-SUPP-BACKEND-CASE-1 r15 pass 33 A3: the re-test is Bound.OverAt, the same Over() rule that also hands back the clock sample it decided by)
        self.assertRegex(collect, r"cutoff\.WaitFor\(t\)[^\n]*\n[^\n]*\n\s*if \(cutoff\.OverAt\(out answerTicks\)\) \{ return 2; \}")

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
        # (VENUE-CHAIN-SUPP-BACKEND-CASE-1 r16 pass 37 A1: the same sliced wait; an expiry is stamped with the sample that decided it, Expire, instead of a bare flag)
        self.assertRegex(wait_for, r"while \(true\) \{\s*if \(expired\) \{ return false; \}\s*long wall; int left = LeftMsAt\(out wall\);\s*(//[^\n]*\s*)?"
                                   r"if \(left <= 0\) \{ Expire\([^\n]*\); return false; \}\s*if \(t\.Wait\(Math\.Min\(left, WaitSliceMs\)\)\) \{ return true; \}")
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
        native = re.sub(r"//[^\n]*", "", text[text.index("Add-Type -TypeDefinition @'"):text.index("'@")])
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
        native = re.sub(r"//[^\n]*", "", text[text.index("Add-Type -TypeDefinition @'"):text.index("'@")])
        for bare in ("RecurseSubdirectories = true", "FileSystemEnumerable<", "ShouldRecursePredicate"):
            self.assertNotIn(bare, native)
        walk = native[native.index("static IEnumerable<string> FilesUnder("):native.index("public static int CollectWithin(")]
        self.assertIn("RecurseSubdirectories = false", walk)
        self.assertRegex(walk, r"while \(dirs\.Count > 0\) \{[\s\S]*Guarded<FileSystemInfo>\(\(\) => new DirectoryInfo\(dir\)\.EnumerateFileSystemInfos\(\"\*\", one\), cutoff, why, skipGone\)")
        self.assertRegex(native, r"new FileStream\(path, FileMode\.Open, FileAccess\.Read, FileShare\.Read\)\) \{\s*b\.Check\([^)]*\);\s*"
                                 r"string key = RuntimeInformation\.IsOSPlatform\(OSPlatform\.Windows\) \? HandleKey\(")
        bound = native[native.index("sealed class Bound {"):native.index("static string HandleKey(")]
        self.assertIn("volatile bool expired;", bound)
        # (VENUE-CHAIN-SUPP-BACKEND-CASE-1 r16 pass 35 A2 / pass 37 A1: Over() is OverAt's rule; the expiry stays sticky, now stamped once by Expire)
        self.assertRegex(bound, r"public bool Over\(\) \{ long ignored; return OverAt\(out ignored\); \}")
        self.assertRegex(bound, r"public bool OverAt\(out long nowTicks\) \{\s*if \(expired\) \{ nowTicks = DecidedTicks\(\); return true; \}")
        # (r18 pass 39 A2: the stamp is the latest wall sample any thread of the bound published, never lowered; pass 40 A2/A3: lock-free, and Wall() answers the
        # highest published sample, so the bound's wall clock never runs backward)
        self.assertNotIn("lock (", bound)
        self.assertRegex(bound, r"while \(w > seen\) \{ long prior = System\.Threading\.Interlocked\.CompareExchange\(ref latest, w, seen\); if \(prior == seen\) \{ return w; \} seen = prior; \}\s*return seen;")
        self.assertRegex(bound, r"long s = Math\.Max\(atTicks, System\.Threading\.Interlocked\.Read\(ref latest\)\);")
        self.assertRegex(bound, r"while \(s > d\) \{ long prior = System\.Threading\.Interlocked\.CompareExchange\(ref decided, s, d\); if \(prior == d\) \{ break; \} d = prior; \}\s*expired = true;")
        self.assertEqual(bound.count("DateTime.UtcNow"), 1, "every wall sample of the bound is read through Wall()")
        self.assertRegex(bound, r"if \(left <= 0\) \{ Expire\([^\n]*\); return false; \}")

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
# VENUE-CHAIN-SUPP-BACKEND-CASE-1: FAKE_LEG_BACKEND_LOG records the -Backend each child was handed, as the leg would write it into its receipt
if ($env:FAKE_LEG_BACKEND_LOG) { Add-Content -LiteralPath $env:FAKE_LEG_BACKEND_LOG -Value ("{0} {1} [{2}]" -f $leaf, $Venue, $Backend) }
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

    def test_supp_backend_membership_is_the_receipts_ordinal_binding(self) -> None:
        """VENUE-CHAIN-SUPP-BACKEND-CASE-1 r1 (adversary A2 on d3a2d9e5): the leg writes the backend it is handed into its receipt verbatim, and the receipt validator binds it
        to the committed spec's backends CASE-SENSITIVELY (LEG_SPEC_MISMATCH; r3: Test-DvLegSpecBackend, which the helper calls): cpu against a spec's ["CPU"] is
        BACKEND_NOT_IN_SPEC (no claim or probe for evidence that can never bind). PR #1000 A8 (a chain run with -Backend CPU) is closed where the spelling enters: the chain
        hands the helper the canonical cpu (test_a_chain_asked_for_backend_CPU_still_offers_the_leg_on_ultra_magnus).
        r13 (adversary pass 27 A2 on d37fe89a; r12 pass 26 A2): the spec's own CPU, explicit or derived, binds membership but never the receipt (the validator compares the
        receipt's backend ordinally with the summary's derived cuda/cpu, BACKEND_MISMATCH), so ["CPU"] is BACKEND_NOT_IN_SPEC under -Backend CPU and under no -Backend too."""
        lower = self.case / "lower.json"
        lower.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "lower", "backends": ["cuda", "cpu"], "criteria": {"acceptance": {"cuda": [], "cpu": []}, "supplementary": {"cpu": []}}}), encoding="utf-8")
        upper = self.case / "upper.json"   # the spec spells the backend in capitals
        upper.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "upper", "backends": ["CPU"], "criteria": {"acceptance": {"CPU": []}, "supplementary": {"CPU": []}}}), encoding="utf-8")
        for path, backend, want in ((lower, "cpu", "NONE"), (lower, "cuda", "NO_SUPPLEMENTARY_CRITERIA"), (lower, "gpu", "BACKEND_NOT_IN_SPEC"),
                                    (upper, "cpu", "BACKEND_NOT_IN_SPEC"), (upper, "CPU", "BACKEND_NOT_IN_SPEC"), (upper, "", "BACKEND_NOT_IN_SPEC")):
            with self.subTest(spec=path.name, backend=backend):
                got = pwsh_text(f"Import-Module '{MODULE}' -Force -DisableNameChecking; $r = Get-VenueSupplementarySpecSkip -SpecPath '{path}' -Backend '{backend}'; if ($null -eq $r) {{ 'NONE' }} else {{ $r }}")
                self.assertEqual(got, want)

    def test_r1_adv_a2_a_spec_spelling_its_backend_CPU_is_never_offered_to_a_cpu_chain(self) -> None:
        """VENUE-CHAIN-SUPP-BACKEND-CASE-1 r1 (adversary A2 on d3a2d9e5): a cpu chain over a spec whose backends are ["CPU"] took an ultra-magnus claim and probe for a
        supplementary leg whose receipt (subject.backend cpu) the validator refuses against the committed ["CPU"]. It is one typed BACKEND_NOT_IN_SPEC skip, as on base."""
        spec = self.case / "upper-cpu.json"
        spec.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "upper-cpu", "backends": ["CPU"], "criteria": {"acceptance": {"CPU": []}, "supplementary": {"CPU": []}}}), encoding="utf-8")
        rd = self.case / "lane-A2-UPPER-SPEC"
        r = self.run_chain(rd, [spec], "-Backend", "cpu", "-SupplementaryHeldSec", "0")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor"])
        skip = [l for l in self.chain_log(rd) if " SUPPLEMENTARY_SKIPPED " in l]
        self.assertEqual(len(skip), 1, skip)
        self.assertIn("reason=BACKEND_NOT_IN_SPEC", skip[0])
        self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [])
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())

    def test_a_chain_asked_for_backend_CPU_still_offers_the_leg_on_ultra_magnus(self) -> None:
        """VENUE-CHAIN-SUPP-BACKEND-CASE-1: Invoke-VenueChain -Backend CPU passes its ValidateSet and the Bachelor leg runs, but the supplementary skip read it as
        BACKEND_NOT_IN_SPEC, so the offer was skipped and the census dropped ultra-magnus's claim file from its outputs. The leg is offered there as with -Backend cpu."""
        # r1 (adversary A2 on a08e84db): and every child is handed the set's own spelling (cpu), never the caller's: the leg writes -Backend into its receipt verbatim and the
        # receipt validator compares it ordinally with the committed spec's backends, so a CPU receipt could never be valid evidence. U+00AD passes ValidateSet too.
        for i, spelling in enumerate(("CPU", "c­pu")):
            with self.subTest(backend=spelling):
                rd = self.case / f"lane-CPU-UPPER-{i}"
                blog = self.case / f"backend-{i}.log"
                r = self.run_chain(rd, [self.specs[0]], "-Backend", spelling, env=self.env(FAKE_LEG_BACKEND_LOG=str(blog)))
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "bachelor"), ("sp-a.json", "ultra-magnus")])
                log = self.chain_log(rd)
                self.assertEqual([l for l in log if "BACKEND_NOT_IN_SPEC" in l], [], log)
                self.assertEqual(len([l for l in log if " SUPPLEMENTARY_RAN " in l]), 1, log)
                self.assertEqual(blog.read_text(encoding="utf-8").splitlines(), ["sp-a.json bachelor [cpu]", "sp-a.json ultra-magnus [cpu]"])
                # r1 continuation (adversary A6 on 671d374b): both records must be there, or the all() below is vacuous
                runs = [l for l in log if " SUPPLEMENTARY_RUN " in l or " RUN verdict=" in l]
                self.assertEqual(len([l for l in runs if " SUPPLEMENTARY_RUN " in l]), 1, log)
                self.assertEqual(len([l for l in runs if " RUN verdict=" in l]), 1, log)
                self.assertTrue(all(" backend=cpu" in l for l in runs), log)
                self.leg_log.unlink(missing_ok=True)

    def test_r1_adv_a1_an_entry_that_cannot_be_offered_lists_no_ultra_magnus_strip_in_the_census(self) -> None:
        """VENUE-CHAIN-SUPP-BACKEND-CASE-1 r1 (adversary A1 on a08e84db): one supplementary-eligible entry put ultra-magnus into the census's venue alternation for EVERY
        entry, so a spec linked at strip-<ineligible leg>-ultra-magnus-...png (a name that leg never writes: it is never offered there) refused the whole plan. Ultra-magnus is a
        venue of an entry's names only when that entry can be offered there; the eligible entry's own ultra-magnus strip is still an output (control)."""
        for i, (backend, leaf_leg, want) in enumerate((("CPU", "nosupp", 0), ("cpu", "nosupp", 0), ("cpu", "sp-a", 2))):
            with self.subTest(backend=backend, linked=leaf_leg):
                d = self.case / f"a1-{i}"
                d.mkdir()
                nosupp = d / "nosupp.json"
                nosupp.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "nosupp", "backends": ["cpu"], "criteria": {"acceptance": {"cpu": []}, "supplementary": {}}}), encoding="utf-8")
                spa = d / "sp-a.json"
                spa.write_text(self.specs[0].read_text(encoding="utf-8"), encoding="utf-8")
                sheets = d / "sheets"
                sheets.mkdir()
                os.link(nosupp if leaf_leg == "nosupp" else spa, sheets / f"strip-{leaf_leg}-ultra-magnus-cpu-a08e84db-20261215123456.png")
                rd = d / "lane"
                r = self.run_chain(rd, [spa, nosupp], "-Backend", backend, "-SheetCopyDir", str(sheets))
                self.assertEqual(r.returncode, want, r.stdout + r.stderr)
                if want == 2:
                    self.assertIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr)
                else:
                    self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "bachelor"), ("sp-a.json", "ultra-magnus"), ("nosupp.json", "bachelor")])
                self.leg_log.unlink(missing_ok=True)

    def test_r1_adv_a3_a_supplementary_block_that_is_no_criteria_list_is_never_offered(self) -> None:
        """VENUE-CHAIN-SUPP-BACKEND-CASE-1 r1 (adversary A3 on a08e84db): criteria.supplementary.cpu = null or [null] passed as a block, and Test-DvCriteria drops the nulls and
        grades the leg informational, so a leg with no usable criteria list took an ultra-magnus claim and probe. Only a JSON list of criterion objects ([] included) is a block."""
        crit = {"metric": "lookAssistForced", "op": "eq", "value": True}
        for i, (block, want) in enumerate(((None, "NO_SUPPLEMENTARY_CRITERIA"), ([None], "NO_SUPPLEMENTARY_CRITERIA"), ([crit, None], "NO_SUPPLEMENTARY_CRITERIA"), ({}, "NO_SUPPLEMENTARY_CRITERIA"),
                                           ("x", "NO_SUPPLEMENTARY_CRITERIA"), ([1], "NO_SUPPLEMENTARY_CRITERIA"), ([], "NONE"), ([crit], "NONE"), ([crit, crit], "NONE"))):
            with self.subTest(block=block):
                p = self.case / f"a3-{i}.json"
                p.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "a3", "backends": ["cpu"], "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": block}}}), encoding="utf-8")
                for backend in ("cpu", ""):
                    got = pwsh_text(f"Import-Module '{MODULE}' -Force -DisableNameChecking; $r = Get-VenueSupplementarySpecSkip -SpecPath '{p}' -Backend '{backend}'; if ($null -eq $r) {{ 'NONE' }} else {{ $r }}")
                    self.assertEqual(got, want, backend)

    def _skip_many(self, rows: list) -> list:
        """One pwsh for many (spec dict, PowerShell -Backend expression) rows: each row's Get-VenueSupplementarySpecSkip result ('NONE' for $null)."""
        lines = [f"Import-Module '{MODULE}' -Force -DisableNameChecking"]
        batch = len(list(self.case.glob('many-*')))
        for i, (spec, backend_expr) in enumerate(rows):
            p = self.case / f"many-{batch}-{i}.json"
            p.write_text(json.dumps(spec), encoding="utf-8")
            lines.append(f"$r = Get-VenueSupplementarySpecSkip -SpecPath '{p}' -Backend ({backend_expr}); if ($null -eq $r) {{ 'NONE' }} else {{ $r }}")
        # r3: a script file, not one -Command line (a generated row set outgrows the 32767-character command line)
        return self._pwsh_script(f"many-{batch}.ps1", "\n".join(lines) + "\n")

    def test_r1c_adv_a1_supplementary_membership_is_the_validators_rule_over_typed_elements(self) -> None:
        """VENUE-CHAIN-SUPP-BACKEND-CASE-1 r1 continuation (adversary A1 on 671d374b): `-cnotcontains` coerced the backend to each element's type, so backends:[true] held 'cpu'
        and the chain took an ultra-magnus claim and probe for a receipt the validator refuses (its [string] of true is "True"). r3 (adversary pass 5 A1 on 91cbc8d2): membership
        is the validator's own function (Test-DvLegSpecBackend), so the U+00AD spelling the validator binds is offered, and only what it refuses is BACKEND_NOT_IN_SPEC."""
        def spec(backends: list, key: str = "cpu") -> dict:
            return {**SUPP_SPEC_BASE, "legId": "a1c", "backends": backends, "criteria": {"acceptance": {key: []}, "supplementary": {key: []}}}
        shy = "('c' + [char]0x00AD + 'pu')"
        rows = [
            (spec([True]), "'cpu'"), (spec(["cpu"]), "'CPU'"), (spec(["CPU"]), "'cpu'"),     # the validator refuses each pair
            (spec(["c­pu"]), "'cpu'"), (spec(["cpu"]), "'cpu'"), (spec(["cuda", "cpu"]), "'cpu'"), (spec(["cpu"]), "''"),   # it binds each: offered
            (spec([True]), "''"), (spec([1]), "'1'"), (spec(["cpu"]), shy),   # bound, but no block under that key: never offered either
        ]
        # r6 (adversary pass 13 A1 on 25daff76): a member is a backend only when it IS one string, so [true] under '' (its first backend, "True") and [1] under '1' are
        # BACKEND_NOT_IN_SPEC now (they were bound by the [string] cast and then found no block); the U+00AD row still finds no block
        # r13 (pass 28 A1 on 800dc433): the U+00AD -Backend is not cuda or cpu byte for byte (the leg would grade another block than the validator): BACKEND_NOT_IN_SPEC
        want = ["BACKEND_NOT_IN_SPEC"] * 3 + ["NONE"] * 4 + ["BACKEND_NOT_IN_SPEC"] * 3
        self.assertEqual(self._skip_many(rows), want)

    def _pwsh_script(self, name: str, body: str, timeout: int = 180) -> list:
        """Run a pwsh script written to the case dir (a row set too long for one -Command line); its stdout lines."""
        p = self.case / name
        p.write_text(body, encoding="utf-8")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(p)], capture_output=True, text=True, timeout=timeout, stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout.splitlines()

    def test_r3_adv_a1_the_offer_and_the_receipt_binding_agree_over_generated_spellings(self) -> None:
        """VENUE-CHAIN-SUPP-BACKEND-CASE-1 r3 (adversary pass 5 A1 on 91cbc8d2): the offer kept its own ordinal rule while the receipt validator binds with -ceq over each
        element's [string], which ignores U+00AD, so a spec listing "c\\u00adpu" bound a cpu receipt but was never offered (BACKEND_NOT_IN_SPEC). Differential: over generated
        spellings (case, U+00AD, U+200D, NUL and a space at every inner position, leading and trailing white space, a trailing LF, U+00A0, non-string elements), in the spec and
        as the backend, the offer refuses membership exactly when the ORACLE does. The oracle is the validator's binding expression verbatim as it stood at 91cbc8d2
        (DualVenueRunner.psm1 LEG_SPEC_MISMATCH), evaluated on the same text."""
        def ps(s: str) -> str:   # a PowerShell expression for s from its code points (NUL, U+00AD, U+200D and LF survive any quoting)
            return "''" if s == "" else "(-join [char[]]@(" + ",".join(str(ord(ch)) for ch in s) + "))"
        def variants(word: str) -> list:
            out = {word, word.upper(), word.title(), " " + word, word + " ", word + "\n", word + "\t", word + " ", "­" + word, word + "‍"}
            for i in range(1, len(word)):
                for ins in ("­", "‍", "\u0000", " "):
                    out.add(word[:i] + ins + word[i:])
            return sorted(out)
        spellings = variants("cpu") + variants("cuda")
        rows = []   # (backends, backend)
        for s in spellings:
            rows += [([s], "cpu"), ([s], "cuda"), (["cpu"], s), (["cuda", "cpu"], s)]
        rows += [([True], "cpu"), ([True], "True"), ([1], "1"), ([1.5], "1.5"), ([["cpu"]], "cpu"), ([{"a": 1}], "cpu"), (["cpu", None], "cpu")]
        lines = [f"Import-Module '{MODULE}' -Force -DisableNameChecking", "$ErrorActionPreference = 'Stop'"]
        for i, (backends, backend) in enumerate(rows):
            p = self.case / f"r3a1-{i}.json"
            p.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "r3a1", "backends": backends, "criteria": {"acceptance": {}, "supplementary": {"cpu": [], "cuda": []}}}), encoding="utf-8")
            lines.append(f"$b = {ps(backend)}; $r = Get-VenueSupplementarySpecSkip -SpecPath '{p}' -Backend $b; $spec = [IO.File]::ReadAllText('{p}') | ConvertFrom-Json; "
                         # r6 (adversary pass 13 A1): the oracle keeps only members that ARE one string (it cast every member with [string] up to r6, so [["cpu"]] bound cpu)
                         "$specBackends = @(); if ($null -ne $spec.PSObject.Properties['backends']) { $specBackends = @(foreach ($m in @($spec.backends)) { if ($m -is [string]) { $m } }) }; "
                         # r13 (adversary pass 27 A2 on d37fe89a; pass 28 A1 on 800dc433): and the backend must be cuda or cpu byte for byte, the one spelling for
                         # which the leg (raw key) and the validator (derived key) grade the same criteria block (test_r13_p28_a1_... derives that rule)
                         "\"$($r -ceq 'BACKEND_NOT_IN_SPEC') $(($b -cnotin $specBackends) -or [Array]::IndexOf([string[]]@('cuda', 'cpu'), [string]$b) -lt 0)\"")
        out = self._pwsh_script("r3a1.ps1", "\n".join(lines) + "\n")
        self.assertEqual(len(out), len(rows), out[-3:])
        bad = [(rows[i], o) for i, o in enumerate(out) if o.split()[0] != o.split()[1]]
        self.assertEqual(bad, [], "the offer and the receipt binding disagree")
        # the rows reach both answers, and the disagreement class itself: a spelling that is NOT the backend byte for byte yet binds (U+00AD, U+200D, NUL)
        self.assertIn("True True", out)
        self.assertIn("False False", out)
        bound_other = [rows[i] for i, o in enumerate(out) if o == "False False" and isinstance(rows[i][0][0], str) and rows[i][1] not in rows[i][0]]
        self.assertGreater(len(bound_other), 10, bound_other)

    def test_r3_adv_a1_one_membership_function_serves_the_offer_and_the_validator(self) -> None:
        """r3 A1: one shared function, never a copy. The validator's LEG_SPEC_MISMATCH backend test and the offer both call DualVenueRunner.psm1 Test-DvLegSpecBackend, and
        neither keeps an inline membership expression of its own."""
        dvr = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        chain = MODULE.read_text(encoding="utf-8")
        self.assertEqual(dvr.count("function Test-DvLegSpecBackend {"), 1)
        self.assertNotIn("function Test-DvLegSpecBackend", chain)
        line = [l for l in dvr.splitlines() if "LEG_SPEC_MISMATCH: the receipt backend is not one of" in l]
        self.assertEqual(len(line), 1, line)
        # r8 (adversary pass 17 A4): each caller invokes the PROVED function object of Test-DvLegSpecBackend, never the name (a caller's alias outranks a function)
        self.assertIn("& $script:DvLegSpecBackendCommand -Spec $spec -Backend $backend", line[0])
        # r9: read from this module's function drive, never the session-state API (DualVenueRunner.psm1 is a splice source; test_r9_the_proved_helpers_keep_...)
        self.assertEqual(dvr.count("$script:DvLegSpecBackendCommand = ${function:Test-DvLegSpecBackend}"), 1)
        self.assertNotIn("$specBackends", dvr)
        gate = chain[chain.index("function Get-VenueSupplementarySpecSkip {"):chain.index("function Get-VenueSupplementaryIdle {")]
        self.assertIn("& $script:VenueDvMembershipCommand -Spec $spec -Backend $b", gate)
        self.assertNotIn("StringComparison]::Ordinal) }).Count", gate)
        # the shared function resolves from DualVenueRunner.psm1 in the offer's own module scope
        got = pwsh_text(f"Import-Module '{MODULE}' -Force -DisableNameChecking; $null = Get-VenueSupplementarySpecSkip -SpecPath 'x' -Backend cpu -SpecText '{{\"backends\":[\"cpu\"]}}'; "
                        "& (Get-Module VenueChain) { (Get-Command Test-DvLegSpecBackend).Module.Path }")
        self.assertEqual(Path(got).name, "DualVenueRunner.psm1")

    def _grader_finds(self, names: list[str]) -> list[bool]:
        """r12 (adversary pass 25 A1 on e05110b3): the GRADER's answer per metric name. The leg's own readers (Invoke-VenueLeg.ps1, DualVenueRunner.psm1's validator) read the
        spec with plain ConvertFrom-Json (no -DateKind), and Test-DvCriteria looks the metric up by [string]$c.metric. True when a criterion {metric: name, op: eq, value: 42}
        read that way passes against the metrics {name: 42} (also read that way)."""
        batch = len(list(self.case.glob("grader-*.ps1")))
        lines = [f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force -DisableNameChecking"]
        for i, n in enumerate(names):
            ps = self.case / f"grader-{batch}-{i}-spec.json"
            pm = self.case / f"grader-{batch}-{i}-metrics.json"
            ps.write_text(json.dumps({"criteria": {"supplementary": {"cpu": [{"metric": n, "op": "eq", "value": 42}]}}}), encoding="utf-8")
            pm.write_text(json.dumps({n: 42}), encoding="utf-8")
            lines.append(f"$s = [IO.File]::ReadAllText('{ps}') | ConvertFrom-Json; $m = [IO.File]::ReadAllText('{pm}') | ConvertFrom-Json; "
                         "if ((Test-DvCriteria -Criteria $s.criteria.supplementary.cpu -Metrics $m).pass) { 'FOUND' } else { 'ABSENT' }")
        got = self._pwsh_script(f"grader-{batch}.ps1", "\n".join(lines) + "\n")
        self.assertEqual(len(got), len(names), got)
        return [g == "FOUND" for g in got]

    def test_r3_adv_a2_a_date_shaped_metric_name_is_a_string_and_is_offered(self) -> None:
        """VENUE-CHAIN-SUPP-BACKEND-CASE-1 r3 (adversary pass 5 A2 on 91cbc8d2): ConvertFrom-Json read the metric "2026-11-01T01:30:00-05:00" as a [DateTime], so the
        non-blank-string check refused the list (NO_SUPPLEMENTARY_CRITERIA) that base offered. The spec is read with strings kept strings, and a nonblank JSON string is a
        metric name whatever its shape: generated date-, time- and offset-shaped names, each with eq/ne/ordered ops, are offered; non-string metrics still are not.
        r12 (adversary pass 25 A1 on e05110b3): offered only where the GRADER can find the name. The leg grades with plain ConvertFrom-Json and looks the metric up by
        [string]$c.metric, so a name it reads as a [DateTime] is never found ('11/01/2026 01:30:00: metric absent'): such a leg is a sure FAIL on ultra-magnus and is no
        criteria list for the offer. Each generated name is offered exactly when the grader finds it (_grader_finds, the oracle)."""
        def spec(*crits: dict) -> dict:
            return {**SUPP_SPEC_BASE, "legId": "r3a2", "backends": ["cpu"], "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": list(crits)}}}
        names = ["2026-11-01T01:30:00-05:00"]
        for date in ("2026-11-01", "2026-03-08", "1999-12-31", "2024-02-29"):
            for t in ("", "T00:00:00", "T01:30:00", "T23:59:59.999"):
                for z in (("",) if not t else ("", "Z", "+00:00", "-05:00", "+14:00")):
                    names.append(date + t + z)
        found = self._grader_finds(names)
        self.assertIn(True, found, "the oracle finds some date-shaped names (a date alone stays a string)")
        self.assertIn(False, found, "the oracle loses some date-shaped names (the adversary's input)")
        rows = [(spec({"metric": n, "op": op, "value": v}), "'cpu'") for n in names for op, v in (("eq", 42), ("ne", "x"), ("gt", 0))]
        rows += [(spec({"metric": n, "op": "eq", "value": 1}), "'cpu'") for n in (7, True, None, [], {}, "", " ")]
        want = [("NONE" if f else "NO_SUPPLEMENTARY_CRITERIA") for f in found for _ in range(3)] + ["NO_SUPPLEMENTARY_CRITERIA"] * 7
        self.assertEqual(self._skip_many(rows), want)

    def test_r12_p25_a1_the_offer_judges_a_metric_name_as_the_grader_finds_it(self) -> None:
        """r12 (adversary pass 25 A1 on e05110b3): the offer read the spec with -DateKind String, so the metric "2026-11-01T01:30:00-05:00" was a usable name, while the
        grader (plain ConvertFrom-Json, then a [string] lookup) read it as a [DateTime] and reported it absent: an eligible offer that can only FAIL. The adversary's input
        (criteria.supplementary.cpu [{metric: that name, op: eq, value: true}]) is NO_SUPPLEMENTARY_CRITERIA, and a differential over generated names (date, time, offset and
        fraction shapes, near misses and plain names) checks offer-eligible == the grader finds it, row by row."""
        adv = {**SUPP_SPEC_BASE, "legId": "p25a1", "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": [{"metric": "2026-11-01T01:30:00-05:00", "op": "eq", "value": True}]}}}
        self.assertEqual(self._skip_many([(adv, "'cpu'")]), ["NO_SUPPLEMENTARY_CRITERIA"])
        rng = random.Random(25)
        names = ["fps", "frameMs", "2026", "T01:30", "01:30:00", "2026-11-01x", "x2026-11-01T01:30:00Z", "2026-11-01 01:30:00", "2026-13-01T00:00:00", "2026/11/01",
                 "2026-11-01T01:30", "2026-11-01T01:30:00.1234567+05:30", "été-2026-11-01T01:30:00Z"]
        for _ in range(24):
            y, mo, d = rng.randint(1900, 2099), rng.randint(1, 12), rng.randint(1, 28)
            t = rng.choice(["", f"T{rng.randint(0, 23):02d}:{rng.randint(0, 59):02d}", f"T{rng.randint(0, 23):02d}:{rng.randint(0, 59):02d}:{rng.randint(0, 59):02d}"])
            z = rng.choice(["", "Z", f"+{rng.randint(0, 14):02d}:00", f"-{rng.randint(0, 12):02d}:30"]) if t else ""
            names.append(f"{y:04d}-{mo:02d}-{d:02d}{t}{z}")
        found = self._grader_finds(names)
        rows = [({**SUPP_SPEC_BASE, "legId": "p25a1d", "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": [{"metric": n, "op": "eq", "value": 42}]}}}, "'cpu'")
                for n in names]
        got = self._skip_many(rows)
        self.assertEqual([(n, g) for n, g in zip(names, got)], [(n, "NONE" if f else "NO_SUPPLEMENTARY_CRITERIA") for n, f in zip(names, found)])

    def test_r1c_adv_a1_a_chain_never_claims_ultra_magnus_for_a_boolean_backend(self) -> None:
        """The chain-level form of A1: a cpu chain over backends:[true] runs its Bachelor leg as before (the leg's own -notin is out of this card) but takes no ultra-magnus
        claim or probe: one typed BACKEND_NOT_IN_SPEC skip. (r3: the ["c\\u00adpu"] spelling the validator binds is offered, test_r3_adv_a1_a_chain_offers_...)"""
        for i, backends in enumerate(([True],)):
            with self.subTest(backends=backends):
                p = self.case / f"a1c-{i}.json"
                p.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": f"a1c{i}", "backends": backends, "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": []}}}), encoding="utf-8")
                rd = self.case / f"lane-A1C-{i}"
                r = self.run_chain(rd, [p], "-Backend", "cpu", "-SupplementaryHeldSec", "0")
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertNotIn("ultra-magnus", [v for _, v, _ in self.starts()])
                skip = [l for l in self.chain_log(rd) if " SUPPLEMENTARY_SKIPPED " in l]
                self.assertEqual(len(skip), 1, skip)
                self.assertIn("reason=BACKEND_NOT_IN_SPEC", skip[0])
                self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [])
                self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)

    def test_r3_adv_a1_a_chain_offers_a_spec_whose_soft_hyphen_spelling_the_receipt_binds(self) -> None:
        """r3 (adversary pass 5 A1 on 91cbc8d2), the adversary's input: a CPU spec with backends ["c\\u00adpu"], criteria.supplementary.cpu [] and -Backend cpu. The receipt
        validator binds a cpu receipt to that spec, and base offered the leg; 91cbc8d2 skipped it as BACKEND_NOT_IN_SPEC. It is offered on ultra-magnus again, as cpu."""
        p = self.case / "r3a1-shy.json"
        p.write_text(json.dumps({**json.loads(self.specs[0].read_text(encoding="utf-8")), "legId": "r3a1shy", "backends": ["c­pu"]}), encoding="utf-8")
        self.assertEqual(json.loads(p.read_text(encoding="utf-8"))["criteria"]["supplementary"].get("cpu"), [], "the fixture's supplementary block is cpu's []")
        rd = self.case / "lane-R3A1-SHY"
        r = self.run_chain(rd, [p], "-Backend", "cpu")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        log = self.chain_log(rd)
        self.assertEqual([l for l in log if "BACKEND_NOT_IN_SPEC" in l], [], log)
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("r3a1-shy.json", "bachelor"), ("r3a1-shy.json", "ultra-magnus")])
        self.assertEqual(len([l for l in log if " SUPPLEMENTARY_RAN " in l]), 1, log)

    def test_r3_adv_a3_an_inherited_select_object_default_never_refuses_a_valid_backend(self) -> None:
        """r3 (adversary pass 5 A3 on 91cbc8d2): `& Invoke-VenueChain.ps1` inherits its caller's $PSDefaultParameterValues, and with 'Select-Object:Skip' = 1 the
        canonicalisation pipeline (`... | Select-Object -First 1`) returned nothing, so -Backend cpu ended CHAIN_USAGE BAD_BACKEND, exit 2 (and the quiet probe's verdict line
        read as none, the same class). It is a plain foreach now, and the script's cmdlets take no caller default (an empty table at entry): the backend canonicalises (CPU as
        cpu), the quiet verdict is read and the leg runs."""
        def q(s: str) -> str:   # a parameter name stays bare; every value is one single-quoted literal
            return s if re.fullmatch(r"-[A-Za-z][A-Za-z0-9]*", s) else "'" + s.replace("'", "''") + "'"
        for i, backend in enumerate(("cpu", "CPU")):
            with self.subTest(backend=backend):
                rd = self.case / f"lane-R3A3-{i}"
                args = self.chain_args(rd, [self.specs[0]], "-Backend", backend, "-NoSupplementary")
                self.assertEqual(args[4:6], ["-File", str(RUNNER)])
                cmd = "$PSDefaultParameterValues['Select-Object:Skip'] = 1; & " + " ".join(q(a) for a in args[5:]) + "; exit $LASTEXITCODE"
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], capture_output=True, text=True, timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                self.assertNotIn("BAD_BACKEND", r.stdout + r.stderr)
                self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "bachelor")], r.stdout + r.stderr)
                self.leg_log.unlink(missing_ok=True)

    def test_r3_pass7_a2_a_caller_default_for_the_scripts_own_parameter_is_refused(self) -> None:
        """r3 (adversary pass 7 A2 on 3ed29590): a caller's $PSDefaultParameterValues binds the script's own parameters before its body runs
        ('Invoke-VenueChain.ps1:NoSupplementary' = $true disabled the offer; '*:SupplementaryMaxSec' = 14400 replaced the cap), which the entry reset cannot undo. Such an
        entry is CHAIN_USAGE CALLER_DEFAULT, exit 2, before any probe or claim. r3 (adversary pass 8 A1-A3 on 4b65f4f9): the parameter part may be a wildcard ('*:NoSupp*'),
        the command part an alias of the script ('VC:NoSupplementary'), and a script-block default may set Disabled while it binds: all refused, as is any entry naming one of
        the script's parameters for any command. Controls: PowerShell's common parameters ('*:ErrorAction', '*:Verbose') and a parameter the script lacks ('*:Encoding') run."""
        def q(s: str) -> str:
            return s if re.fullmatch(r"-[A-Za-z][A-Za-z0-9]*", s) else "'" + s.replace("'", "''") + "'"
        rows = ((["'Invoke-VenueChain.ps1:NoSupplementary'] = $true"], False, True), (["'*:SupplementaryMaxSec'] = 14400"], False, True),
                (["'Invoke-VenueChain*:Backend'] = 'cuda'"], False, True),
                (["'*:NoSupp*'] = $true"], False, True), (["'*:[N]oSupplementary'] = $true"], False, True), (["'*:UnhealthyStreak*'] = 0"], False, True),   # pass 8 A1
                (["'VC:NoSupplementary'] = $true"], True, True),                                                                                       # pass 8 A2
                (["'Invoke-VenueChain.ps1:NoSupplementary'] = { $PSDefaultParameterValues['Disabled'] = $true; $true }"], False, True),               # pass 8 A3
                (["'Invoke-VenueChain.ps1:NoSupplementary'] = $true", "'Disabled'] = $true"], False, True),
                (["'Invoke-VenueLeg.ps1:NoSupplementary'] = $true"], False, True),
                (["'*:Encoding'] = 'utf8'", "'*:ErrorAction'] = 'Stop'", "'*:Verbose'] = $false"], False, False))
        for i, (defaults, alias, refused) in enumerate(rows):
            with self.subTest(defaults=defaults):
                rd = self.case / f"lane-P7A2-{i}"
                args = self.chain_args(rd, [self.specs[0]], "-Backend", "cpu", "-NoSupplementary")
                head = ("Set-Alias VC " + q(args[5]) + "; VC ") if alias else ("& " + q(args[5]) + " ")
                cmd = "".join(f"$PSDefaultParameterValues[{d}; " for d in defaults) + head + " ".join(q(a) for a in args[6:]) + "; exit $LASTEXITCODE"
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], capture_output=True, text=True, timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                if refused:
                    self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
                    self.assertIn("CHAIN_USAGE CALLER_DEFAULT", r.stderr)
                    self.assertEqual(self.starts(), [])
                    self.assertEqual(self.quiet_calls(), [])
                else:
                    self.assertNotIn("CALLER_DEFAULT", r.stdout + r.stderr)
                    self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "bachelor")], r.stdout + r.stderr)
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)

    _R4_DEFAULT_KEY_DIFF = r"""
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)
$stdErr = [Console]::Error
$runner = $env:R4_DIFF_RUNNER
$ast = [System.Management.Automation.Language.Parser]::ParseFile($runner, [ref]$null, [ref]$null)
$ifs = @($ast.EndBlock.Statements | Where-Object { $_ -is [System.Management.Automation.Language.IfStatementAst] -and $_.Clauses[0].Item1.Extent.Text -ceq '$null -ne $dTable' })
if ($ifs.Count -ne 1) { throw "refusal block count $($ifs.Count)" }
$text = $ifs[0].Extent.Text
foreach ($pair in @(@('exit 2', 'return $true'), @('$MyInvocation.MyCommand.Parameters', '$OwnParameters'))) {
    $n = ([regex]::Matches($text, [regex]::Escape($pair[0]))).Count
    if ($n -ne 1) { throw "'$($pair[0])' occurs $n times in the refusal block" }
    $text = $text.Replace($pair[0], $pair[1])
}
$refused = [scriptblock]::Create('param($OwnParameters, $dTable) ' + $text + "`n" + 'return $false')
$common = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($c in @([System.Management.Automation.Cmdlet]::CommonParameters) + @([System.Management.Automation.Cmdlet]::OptionalCommonParameters)) { [void]$common.Add($c) }
$cmdParams = (Get-Command $runner).Parameters
$own = @($cmdParams.Values | Where-Object { -not $common.Contains($_.Name) })
$decl = foreach ($p in $own) { $al = @($p.Aliases | ForEach-Object { "'" + $_ + "'" }) -join ','; $(if ($al) { "[Alias($al)]" } else { '' }) + '$' + $p.Name }
. ([scriptblock]::Create('function OracleVC { [CmdletBinding()] param(' + ($decl -join ', ') + ') @($PSBoundParameters.Keys) }'))
$ownNames = @($own | ForEach-Object { $_.Name; @($_.Aliases) })
$foreign = @('Encoding', 'Path', 'Force', 'Name', 'Verbose', 'ErrorAction', 'WhatIf', 'OutVariable')
$q = @("'", '"', [string][char]0x2018, [string][char]0x2019, [string][char]0x201C, [string][char]0x201D)
$cmdParts = @('OracleVC', '*', "'*'", '"OracleVC"', ([string][char]0x2018 + '*' + [string][char]0x2019), "'OracleV[C:]'", ' * ', 'Oracle*')
$rng = [System.Random]::new(4126)
$out = [ordered]@{ checked = 0; bound = 0; unsound = @(); overRefused = @(); oracleError = @(); invalid = 0 }
foreach ($name in @($ownNames) + @($foreign)) {
    $isOwn = $ownNames -contains $name
    $o = $q[$rng.Next($q.Count)]; $c = $q[$rng.Next($q.Count)]
    $pv = @($name, $name.ToLowerInvariant(), $name.ToUpperInvariant(), "'$name'", "`"$name`"", "$o$name$c", "' $name '", "`t$name", ($name.Substring(0, [Math]::Min(4, $name.Length)) + '*'),
            ('*' + $name.Substring([Math]::Max(0, $name.Length - 3))), ('[' + $name[0] + ']' + $name.Substring(1)), ('?' + $name.Substring(1)), $name.Substring(0, [Math]::Max(1, $name.Length - 2)),
            "${name}:x", "'$($name.Substring(0, 1))*'")
    foreach ($cp in $cmdParts) {
        foreach ($p in $pv) {
            $key = $cp + ':' + $p
            try { $PSDefaultParameterValues = @{ $key = 0 } } catch { $out.invalid++; continue }
            try { $bk = @(OracleVC -WarningAction SilentlyContinue) } catch { $out.oracleError += $key; $bk = @() }
            $PSDefaultParameterValues = @{}
            $bound = @(foreach ($b in $bk) { if ($ownNames -contains $b) { $b } })
            [Console]::SetError([System.IO.TextWriter]::Null)
            try { $r = & $refused $cmdParams ([ordered]@{ $key = $true }) } finally { [Console]::SetError($stdErr) }
            $out.checked++
            if ($bound.Count -gt 0) { $out.bound++ }
            if ($bound.Count -gt 0 -and $r -ne $true) { $out.unsound += "$key -> $($bound -join ',')" }
            $wild = $p -match '[*?\[]'
            if (-not $isOwn -and -not $wild -and $p -notmatch '^\S{1,3}$' -and $r -eq $true -and $bound.Count -eq 0) { $out.overRefused += $key }
        }
    }
}
$out | ConvertTo-Json -Compress -Depth 3
"""

    def test_r4_caller_default_refusal_covers_every_key_the_binder_binds(self) -> None:
        """r4 (self-review of 8d97a666): the CALLER_DEFAULT refusal split a $PSDefaultParameterValues key at its first ':' and kept quotes, but PowerShell's key parser strips
        quotes (' " and the typographic ones) and the whitespace inside them from both parts, and a quoted command part may hold ':'. "*:'NoSupplementary'",
        '"*":"NoSupplementary"', "*:' NS'" and "'OracleV[C:]':NoSupplementary" bound while the refusal matched nothing. Differential over generated keys (8 command parts x 15
        parameter spellings for every parameter and alias of the script, plus foreign and common names) against an exact oracle, PowerShell's own binder on a function with the
        script's parameter names and aliases: every key the binder binds to one of them is refused by the script's own refusal block (taken from its syntax tree), and a
        foreign or common parameter spelled without a wildcard is not."""
        env = {**os.environ, "R4_DIFF_RUNNER": str(RUNNER)}
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", self._R4_DEFAULT_KEY_DIFF], capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=600, env=env, stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = json.loads(r.stdout.strip().splitlines()[-1])
        self.assertGreater(res["checked"], 4000, res)
        self.assertGreater(res["bound"], 1500, res)
        self.assertEqual(res["unsound"], [], res["unsound"][:40])
        self.assertEqual(res["overRefused"], [], res["overRefused"][:40])
        self.assertEqual(res["oracleError"], [], res["oracleError"][:40])

    def test_r3_pass7_a1_a_leg_set_under_an_explicit_backend_carries_the_canonical_backend(self) -> None:
        """r3 (adversary pass 7 A1 on 3ed29590): Get-DvLegSetPlan selects cells with a culture-aware match, so under -Backend CPU a set leg listing "c\\u00adpu" kept the
        spec's spelling as its backend: the offer read no block for it (NO_SUPPLEMENTARY_CRITERIA), the census left ultra-magnus out and the leg was launched under it. With an
        explicit backend every planned entry carries the canonical one."""
        d = self.mutated_runner("$here = $PSScriptRoot", "$here = $PSScriptRoot", 1).parent
        (d / "legs").mkdir()
        (d / "legsets").mkdir()
        spec = {**json.loads(self.specs[0].read_text(encoding="utf-8")), "legId": "shy-leg", "backends": ["c­pu"], "clipId": "M16-1243"}
        (d / "legs" / "shy-leg.json").write_text(json.dumps(spec), encoding="utf-8")
        (d / "legsets" / "shy-set.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": "shy-set", "card": spec["card"], "clipId": "M16-1243",
                                                                "legs": ["legs/shy-leg.json"]}), encoding="utf-8")
        blog = self.case / "p7a1-backend.log"
        rd = self.case / "lane-P7A1"
        args = self.chain_args(rd, [self.specs[0]], "-Backend", "CPU", runner=d / RUNNER.name)
        i = args.index("-LegSpec")
        args[i:i + 2] = ["-LegSet", "shy-set"]
        r = subprocess.run(args, capture_output=True, text=True, timeout=300, env=self.env(FAKE_LEG_BACKEND_LOG=str(blog)), stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        log = self.chain_log(rd)
        self.assertEqual([l for l in log if "NO_SUPPLEMENTARY_CRITERIA" in l or "BACKEND_NOT_IN_SPEC" in l], [], log)
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor", "ultra-magnus"], log)
        self.assertEqual([l.split()[-1] for l in blog.read_text(encoding="utf-8").splitlines()], ["[cpu]", "[cpu]"])
        self.assertTrue(all("c­pu" not in l for l in log), log)

    def test_r5_p9_a2_an_explicit_backend_plans_the_canonical_cell_whatever_spelling_the_spec_lists_first(self) -> None:
        """r5 (adversary pass 9 A2 on f9f3ea3a): the set planner kept the FIRST spelling of a backend across its specs (a case-insensitive -notin) and then selected cells with
        -ceq, so a spec listing ["CPU", "cpu"] made only a CPU cell and the chain's canonical -Backend cpu (also -Backend CPU, canonicalised) found none: CHAIN_USAGE, exit 2.
        An explicit backend now selects the specs that list it by the receipt's own membership rule (Test-DvLegSpecBackend) and the cell carries that backend."""
        for i, (backends, sel) in enumerate(((["CPU", "cpu"], "CPU"), (["CPU", "cpu"], "cpu"), (["cpu", "CPU"], "CPU"), (["Cpu", "c­pu"], "cpu"))):
            with self.subTest(backends=backends, sel=sel):
                d = self.mutated_runner("$here = $PSScriptRoot", "$here = $PSScriptRoot", 1).parent
                (d / "legs").mkdir()
                (d / "legsets").mkdir()
                spec = {**json.loads(self.specs[0].read_text(encoding="utf-8")), "legId": "edge-cpu", "backends": backends, "clipId": "M16-1243"}
                (d / "legs" / "edge-cpu.json").write_text(json.dumps(spec), encoding="utf-8")
                (d / "legsets" / "edge-set.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": "edge-set", "card": spec["card"], "clipId": "M16-1243",
                                                                        "legs": ["legs/edge-cpu.json"]}), encoding="utf-8")
                blog = self.case / f"p9a2-backend-{i}.log"
                rd = self.case / f"lane-P9A2-{i}"
                args = self.chain_args(rd, [self.specs[0]], "-Backend", sel, runner=d / RUNNER.name)
                j = args.index("-LegSpec")
                args[j:j + 2] = ["-LegSet", "edge-set"]
                r = subprocess.run(args, capture_output=True, text=True, timeout=300, env=self.env(FAKE_LEG_BACKEND_LOG=str(blog)), stdin=subprocess.DEVNULL)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertEqual([v for _, v, _ in self.starts()], ["bachelor", "ultra-magnus"], r.stdout + r.stderr)
                self.assertEqual([l.split()[-1] for l in blog.read_text(encoding="utf-8").splitlines()], ["[cpu]", "[cpu]"])
                self.leg_log.unlink(missing_ok=True)

    def test_r5_p9_a2_the_set_planner_selects_an_explicit_backend_by_the_receipt_membership_rule(self) -> None:
        """r5 (adversary pass 9 A2, class sweep, rule 4): a differential over generated backend lists (every ordered list of one or two of cpu, CPU, Cpu, c<U+00AD>pu, cuda, CUDA)
        and both canonical selections, against an exact oracle of the receipt membership rule (a member equals the selection once U+00AD, the one ignorable character in the
        set, is dropped; letter case counts): Get-DvLegSetPlan -Backend <sel> plans exactly one cell, carrying <sel>, when the oracle says the spec lists it, and refuses
        DVE_LEGSET_INVALID otherwise. Every caller with an explicit backend (the chain, the lease batch, Invoke-VenueLeg) reaches the plan through this one function."""
        spellings = ["cpu", "CPU", "Cpu", "c­pu", "cuda", "CUDA"]
        lists = [[a] for a in spellings] + [[a, b] for a in spellings for b in spellings]
        base = Path(tempfile.mkdtemp(prefix="p9a2-planner-", dir=self.case))
        (base / "legs").mkdir()
        (base / "legsets").mkdir()
        cases = []
        for k, bl in enumerate(lists):
            leg = f"case-{k}"
            spec = {**json.loads(self.specs[0].read_text(encoding="utf-8")), "legId": leg, "backends": bl, "clipId": "M16-1243"}
            (base / "legs" / f"{leg}.json").write_text(json.dumps(spec), encoding="utf-8")
            (base / "legsets" / f"set-{k}.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": f"set-{k}", "card": spec["card"], "clipId": "M16-1243",
                                                                        "legs": [f"legs/{leg}.json"]}), encoding="utf-8")
            for sel in ("cpu", "cuda"):
                cases.append({"k": k, "sel": sel, "set": str(base / "legsets" / f"set-{k}.json")})
        (base / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
        script = ("$ErrorActionPreference = 'Stop'\n"
                  "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)\n"
                  f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force\n"
                  f"$out = foreach ($c in @([IO.File]::ReadAllText('{base / 'cases.json'}') | ConvertFrom-Json)) {{\n"
                  "    try { $p = Get-DvLegSetPlan -LegSetPath $c.set -Backend $c.sel; [pscustomobject]@{ k = $c.k; sel = $c.sel; backends = @($p.plan | ForEach-Object { [string]$_.backend }); err = '' } }\n"
                  "    catch { [pscustomobject]@{ k = $c.k; sel = $c.sel; backends = @(); err = $_.Exception.Message } }\n"
                  "}\n"
                  "ConvertTo-Json -InputObject @($out) -Compress -Depth 4")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=600,
                           stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(r.stdout.strip().splitlines()[-1])
        self.assertEqual(len(got), len(cases))
        wrong = []
        for g in got:
            listed = any(e.replace("­", "") == g["sel"] for e in lists[g["k"]])
            if listed and (g["backends"] != [g["sel"]] or g["err"]):
                wrong.append((lists[g["k"]], g["sel"], g["backends"], g["err"][:80]))
            if not listed and (g["backends"] or "DVE_LEGSET_INVALID" not in g["err"]):
                wrong.append((lists[g["k"]], g["sel"], g["backends"], g["err"][:80]))
        self.assertEqual(wrong, [])
        self.assertGreater(sum(1 for g in got if g["backends"]), 30)

    def test_r6_p11_a1_an_explicit_backend_is_planned_as_its_canonical_name_for_every_spelling_the_callers_admit(self) -> None:
        """r6 (adversary pass 11 A1 on c51d89ee): with an explicit backend the set planner carried the CALLER's spelling into the cell. Invoke-VenueLeg and the lease batch pass
        their ValidateSet spelling ('c'+U+00AD+'pu', 'CPU' pass ValidateSet('cuda','cpu')), so the leg graded by $spec.criteria.<role>.<that spelling>, found no block and
        disagreed with the validator, which grades the backend the run derived (canonical). The planner now maps the selection to its canonical name the way ValidateSet and the
        chain do (the one of cuda, cpu that -eq it) and selects specs by the receipt membership rule on THAT name. Differential (rule 4): 42 generated backend lists x 10 selections
        against an exact oracle (canonical = the selection with U+00AD dropped, lower-cased, when that is cuda or cpu; listed = a member equals it once U+00AD is dropped, case
        counts): exactly one cell carrying the canonical name when listed, DVE_LEGSET_INVALID otherwise (a selection with no canonical name included)."""
        shy = "­"
        spellings = ["cpu", "CPU", "Cpu", f"c{shy}pu", "cuda", "CUDA"]
        lists = [[a] for a in spellings] + [[a, b] for a in spellings for b in spellings]
        selections = ["cpu", "CPU", "Cpu", f"c{shy}pu", f"C{shy}PU", "cuda", "CUDA", f"cu{shy}da", "gl", "cp"]
        base = Path(tempfile.mkdtemp(prefix="p11a1-planner-", dir=self.case))
        (base / "legs").mkdir()
        (base / "legsets").mkdir()
        cases = []
        for k, bl in enumerate(lists):
            leg = f"case-{k}"
            spec = {**json.loads(self.specs[0].read_text(encoding="utf-8")), "legId": leg, "backends": bl, "clipId": "M16-1243"}
            (base / "legs" / f"{leg}.json").write_text(json.dumps(spec), encoding="utf-8")
            (base / "legsets" / f"set-{k}.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": f"set-{k}", "card": spec["card"], "clipId": "M16-1243",
                                                                        "legs": [f"legs/{leg}.json"]}), encoding="utf-8")
            for sel in selections:
                cases.append({"k": k, "sel": sel, "set": str(base / "legsets" / f"set-{k}.json")})
        (base / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
        script = ("$ErrorActionPreference = 'Stop'\n"
                  "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)\n"
                  f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force\n"
                  f"$out = foreach ($c in @([IO.File]::ReadAllText('{base / 'cases.json'}') | ConvertFrom-Json)) {{\n"
                  "    try { $p = Get-DvLegSetPlan -LegSetPath $c.set -Backend $c.sel; [pscustomobject]@{ k = $c.k; sel = $c.sel; backends = @($p.plan | ForEach-Object { [string]$_.backend }); cells = @($p.cells | ForEach-Object { [string]$_.cellId }); err = '' } }\n"
                  "    catch { [pscustomobject]@{ k = $c.k; sel = $c.sel; backends = @(); cells = @(); err = $_.Exception.Message } }\n"
                  "}\n"
                  "ConvertTo-Json -InputObject @($out) -Compress -Depth 4")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=600,
                           stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(r.stdout.strip().splitlines()[-1])
        self.assertEqual(len(got), len(cases))
        wrong = []
        for g in got:
            plain = g["sel"].replace(shy, "").lower()
            canon = plain if plain in ("cuda", "cpu") else None
            listed = canon is not None and any(e.replace(shy, "") == canon for e in lists[g["k"]])
            if listed and (g["backends"] != [canon] or g["err"] or not all(c.startswith(canon + "-") for c in g["cells"])):
                wrong.append((lists[g["k"]], g["sel"], g["backends"], g["cells"], g["err"][:80]))
            if not listed and (g["backends"] or "DVE_LEGSET_INVALID" not in g["err"]):
                wrong.append((lists[g["k"]], g["sel"], g["backends"], g["cells"], g["err"][:80]))
        self.assertEqual(wrong, [])
        self.assertGreater(sum(1 for g in got if g["backends"]), 100)

    def test_r6_p12_a2_an_explicit_backend_still_refuses_a_set_whose_other_backend_cells_clash(self) -> None:
        """r6 (adversary pass 12 A2 on 8693e430): with an explicit backend the planner built only that backend's cells, so a set whose OTHER backend made one cell twice
        (cpu-one [cpu], cuda-one [cuda], cuda-two [cuda]: cuda-fullscreen-s1 twice) planned under -Backend cpu, where base refused it before its backend filter. The whole
        set is validated first (every backend's cells, unique ids), then the explicit backend's cells are planned. Differential (rule 4): every pair of one-spelling specs over
        cpu, CPU, c<U+00AD>pu, cuda, CUDA, with the second spec full screen or windowed, under no backend, cpu and cuda, against an exact oracle: the set is refused when the
        two specs share a backend (case and U+00AD ignored) and a display mode; otherwise an explicit backend plans the specs that list it by the receipt rule, canonically."""
        shy = "­"
        spellings = ["cpu", "CPU", f"c{shy}pu", "cuda", "CUDA"]
        base = Path(tempfile.mkdtemp(prefix="p12a2-planner-", dir=self.case))
        (base / "legs").mkdir()
        (base / "legsets").mkdir()
        tmpl = json.loads(self.specs[0].read_text(encoding="utf-8"))
        tmpl.pop("displayMode", None)
        cases, sets = [], []
        for k, (a, b, windowed) in enumerate((a, b, w) for a in spellings for b in spellings for w in (False, True)):
            legs = []
            for j, bl in enumerate((a, b)):
                leg = f"s{k}-leg{j}"
                spec = {**tmpl, "legId": leg, "backends": [bl], "clipId": "M16-1243"}
                if j == 1 and windowed:
                    spec["displayMode"] = "windowed"
                (base / "legs" / f"{leg}.json").write_text(json.dumps(spec), encoding="utf-8")
                legs.append(f"legs/{leg}.json")
            (base / "legsets" / f"set-{k}.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": f"set-{k}", "card": tmpl["card"], "clipId": "M16-1243",
                                                                        "legs": legs}), encoding="utf-8")
            sets.append((a, b, windowed))
            for sel in ("", "cpu", "cuda"):
                cases.append({"k": k, "sel": sel, "set": str(base / "legsets" / f"set-{k}.json")})
        # the adversary's own input: three specs, the cuda pair clashing, planned under -Backend cpu
        for j, (leg, bl) in enumerate((("adv-cpu-one", "cpu"), ("adv-cuda-one", "cuda"), ("adv-cuda-two", "cuda"))):
            (base / "legs" / f"{leg}.json").write_text(json.dumps({**tmpl, "legId": leg, "backends": [bl], "clipId": "M16-1243"}), encoding="utf-8")
        (base / "legsets" / "cell-clash.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": "cell-clash", "card": tmpl["card"], "clipId": "M16-1243",
                                                                       "legs": ["legs/adv-cpu-one.json", "legs/adv-cuda-one.json", "legs/adv-cuda-two.json"]}), encoding="utf-8")
        cases.append({"k": -1, "sel": "cpu", "set": str(base / "legsets" / "cell-clash.json")})
        (base / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
        script = ("$ErrorActionPreference = 'Stop'\n"
                  "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)\n"
                  f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force\n"
                  f"$out = foreach ($c in @([IO.File]::ReadAllText('{base / 'cases.json'}') | ConvertFrom-Json)) {{\n"
                  "    try { $p = Get-DvLegSetPlan -LegSetPath $c.set -Backend $c.sel; [pscustomobject]@{ k = $c.k; sel = $c.sel; backends = @($p.plan | ForEach-Object { [string]$_.backend }); err = '' } }\n"
                  "    catch { [pscustomobject]@{ k = $c.k; sel = $c.sel; backends = @(); err = $_.Exception.Message } }\n"
                  "}\n"
                  "ConvertTo-Json -InputObject @($out) -Compress -Depth 4")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=600,
                           stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(r.stdout.strip().splitlines()[-1])
        self.assertEqual(len(got), len(cases))
        adv = [g for g in got if g["k"] == -1]
        self.assertEqual(adv[0]["backends"], [], adv)
        self.assertIn("two legs of the set make the cell cuda-fullscreen-s1", adv[0]["err"], adv)
        wrong = []
        for g in (g for g in got if g["k"] >= 0):
            a, b, windowed = sets[g["k"]]
            norm = [x.replace(shy, "").lower() for x in (a, b)]
            clash = norm[0] == norm[1] and not windowed
            if clash:
                if g["backends"] or "two legs of the set make the cell" not in g["err"]:
                    wrong.append((a, b, windowed, g["sel"], g["backends"], g["err"][:80]))
                continue
            if not g["sel"]:
                if g["err"] or len(g["backends"]) != 2:
                    wrong.append((a, b, windowed, g["sel"], g["backends"], g["err"][:80]))
                continue
            n = sum(1 for x in (a, b) if x.replace(shy, "") == g["sel"])
            if n == 0:
                if g["backends"] or "DVE_LEGSET_INVALID" not in g["err"]:
                    wrong.append((a, b, windowed, g["sel"], g["backends"], g["err"][:80]))
            elif g["err"] or g["backends"] != [g["sel"]] * n:
                wrong.append((a, b, windowed, g["sel"], g["backends"], g["err"][:80]))
        self.assertEqual(wrong, [])
        self.assertGreater(sum(1 for g in got if "two legs of the set make the cell" in g["err"]), 20)

    def test_r6_p12_a1_a_caller_function_of_the_same_name_never_replaces_the_shared_helpers(self) -> None:
        """r6 (adversary pass 12 A1 on 8693e430): the offer (VenueChain.psm1 Get-VenueSupplementarySpecSkip) and the planner (DualVenueRunner.psm1 Get-DvLegSetPlan) imported
        their shared helper only when Get-Command found no command of that NAME, so a caller's global function of the same name (Test-DvLegSpecBackend returning $true;
        Get-VenuePlannedLegType returning 'export') answered instead: a spec listing only "CPU" was offered under cpu, which the receipt validator refuses, and a playback spec
        was planned as an export cell. Each module now imports its helper into its own scope once, whatever the session already names, and calls that one."""
        spec = json.loads(self.specs[0].read_text(encoding="utf-8"))
        spec["backends"] = ["CPU"]
        sp = self.case / "p12a1-spec.json"
        sp.write_text(json.dumps(spec), encoding="utf-8")
        offer = (f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force -DisableNameChecking\n"
                 "function global:Test-DvLegSpecBackend { param($Spec, $Backend) $true }\n"
                 f"Import-Module '{MODULE}' -Force -DisableNameChecking\n"
                 f"Import-Module '{DV / 'VenueLegSpecPreflight.psm1'}' -Force -DisableNameChecking\n"
                 f"$t = [IO.File]::ReadAllText('{sp}')\n"
                 "$r = Get-VenueSupplementarySpecSkip -SpecPath unused -SpecText $t -Backend cpu\n"
                 "\"skip=$r real=$(DualVenueRunner\\Test-DvLegSpecBackend -Spec ($t | ConvertFrom-Json) -Backend cpu)\"")
        self.assertEqual(pwsh_text(offer).strip().splitlines()[-1], "skip=BACKEND_NOT_IN_SPEC real=False")
        plan = ("function global:Get-VenuePlannedLegType { param($SpecText) 'export' }\n"
                f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force -DisableNameChecking\n"
                f"$p = Get-DvLegSetPlan -LegSetPath '{DV / 'legsets' / 'display-matrix.json'}' -Backend cpu\n"
                "'types=' + ((@($p.cells | ForEach-Object { [string]$_.plannedLegType }) | Sort-Object -Unique) -join ',') + ' export=' + @($p.cells | Where-Object { $_.cellId -like '*-export-*' }).Count")
        self.assertEqual(pwsh_text(plan).strip().splitlines()[-1], "types=playback export=0")

    def test_r6_p13_a1_a_backend_member_that_is_not_one_string_is_listed_by_no_reader(self) -> None:
        """r6 (adversary pass 13 A1 on 25daff76): Test-DvLegSpecBackend cast each member with [string], so backends [["cpu"]] listed cpu: the planner (explicit backend) and the
        offer admitted a spec the leg preflight refuses BAD_BACKEND. A member is a backend only when it IS one string. Generated members (strings, nested arrays, objects,
        booleans, numbers, null) against the exact oracle (isinstance str and equal once U+00AD is dropped): the membership function, the offer and the planner agree with it."""
        shy = "­"
        members = ["cpu", f"c{shy}pu", "CPU", ["cpu"], [["cpu"]], ["cpu", "cuda"], {"cpu": 1}, True, 1, None, "cuda", ""]
        tmpl = json.loads(self.specs[0].read_text(encoding="utf-8"))
        base = Path(tempfile.mkdtemp(prefix="p13a1-", dir=self.case))
        (base / "legs").mkdir()
        (base / "legsets").mkdir()
        rows = []
        for k, m in enumerate(members):
            leg = f"m{k}"
            spec = {**tmpl, "legId": leg, "backends": [m], "clipId": "M16-1243",
                    "criteria": {**tmpl.get("criteria", {}), "supplementary": {"cpu": []}}}
            (base / "legs" / f"{leg}.json").write_text(json.dumps(spec), encoding="utf-8")
            (base / "legsets" / f"set-{k}.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": f"set-{k}", "card": tmpl["card"], "clipId": "M16-1243",
                                                                        "legs": [f"legs/{leg}.json"]}), encoding="utf-8")
            rows.append({"k": k, "spec": str(base / "legs" / f"{leg}.json"), "set": str(base / "legsets" / f"set-{k}.json")})
        (base / "rows.json").write_text(json.dumps(rows), encoding="utf-8")
        script = ("$ErrorActionPreference = 'Stop'\n"
                  f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force -DisableNameChecking\n"
                  f"Import-Module '{MODULE}' -Force -DisableNameChecking\n"
                  f"$out = foreach ($r in @([IO.File]::ReadAllText('{base / 'rows.json'}') | ConvertFrom-Json)) {{\n"
                  "    $t = [IO.File]::ReadAllText($r.spec)\n"
                  "    $fn = [bool](Test-DvLegSpecBackend -Spec ($t | ConvertFrom-Json) -Backend cpu)\n"
                  "    $skip = [string](Get-VenueSupplementarySpecSkip -SpecPath unused -SpecText $t -Backend cpu)\n"
                  "    $planned = try { @((Get-DvLegSetPlan -LegSetPath $r.set -Backend cpu).plan).Count -gt 0 } catch { $false }\n"
                  "    [pscustomobject]@{ k = $r.k; fn = $fn; offer = ($skip -ne 'BACKEND_NOT_IN_SPEC'); planned = $planned }\n"
                  "}\n"
                  "ConvertTo-Json -InputObject @($out) -Compress")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300,
                           stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(r.stdout.strip().splitlines()[-1])
        wrong = []
        for g in got:
            m = members[g["k"]]
            want = isinstance(m, str) and m.replace(shy, "") == "cpu"
            # (a falsy member, null or "", is dropped by the offer before its membership test: pre-existing, ADVISORY 25daff76-A8; the function and the planner are pinned)
            want_offer = g["offer"] if m in (None, "") else want
            if (g["fn"], g["offer"], g["planned"]) != (want, want_offer, want):
                wrong.append((m, g))
        self.assertEqual(wrong, [])

    def test_r6_p13_a2_a_failed_helper_import_is_retried_once_the_sibling_is_there(self) -> None:
        """r6 (adversary pass 13 A2 on 25daff76): the module flag was set after a module-qualified Import-Module that, under ErrorActionPreference Continue, failed without
        terminating, so a sibling that was missing once stayed missing for the session. The flag is set only after an import that succeeded (-ErrorAction Stop), so a later
        call imports and answers. Both directions: the planner without VenueChain.psm1, the offer without DualVenueRunner.psm1."""
        mods = [p for p in DV.glob("*.psm1")]
        for withheld, call in (("VenueChain.psm1", "plan"), ("DualVenueRunner.psm1", "offer")):
            with self.subTest(withheld=withheld):
                d = Path(tempfile.mkdtemp(prefix="p13a2-", dir=self.case))
                for p in mods:
                    if p.name != withheld:
                        shutil.copy2(p, d / p.name)
                importer = "DualVenueRunner.psm1" if call == "plan" else "VenueChain.psm1"
                body = (f"$p = Get-DvLegSetPlan -LegSetPath '{DV / 'legsets' / 'display-matrix.json'}' -Backend cpu; 'R=' + ((@($p.cells | ForEach-Object {{ [string]$_.plannedLegType }}) | Sort-Object -Unique) -join ',')"
                        if call == "plan" else
                        "'R=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{\"backends\":[\"cpu\"],\"criteria\":{\"supplementary\":{\"cpu\":[]}}}')")
                script = ("$ErrorActionPreference = 'Continue'\n"
                          f"Import-Module '{d / importer}' -Force -DisableNameChecking\n"
                          f"try {{ {body} }} catch {{ 'FIRST_THREW' }}\n"
                          f"Copy-Item -LiteralPath '{DV / withheld}' -Destination '{d / withheld}'\n"
                          f"try {{ {body} }} catch {{ 'SECOND_THREW ' + $_.Exception.Message }}\n")
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8", errors="replace",
                                   timeout=300, stdin=subprocess.DEVNULL)
                last = [l for l in r.stdout.splitlines() if l.startswith(("R=", "SECOND_THREW", "FIRST_THREW"))]
                self.assertEqual(last[-1], "R=playback" if call == "plan" else "R=", r.stdout + r.stderr)

    def test_r6_p11_a1_invoke_venue_leg_plans_the_canonical_backend_for_an_admitted_spelling(self) -> None:
        """r6 (adversary pass 11 A1, its input end to end through a set caller): Invoke-VenueLeg -LegSet display-matrix -PlanOnly -Backend <spelling> plans every entry under
        the canonical backend for each spelling its ValidateSet admits ('c'+U+00AD+'pu', 'CPU', 'cpu'), so each leg child gets -Backend cpu and grades the criteria the
        validator grades. Plan-only: nothing is generated, probed or submitted."""
        leg = "'" + str(DV / "Invoke-VenueLeg.ps1").replace("'", "''") + "'"
        for expr in ("('c' + [char]0x00AD + 'pu')", "'CPU'", "'cpu'"):
            with self.subTest(backend=expr):
                cmd = f"& {leg} -LegSet display-matrix -PlanOnly -Backend {expr}; exit $LASTEXITCODE"
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], capture_output=True, text=True, encoding="utf-8", errors="replace",
                                   timeout=300, stdin=subprocess.DEVNULL)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                plan = [l for l in r.stdout.splitlines() if l.startswith("DVE_PLAN ")]
                self.assertGreater(len(plan), 0, r.stdout + r.stderr)
                self.assertEqual([l for l in plan if " backend=cpu " not in l or " cell=cpu-" not in l], [], r.stdout)

    def test_r5_p9_a1_a_self_erasing_script_block_default_is_still_refused(self) -> None:
        """r5 (adversary pass 9 A1 on f9f3ea3a): a script-block default runs while the binder applies it, so
        'Invoke-VenueChain.ps1:NoSupplementary' = { Clear-Variable -Name PSDefaultParameterValues -Scope Global; $true } bound -NoSupplementary and left an empty table
        for the scan to read: the offer was silently off. The refusal reads the binder's own record of the parameters it bound from defaults first (and refuses when that
        record cannot be read). Control: a self-erasing default for a common parameter ('*:Verbose') is not this script's to refuse, and the chain runs."""
        def q(s: str) -> str:
            return s if re.fullmatch(r"-[A-Za-z][A-Za-z0-9]*", s) else "'" + s.replace("'", "''") + "'"
        rows = (("'Invoke-VenueChain.ps1:NoSupplementary'] = { Clear-Variable -Name PSDefaultParameterValues -Scope Global; $true }", True),
                ("'*:SupplementaryMaxSec'] = { $global:PSDefaultParameterValues.Clear(); 14400 }", True),
                ("'Invoke-VenueChain.ps1:UnhealthyStreakStop'] = { Set-Variable -Name PSDefaultParameterValues -Scope Global -Value @{}; 0 }", True),
                # (the control names the script and clears without a cmdlet: '*:Verbose' with Clear-Variable in it applies to Clear-Variable too and recurses)
                ("'Invoke-VenueChain.ps1:Verbose'] = { $global:PSDefaultParameterValues.Clear(); $false }", False))
        for i, (default, refused) in enumerate(rows):
            with self.subTest(default=default):
                rd = self.case / f"lane-P9A1-{i}"
                args = self.chain_args(rd, [self.specs[0]], "-Backend", "cpu")
                cmd = f"$PSDefaultParameterValues[{default}; & " + " ".join(q(a) for a in args[5:]) + "; exit $LASTEXITCODE"
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], capture_output=True, text=True, timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                if refused:
                    self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
                    self.assertIn("CHAIN_USAGE CALLER_DEFAULT", r.stderr)
                    self.assertEqual(self.starts(), [])
                    self.assertEqual(self.quiet_calls(), [])
                else:
                    self.assertNotIn("CALLER_DEFAULT", r.stdout + r.stderr)
                    self.assertEqual([v for _, v, _ in self.starts()][:1], ["bachelor"], r.stdout + r.stderr)
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)

    def test_r5_p10_a1_a_permitted_default_that_removes_the_table_under_strict_mode_still_reaches_the_mode_body(self) -> None:
        """r5 (adversary pass 10 A1 on c3436b27): a common parameter's self-erasing default is permitted, but one that REMOVES the table
        ('Invoke-VenueChain.ps1:Verbose' = { Remove-Variable -Name PSDefaultParameterValues -Scope Global; $false }) under an inherited Set-StrictMode -Version Latest made the
        scan's `$null -ne $PSDefaultParameterValues` throw VariableIsUndefined before the mode body. The table is read through the session state API, so no table is no
        table. -ClaimStatus prints the claim status and exits 0; a removed table with no strict mode, and strict mode with no default, are the controls."""
        claims = Path(tempfile.mkdtemp(prefix="p10a1-claims-", dir=self.case))
        runner = "'" + str(RUNNER).replace("'", "''") + "'"
        tail = f"& {runner} -ClaimStatus -Venue bachelor -ClaimDir '{claims}'; exit $LASTEXITCODE"
        remove = "$PSDefaultParameterValues['Invoke-VenueChain.ps1:Verbose'] = { Remove-Variable -Name PSDefaultParameterValues -Scope Global; $false }; "
        for name, pre in (("strict+remove", "Set-StrictMode -Version Latest; " + remove), ("remove", remove), ("strict", "Set-StrictMode -Version Latest; ")):
            with self.subTest(case=name):
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", pre + tail], capture_output=True, text=True, timeout=300, env=self.env(),
                                   stdin=subprocess.DEVNULL)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertNotIn("CALLER_DEFAULT", r.stdout + r.stderr)
                self.assertNotIn("VariableIsUndefined", r.stdout + r.stderr)
                self.assertNotIn("has not been set", r.stdout + r.stderr)

    def test_r7_p14_a1_a_common_parameter_default_whose_quoted_command_part_holds_a_colon_and_a_bracket_runs(self) -> None:
        """r7 (adversary pass 14 A1 on aa2f71e2): the r4 superset read the text after EVERY ':' of a key as a candidate parameter part, so
        "'Invoke-VenueChain.ps[1:[]':Verbose" (the binder sets only the common -Verbose) gave the candidate "[]':Verbose", an invalid wildcard counted as a match, and the
        chain exited 2 CALLER_DEFAULT before its mode body. The parameter part is now the one PowerShell's own key parser reads. The adversary's input verbatim through
        -ClaimStatus (exit 0), a second common parameter under the same command part, and the controls: the script's own parameter under that command part (plain and as a
        quoted wildcard) is still refused."""
        claims = Path(tempfile.mkdtemp(prefix="p14a1-claims-", dir=self.case))
        runner = "'" + str(RUNNER).replace("'", "''") + "'"
        tail = f"& {runner} -ClaimStatus -Venue bachelor -ClaimDir '{claims}'; exit $LASTEXITCODE"
        rows = (("$PSDefaultParameterValues[\"'Invoke-VenueChain.ps[1:[]':Verbose\"] = $true; ", False),
                ("$PSDefaultParameterValues[\"'Invoke-VenueChain.ps[1:[]':ErrorAction\"] = 'Continue'; ", False),
                ("$PSDefaultParameterValues[\"'Invoke-VenueChain.ps[1:[]':NoSupplementary\"] = $true; ", True),
                ("$PSDefaultParameterValues[\"'Invoke-VenueChain.ps[1:[]':'NoSupp*'\"] = $true; ", True))
        for pre, refused in rows:
            with self.subTest(default=pre):
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", pre + tail], capture_output=True, text=True, timeout=300, env=self.env(),
                                   stdin=subprocess.DEVNULL)
                if refused:
                    self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
                    self.assertIn("CHAIN_USAGE CALLER_DEFAULT", r.stderr)
                else:
                    self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                    self.assertNotIn("CALLER_DEFAULT", r.stdout + r.stderr)

    def test_r7_p14_a1_caller_default_refusal_differential_over_command_parts_holding_a_colon_and_a_bracket(self) -> None:
        """r7 (adversary pass 14 A1, rule 4): the r4 differential (PowerShell's own binder on a function with the script's parameter names and aliases is the exact oracle)
        with command parts that hold ':' and '[' inside their quotes, the shape the r4 generator lacked: every key the binder binds to one of the script's parameters is
        refused, and a foreign or common parameter spelled without a wildcard is not (the r4 superset refused every such key)."""
        extra = "' * ', 'Oracle*', \"'OracleV[C:[]'\", \"'Oracl[e:[]VC'\", '\"OracleV[C:[]\"', \"'Or[a:[]cleV[C:[]'\", \"'*[:[]'\")"
        self.assertEqual(self._R4_DEFAULT_KEY_DIFF.count("' * ', 'Oracle*')"), 1)
        script = self._R4_DEFAULT_KEY_DIFF.replace("' * ', 'Oracle*')", extra)
        env = {**os.environ, "R4_DIFF_RUNNER": str(RUNNER)}
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=600, env=env, stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = json.loads(r.stdout.strip().splitlines()[-1])
        self.assertGreater(res["checked"], 6000, res)
        self.assertGreater(res["bound"], 2500, res)
        self.assertEqual(res["unsound"], [], res["unsound"][:40])
        self.assertEqual(res["overRefused"], [], res["overRefused"][:40])
        self.assertEqual(res["oracleError"], [], res["oracleError"][:40])

    def test_r7_p14_a2_a_sibling_without_the_helper_is_never_cached_and_only_this_modules_own_load_is_undone(self) -> None:
        """r7 (adversary pass 14 A2 on aa2f71e2): Import-Module returns without error when the sibling it loads lacks the -Function it names (an older DualVenueRunner.psm1
        beside this VenueChain.psm1), so the flag was set, the helper call failed, and every later call skipped the import, even once the sibling was corrected. The flag is now
        set only when the imported module exports the helper; otherwise the call throws VENUE_HELPER_MISSING with the flag unset, and a module that import itself loaded is
        removed again, so the next call reads the corrected file. A copy the CALLER loaded is never removed (a -Force re-import would remove it from the caller too). Both
        directions: the planner with a stub VenueChain.psm1, the offer with a stub DualVenueRunner.psm1; each with and without the caller preloading the stub."""
        mods = [p for p in DV.glob("*.psm1")]
        stub = "function Get-VenueStubOnly { 'stub' }\nExport-ModuleMember -Function Get-VenueStubOnly\n"
        for withheld, call in (("VenueChain.psm1", "plan"), ("DualVenueRunner.psm1", "offer")):
            for preloaded in (False, True):
                with self.subTest(withheld=withheld, preloaded=preloaded):
                    d = Path(tempfile.mkdtemp(prefix="p14a2-", dir=self.case))
                    for p in mods:
                        if p.name != withheld:
                            shutil.copy2(p, d / p.name)
                    (d / withheld).write_text(stub, encoding="utf-8")
                    importer = "DualVenueRunner.psm1" if call == "plan" else "VenueChain.psm1"
                    body = (f"$p = Get-DvLegSetPlan -LegSetPath '{DV / 'legsets' / 'display-matrix.json'}' -Backend cpu; 'R=' + ((@($p.cells | ForEach-Object {{ [string]$_.plannedLegType }}) | Sort-Object -Unique) -join ',')"
                            if call == "plan" else
                            "'R=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{\"backends\":[\"cpu\"],\"criteria\":{\"supplementary\":{\"cpu\":[]}}}')")
                    script = ("$ErrorActionPreference = 'Continue'\n"
                              + (f"Import-Module '{d / withheld}' -DisableNameChecking\n" if preloaded else "")
                              + f"Import-Module '{d / importer}' -Force -DisableNameChecking\n"
                              f"try {{ {body} }} catch {{ 'FIRST_THREW ' + $_.Exception.Message }}\n"
                              f"Copy-Item -LiteralPath '{DV / withheld}' -Destination '{d / withheld}' -Force\n"
                              f"try {{ {body} }} catch {{ 'SECOND_THREW ' + $_.Exception.Message }}\n"
                              "'STUB=' + [bool](Get-Command Get-VenueStubOnly -ErrorAction SilentlyContinue)\n")
                    r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                                       errors="replace", timeout=300, stdin=subprocess.DEVNULL)
                    lines = [l for l in r.stdout.splitlines() if l.startswith(("R=", "SECOND_THREW", "FIRST_THREW", "STUB="))]
                    self.assertEqual(len(lines), 3, r.stdout + r.stderr)
                    self.assertTrue(lines[0].startswith("FIRST_THREW ") and "VENUE_HELPER_MISSING" in lines[0], r.stdout + r.stderr)
                    if preloaded:
                        # the caller's own load stays (its stub command still resolves), so the stale copy answers the second call too, loudly
                        self.assertTrue(lines[1].startswith("SECOND_THREW ") and "VENUE_HELPER_MISSING" in lines[1], r.stdout + r.stderr)
                        self.assertEqual(lines[2], "STUB=True", r.stdout + r.stderr)
                    else:
                        self.assertEqual(lines[1], "R=playback" if call == "plan" else "R=", r.stdout + r.stderr)
                        self.assertEqual(lines[2], "STUB=False", r.stdout + r.stderr)

    def test_r7_p15_a1_a_caller_preload_under_a_prefix_never_reads_as_a_missing_helper(self) -> None:
        """r7 (adversary pass 15 A1 on 0c3164f1): the r7 pass-14 check asked the imported module's ExportedFunctions for the helper's NAME, but a module the caller had
        loaded with -Prefix lists its exports under the prefixed names, while the filtered import still installs the unprefixed helper here. The intact sibling was refused
        VENUE_HELPER_MISSING. The check is now that the helper, resolved from this module's scope, is a command OF the imported module. The adversary's input in both
        directions (prefixed preload of the sibling, then the importer), and a control without the prefix."""
        offer = "'R=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{\"backends\":[\"cpu\"],\"criteria\":{\"supplementary\":{\"cpu\":[]}}}')"
        plan = (f"$p = Get-DvLegSetPlan -LegSetPath '{DV / 'legsets' / 'display-matrix.json'}' -Backend cpu; "
                "'R=' + ((@($p.cells | ForEach-Object { [string]$_.plannedLegType }) | Sort-Object -Unique) -join ',')")
        for sibling, importer, body, want in (("VenueChain.psm1", "DualVenueRunner.psm1", plan, "R=playback"), ("DualVenueRunner.psm1", "VenueChain.psm1", offer, "R=")):
            for prefix in (" -Prefix Review", ""):
                with self.subTest(sibling=sibling, prefix=prefix):
                    script = (f"Import-Module '{DV / sibling}' -DisableNameChecking{prefix}\n"
                              f"Import-Module '{DV / importer}' -DisableNameChecking\n"
                              f"try {{ {body} }} catch {{ 'THREW ' + $_.Exception.Message }}\n")
                    r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                                       errors="replace", timeout=300, stdin=subprocess.DEVNULL)
                    lines = [l for l in r.stdout.splitlines() if l.startswith(("R=", "THREW"))]
                    self.assertEqual(lines, [want], r.stdout + r.stderr)

    def test_r7_p15_a2_a_missing_offer_helper_is_a_typed_skip_and_the_bachelor_leg_runs(self) -> None:
        """r7 (adversary pass 15 A2 on 0c3164f1): the chain's output census judged eligibility (Get-VenueSupplementarySpecSkip) outside Invoke-Supplementary's catch, so a
        mixed-revision DualVenueRunner.psm1 without Test-DvLegSpecBackend made the census throw VENUE_HELPER_MISSING and the chain ended before CHAIN_START: no Bachelor
        leg, no typed skip. The throw is kept and the run-time offer, inside the catch, records the typed SUPPLEMENTARY_ERROR skip (since r10, pass 21 A2, the census reads
        that stored error as never offered: test_r10_p21_a2_...). The fixture is the runner with its siblings, DualVenueRunner.psm1 no longer exporting the helper."""
        runner = self.mutated_runner("$here = $PSScriptRoot", "$here = $PSScriptRoot", 1)
        dvr = runner.parent / "DualVenueRunner.psm1"
        text = dvr.read_text(encoding="utf-8")
        anchor = "Export-ModuleMember -Function Test-DvOrdinalIn, Test-DvLegSpecBackend, "
        self.assertEqual(text.count(anchor), 1)
        dvr.write_text(text.replace(anchor, "Export-ModuleMember -Function Test-DvOrdinalIn, "), encoding="utf-8")
        rd = self.case / "lane-P15A2"
        r = self.run_chain(rd, [self.specs[0]], runner=runner)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "bachelor")], r.stdout + r.stderr)
        res = chain_result(r.stdout)
        self.assertEqual([l["status"] for l in res["legs"]], ["RAN"])
        sup = res["supplementary"]
        self.assertEqual([(s["status"], s["reason"]) for s in sup], [("SKIPPED", "SUPPLEMENTARY_ERROR")], sup)
        self.assertIn("VENUE_HELPER_MISSING", sup[0]["detail"])
        self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [], "ultra-magnus was probed for an offer nobody could judge")
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())

    def test_r8_p16_a1_a_leg_without_a_supplementary_block_needs_no_offer_helper_and_its_chain_runs(self) -> None:
        """r8 (adversary pass 16 A1 on cf9a7d16): Get-VenueSupplementarySpecSkip judged membership (which needs the shared helper) before it looked for the leg's
        supplementary block, so with a mixed-revision DualVenueRunner.psm1 that no longer exports Test-DvLegSpecBackend a leg with NO block threw; the census counts a throw
        as "may be offered" (r7; r10 pass 21 A2 reads a stored error as never offered) and listed ultra-magnus's claim file as a chain output, so a leg spec sitting at that path ended a Bachelor-only chain LEG_SPEC_IS_CHAIN_OUTPUT
        before CHAIN_START. The block is looked up first: no block is NO_SUPPLEMENTARY_CRITERIA without the helper, as on base. The adversary's input (the spec at
        <ClaimDir>\\ultra-magnus.claim.json, criteria.supplementary {}), the helper-level reading with a stub sibling, and the control with the intact sibling."""
        stub = "function Get-VenueStubOnly { 'stub' }\nExport-ModuleMember -Function Get-VenueStubOnly\n"
        d = Path(tempfile.mkdtemp(prefix="p16a1-", dir=self.case))
        for p in DV.glob("*.psm1"):
            if p.name != "DualVenueRunner.psm1":
                shutil.copy2(p, d / p.name)
        (d / "DualVenueRunner.psm1").write_text(stub, encoding="utf-8")
        texts = {"none": '{"backends":["cpu"],"criteria":{"supplementary":{}}}', "nocrit": '{"backends":["cpu"]}', "other": '{"backends":["cpu"],"criteria":{"supplementary":{"cuda":[]}}}'}
        body = "".join(f"try {{ '{k}=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{v}') }} catch {{ '{k}=THREW ' + $_.Exception.Message }}\n" for k, v in texts.items())
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", f"Import-Module '{d / 'VenueChain.psm1'}' -Force -DisableNameChecking\n" + body],
                           capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, stdin=subprocess.DEVNULL)
        self.assertEqual([l for l in r.stdout.splitlines() if "=" in l], [f"{k}=NO_SUPPLEMENTARY_CRITERIA" for k in texts], r.stdout + r.stderr)
        for mutate in (True, False):
            with self.subTest(helper_missing=mutate):
                runner = self.mutated_runner("$here = $PSScriptRoot", "$here = $PSScriptRoot", 1)
                if mutate:
                    dvr = runner.parent / "DualVenueRunner.psm1"
                    text = dvr.read_text(encoding="utf-8")
                    anchor = "Export-ModuleMember -Function Test-DvOrdinalIn, Test-DvLegSpecBackend, "
                    self.assertEqual(text.count(anchor), 1)
                    dvr.write_text(text.replace(anchor, "Export-ModuleMember -Function Test-DvOrdinalIn, "), encoding="utf-8")
                self.claims.mkdir(parents=True, exist_ok=True)
                at_claim = self.claims / "ultra-magnus.claim.json"
                at_claim.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "p16a1", "criteria": {"acceptance": {"cpu": []}, "supplementary": {}}}), encoding="utf-8")
                rd = self.case / f"lane-P16A1-{int(mutate)}"
                r = self.run_chain(rd, [at_claim], "-Backend", "cpu", runner=runner)
                self.assertNotIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stdout + r.stderr)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertEqual([(l, v) for l, v, _ in self.starts()], [("ultra-magnus.claim.json", "bachelor")], r.stdout + r.stderr)
                res = chain_result(r.stdout)
                self.assertEqual([l["status"] for l in res["legs"]], ["RAN"])
                self.assertEqual([(s["status"], s["reason"]) for s in res["supplementary"]], [("SKIPPED", "NO_SUPPLEMENTARY_CRITERIA")], res["supplementary"])
                self.assertTrue(at_claim.exists(), "the judged spec at the ultra-magnus claim path was deleted")
                self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [])
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)

    def test_r8_p16_a2_a_dot_sourced_chain_is_refused_before_it_assigns_anything_and_an_ampersand_call_keeps_the_callers_table(self) -> None:
        """(r9, adversary pass 19 A2: "anything" is what the script BODY assigns; PowerShell's binder writes the bound parameters into a dot-sourcing caller's scope before the
        body's first statement, a boundary no in-script check can move, documented at the guard in Invoke-VenueChain.ps1.)
        r8 (adversary pass 16 A2 on cf9a7d16): dot-sourced, the chain's scope is its caller's, so `$PSDefaultParameterValues = @{}` cleared the caller's table, and under a
        caller's AllScope,ReadOnly table it was a terminating variable-write error before -ClaimStatus printed anything. A dot-sourced run is refused CHAIN_USAGE DOT_SOURCED
        (exit 2) before any assignment. Controls: run with `&`, an AllScope and an AllScope,ReadOnly caller table holding an unrelated default ('Select-Object:Skip' = 1)
        is shadowed in the script's own scope: -ClaimStatus exits 0 and the caller's table still holds its entry (measured on PowerShell 7.6.11; the pass's claim that
        AllScope alone lets `&` clear the caller's table does not reproduce)."""
        claims = Path(tempfile.mkdtemp(prefix="p16a2-claims-", dir=self.case))
        runner = "'" + str(RUNNER).replace("'", "''") + "'"
        seed = "$PSDefaultParameterValues['Select-Object:Skip'] = 1; "
        for opts in ("", "Set-Variable -Name PSDefaultParameterValues -Option AllScope; ", "Set-Variable -Name PSDefaultParameterValues -Option AllScope,ReadOnly; "):
            for call in (".", "&"):
                with self.subTest(opts=opts, call=call):
                    cmd = (seed + opts + f"Register-EngineEvent -SourceIdentifier PowerShell.Exiting -Action {{ [Console]::Out.WriteLine('EXIT_TABLE=' + $global:PSDefaultParameterValues.Count) }} | Out-Null; "
                           f"try {{ {call} {runner} -ClaimStatus -Venue bachelor -ClaimDir '{claims}' }} catch {{ [Console]::Out.WriteLine('THREW ' + $_.Exception.Message) }}; "
                           "[Console]::Out.WriteLine('AFTER_TABLE=' + $PSDefaultParameterValues.Count); exit $LASTEXITCODE")
                    r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], capture_output=True, text=True, encoding="utf-8", errors="replace",
                                       timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                    self.assertNotIn("THREW", r.stdout, r.stdout + r.stderr)
                    self.assertNotIn("read-only or constant", r.stdout + r.stderr)
                    if call == ".":
                        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
                        self.assertIn("CHAIN_USAGE DOT_SOURCED", r.stderr)
                        self.assertNotIn("CLAIM_STATUS", r.stdout)
                    else:
                        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                        self.assertNotIn("DOT_SOURCED", r.stderr)
                        self.assertIn("AFTER_TABLE=1", r.stdout, r.stdout + r.stderr)

    def test_r8_p16_a3_a_scalar_backends_lists_nothing_and_is_refused_by_the_shape_predicate(self) -> None:
        """r8 (adversary pass 16 A3 on cf9a7d16): Test-DvLegSpecBackend read `backends` through @(), so the scalar "backends": "cpu" (the schema's items live in an array)
        listed cpu for the planner, the offer and the receipt binder, and Get-DvLegSpecShapeRefusal let it through to every @() reader (the leg, the shared preflight, the
        lease batch). A value that is not an array lists nothing, and a present non-array is refused by the shape predicate. The adversary's input (the committed
        m16-1243-display-fullscreen-s1.json with "backends": "cpu") against all three, and the unchanged spec as the control."""
        spec = json.loads((DV / "legs" / "m16-1243-display-fullscreen-s1.json").read_text(encoding="utf-8"))
        rows = []
        for name, value in (("scalar", "cpu"), ("control", spec["backends"])):
            s = {**spec, "backends": value, "criteria": {**spec.get("criteria", {}), "supplementary": {"cpu": []}}}
            rows.append((name, json.dumps(s)))
        script = (f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force -DisableNameChecking\nImport-Module '{MODULE}' -Force -DisableNameChecking\n"
                  + "".join(f"$t = @'\n{t}\n'@\n$o = $t | ConvertFrom-Json\n'{n} member=' + [bool](Test-DvLegSpecBackend -Spec $o -Backend cpu) + ' offer=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText $t) + ' shape=' + [bool]([string](Get-DvLegSpecShapeRefusal -Spec $o) -like '*backends must be a JSON array*')\n" for n, t in rows))
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8", errors="replace",
                           timeout=300, stdin=subprocess.DEVNULL)
        got = [l for l in r.stdout.splitlines() if " member=" in l]
        self.assertEqual(got, ["scalar member=False offer=BACKEND_NOT_IN_SPEC shape=True", "control member=True offer= shape=False"], r.stdout + r.stderr)

    def test_r8_p16_a3_membership_offer_and_shape_differential_over_generated_backends_values(self) -> None:
        """r8 (adversary pass 16 A3 + advisory A5, rule 4): generated `backends` values (absent, scalars of every JSON type, lists of zero to two members drawn from strings,
        a nested list, booleans, null and a number) for -Backend cpu and cuda, against an exact oracle: the spec lists the backend iff `backends` is a JSON array holding that
        exact string; the offer (a spec carrying a supplementary block for the backend) is $null iff the spec lists it, else BACKEND_NOT_IN_SPEC (A5: [false], [null], [] and
        no backends were offered); the shape predicate refuses `backends` iff it is present, not null and not an array."""
        absent = object()
        pool = ["cpu", "cuda", "CPU", " cpu", "", ["cpu"], True, False, None, 1]
        values: list = [absent, "cpu", "cuda", "", True, 1, None, {"cpu": "cpu"}]
        values += [[]] + [[a] for a in pool] + [[a, b] for a in pool for b in pool]
        cases = []
        for v in values:
            for be in ("cpu", "cuda"):
                spec = {"legId": "diff", "criteria": {"supplementary": {be: []}}}
                if v is not absent:
                    spec["backends"] = v
                member = isinstance(v, list) and any(type(e) is str and e == be for e in v)
                cases.append({"text": json.dumps(spec), "backend": be, "member": member, "offer": "" if member else "BACKEND_NOT_IN_SPEC",
                              "shape": v is not absent and v is not None and not isinstance(v, list)})
        case_file = self.case / "p16-diff-cases.json"
        case_file.write_text(json.dumps([{"text": c["text"], "backend": c["backend"]} for c in cases]), encoding="utf-8")
        script = (f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force -DisableNameChecking\nImport-Module '{MODULE}' -Force -DisableNameChecking\n"
                  f"$cases = [IO.File]::ReadAllText('{case_file}') | ConvertFrom-Json\n"
                  "$out = foreach ($c in $cases) { $o = $c.text | ConvertFrom-Json; [pscustomobject]@{ member = [bool](Test-DvLegSpecBackend -Spec $o -Backend $c.backend); "
                  "offer = [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend $c.backend -SpecText $c.text); "
                  "shape = [bool]([string](Get-DvLegSpecShapeRefusal -Spec $o) -like '*backends must be a JSON array*') } }\n"
                  "'RESULT=' + (ConvertTo-Json -InputObject @($out) -Compress -Depth 3)\n")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8", errors="replace",
                           timeout=600, stdin=subprocess.DEVNULL)
        line = [l for l in r.stdout.splitlines() if l.startswith("RESULT=")]
        self.assertEqual(len(line), 1, r.stdout + r.stderr)
        got = json.loads(line[0][len("RESULT="):])
        self.assertEqual(len(got), len(cases))
        self.assertGreater(len(cases), 200)
        bad = [(c["text"], c["backend"], g, {k: c[k] for k in ("member", "offer", "shape")}) for c, g in zip(cases, got)
               if (g["member"], g["offer"], g["shape"]) != (c["member"], c["offer"], c["shape"])]
        self.assertEqual(bad, [], bad[:20])

    def test_r8_p17_a2_an_unusable_supplementary_block_is_a_skip_even_without_the_offer_helper(self) -> None:
        """r8 (adversary pass 17 A2 on 40b35857): the pass-16 fix counted a PRESENT block property as a block, so criteria.supplementary.cpu = null (or [null], a scalar, an
        object, a malformed criterion) still let a missing helper's VENUE_HELPER_MISSING escape, and the census then listed ultra-magnus's claim file. The block's verdict is
        judged first (Get-VenueSupplementaryBlockSkip): an unusable block is NO_SUPPLEMENTARY_CRITERIA with or without the helper; a usable one still throws without it."""
        stub = "function Get-VenueStubOnly { 'stub' }\nExport-ModuleMember -Function Get-VenueStubOnly\n"
        d = Path(tempfile.mkdtemp(prefix="p17a2-", dir=self.case))
        for p in DV.glob("*.psm1"):
            if p.name != "DualVenueRunner.psm1":
                shutil.copy2(p, d / p.name)
        (d / "DualVenueRunner.psm1").write_text(stub, encoding="utf-8")
        blocks = {"null": None, "nulls": [None], "scalar": "x", "object": {}, "nometric": [{"op": "eq", "value": 1}], "badop": [{"metric": "m", "op": "zz", "value": 1}]}
        body = "".join(f"try {{ '{k}=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{json.dumps({'backends': ['cpu'], 'criteria': {'supplementary': {'cpu': v}}})}') }} catch {{ '{k}=THREW' }}\n"
                       for k, v in blocks.items())
        body += "try { 'usable=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{\"backends\":[\"cpu\"],\"criteria\":{\"supplementary\":{\"cpu\":[]}}}') } catch { 'usable=THREW' }\n"
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", f"Import-Module '{d / 'VenueChain.psm1'}' -Force -DisableNameChecking\n" + body],
                           capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, stdin=subprocess.DEVNULL)
        self.assertEqual([l for l in r.stdout.splitlines() if "=" in l], [f"{k}=NO_SUPPLEMENTARY_CRITERIA" for k in blocks] + ["usable=THREW"], r.stdout + r.stderr)

    def test_r8_p17_a3_a_scalar_backends_spec_refuses_the_whole_set_with_and_without_an_explicit_backend(self) -> None:
        """r8 (adversary pass 17 A3 on 40b35857): the whole-set walk read backends through @() (the scalar "cpu" made a cpu cell) while the explicit selection (the receipt
        membership rule) dropped that spec silently, so -Backend cpu planned a set without it and exit 0. A spec whose backends is present and not an array refuses the set
        DVE_LEGSET_INVALID, with -Backend cpu and with no backend; the unchanged set is the control."""
        tmp = Path(tempfile.mkdtemp(prefix="p17a3-", dir=self.case))
        root = tmp / "dual-venue"
        shutil.copytree(DV, root)
        spec_path = root / "legs" / "m16-1243-display-windowed-s2.json"
        spec = json.loads(spec_path.read_text(encoding="utf-8"))
        for name, mutate in (("control", False), ("scalar", True)):
            if mutate:
                spec_path.write_text(json.dumps({**spec, "backends": "cpu"}, indent=2), encoding="utf-8")
            for backend in ("cpu", ""):
                with self.subTest(case=name, backend=backend):
                    script = (f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force -DisableNameChecking\n"
                              f"try {{ $p = Get-DvLegSetPlan -LegSetPath '{root / 'legsets' / 'display-matrix.json'}'" + (f" -Backend {backend}" if backend else "")
                              + "; 'CELLS=' + @($p.cells).Count } catch { 'THREW ' + $_.Exception.Message }\n")
                    r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                                       errors="replace", timeout=300, stdin=subprocess.DEVNULL)
                    lines = [l for l in r.stdout.splitlines() if l.startswith(("CELLS=", "THREW"))]
                    self.assertEqual(len(lines), 1, r.stdout + r.stderr)
                    if mutate:
                        self.assertTrue(lines[0].startswith("THREW DVE_LEGSET_INVALID") and "not a JSON array" in lines[0], lines[0])
                    else:
                        self.assertEqual(lines[0], "CELLS=6" if backend else "CELLS=12", r.stdout + r.stderr)

    def test_r8_p17_a4_a_callers_alias_of_a_proved_helper_never_answers_for_it(self) -> None:
        """r8 (adversary pass 17 A4 on 40b35857): the helper imports proved the module FUNCTION (GetCommand with CommandTypes Function) but then called it by NAME, and a
        caller's alias outranks every function in PowerShell's command lookup: an alias Test-DvLegSpecBackend -> a caller function returning $false made the offer
        BACKEND_NOT_IN_SPEC for a listed backend, and the planner's explicit selection and planned-type reader followed the same name. Each now invokes the proved function
        object. The adversary's input on the offer, the planner's explicit selection and the planner's Get-VenuePlannedLegType; each also without the alias (control)."""
        offer = "'R=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{\"backends\":[\"cpu\"],\"criteria\":{\"supplementary\":{\"cpu\":[]}}}')"
        plan = (f"$p = Get-DvLegSetPlan -LegSetPath '{DV / 'legsets' / 'display-matrix.json'}' -Backend cpu; "
                "'R=' + @($p.cells).Count + ':' + ((@($p.cells | ForEach-Object { [string]$_.plannedLegType }) | Sort-Object -Unique) -join ',')")
        rows = (("Test-DvLegSpecBackend", "function global:Test-CallerBackend { param($Spec, $Backend) $false }", "Test-CallerBackend", "VenueChain.psm1", offer, "R="),
                ("Test-DvLegSpecBackend", "function global:Test-CallerBackend { param($Spec, $Backend) $false }", "Test-CallerBackend", "DualVenueRunner.psm1", plan, "R=6:playback"),
                ("Get-VenuePlannedLegType", "function global:Get-CallerType { param($SpecText) 'unknown' }", "Get-CallerType", "DualVenueRunner.psm1", plan, "R=6:playback"))
        for name, fn, target, importer, body, want in rows:
            for aliased in (True, False):
                with self.subTest(name=name, importer=importer, aliased=aliased):
                    script = ((f"{fn}\nSet-Alias -Name {name} -Value {target} -Scope Global\n" if aliased else "")
                              + f"Import-Module '{DV / importer}' -Force -DisableNameChecking\n"
                              f"try {{ {body} }} catch {{ 'THREW ' + $_.Exception.Message }}\n")
                    r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                                       errors="replace", timeout=300, stdin=subprocess.DEVNULL)
                    self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("R=", "THREW"))], [want], r.stdout + r.stderr)

    def test_r9_the_proved_helpers_keep_dualvenuerunner_a_provable_splice_source(self) -> None:
        """r9 (r8 fast-suites on c6c7d7ca, test_attr3_spliced_body_scan.py::SplicedBodyScanOnRealSourcesTests, 4 failed): DualVenueRunner.psm1 is a splice source, and the
        splice scan treats ANY reference to the session-state API in it ($ExecutionContext, .InvokeCommand) as a route that can rebind $PSDefaultParameterValues or
        $PSScriptRoot, so every Get-AttrCudaEmbeddedFunctionSource call in the file became 'unproven-binding'. r7/r8's proved-helper lookups used
        $ExecutionContext.InvokeCommand.GetCommand; they now read the module-scope function drive (${function:<name>}), which resolves functions only (never an alias)
        in this module's scope first. The oracle is the scanner itself on this one source: no 'splice' and no 'unproven-binding' violation."""
        scanner = ROOT / "tools" / "repo_hygiene" / "attr3_publish_write_scan.ps1"
        source = DV / "DualVenueRunner.psm1"
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(scanner), "-SpliceSource", str(source)],
                           capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=600, stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout[-4000:] + r.stderr[-4000:])
        result = json.loads(r.stdout)
        self.assertGreater(len(result["spliced"]), 0, "the single-source scan enumerated no spliced bodies")
        bad = [{k: v.get(k) for k in ("rule", "token", "line", "text", "reason")} for v in result["splicedViolations"]
               if v["rule"] == "splice" or "unproven-binding" in (v["rule"], v["token"])]
        self.assertEqual(bad, [], json.dumps(bad, indent=1)[:6000])
        code = "\n".join(l for l in source.read_text(encoding="utf-8").splitlines() if not l.lstrip().startswith("#"))
        self.assertNotIn("$ExecutionContext", code)
        self.assertIn("$script:DvLegSpecBackendCommand = ${function:Test-DvLegSpecBackend}", code)
        self.assertIn("$dvCmd = ${function:Get-VenuePlannedLegType}", code)

    def test_r9_p19_a1_one_offer_decision_per_entry_serves_the_census_and_the_launch(self) -> None:
        """r9 (adversary pass 19 A1 on 487a4515): the chain asked Get-VenueSupplementarySpecSkip BY NAME three times for one entry (the census's $suppPossible, the census's
        per-entry venue alternation, the run-time offer), so a caller's global alias of the name could answer eligible, ineligible, eligible: ultra-magnus was claimed, the
        entry's ultra-magnus sheet names were left out of the output census, and the offer then ran a leg that force-copies its sheet onto a spec hard-linked at such a name.
        The chain now resolves the helper once as the function object of the VenueChain.psm1 it imported, and judges each entry ONCE; the census and the launch read that one
        decision. The adversary's input (an in-process & call, the alias flipping on call 2), an alias that always answers ineligible, and no alias (control): each refuses the
        plan LEG_SPEC_IS_CHAIN_OUTPUT (exit 2) before any leg starts, and the alias is never consulted."""
        spa = self.specs[0]
        flip = ("function global:Get-P19Skip { param($SpecPath, $Backend, $SpecText) $global:p19n++; if ($global:p19n -eq 2) { 'NO_SUPPLEMENTARY_CRITERIA' } "
                "else { VenueChain\\Get-VenueSupplementarySpecSkip -SpecPath $SpecPath -Backend $Backend -SpecText $SpecText } }\n")
        never = "function global:Get-P19Skip { param($SpecPath, $Backend, $SpecText) $global:p19n++; 'NO_SUPPLEMENTARY_CRITERIA' }\n"
        for i, (mode, fn) in enumerate((("flip", flip), ("never", never), ("none", ""))):
            with self.subTest(alias=mode):
                self.leg_log.unlink(missing_ok=True)   # each subtest reads its own starts, whatever an earlier one left
                d = self.case / f"p19a1-{i}"
                d.mkdir()
                sheets = d / "sheets"
                sheets.mkdir()
                os.link(spa, sheets / "sheet-sp-a-ultra-magnus-cpu-cinematic.png")
                args = self.chain_args(d / "lane", [spa], "-Backend", "cpu", "-SheetCopyDir", str(sheets))
                # parameter names bare (a quoted '-Venue' is a positional string), every value single-quoted
                quoted = " ".join(a if re.fullmatch(r"-[A-Za-z][A-Za-z0-9]*", a) else "'" + a.replace("'", "''") + "'" for a in args[args.index("-File") + 2:])
                script = ("$global:p19n = 0\n" + (fn + "Set-Alias -Name Get-VenueSupplementarySpecSkip -Value Get-P19Skip -Scope Global\n" if fn else "")
                          + f"& '{RUNNER}' {quoted}\n'EXIT=' + $LASTEXITCODE\n'CALLS=' + $global:p19n\n")
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                lines = [l for l in r.stdout.splitlines() if l.startswith(("EXIT=", "CALLS="))]
                self.assertEqual(lines, ["EXIT=2", "CALLS=0"], r.stdout[-3000:] + r.stderr[-3000:])
                self.assertIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr)
                self.assertEqual(self.starts(), [], "no leg starts on a refused plan")
                self.leg_log.unlink(missing_ok=True)

    def _p20_inproc(self, runner: Path, specs: list[Path], prelude: str, *extra: str, rd: Path) -> subprocess.CompletedProcess:
        args = self.chain_args(rd, specs, *extra, runner=runner)
        quoted = " ".join(a if re.fullmatch(r"-[A-Za-z][A-Za-z0-9]*", a) else "'" + a.replace("'", "''") + "'" for a in args[args.index("-File") + 2:])
        script = "$global:p20n = 0\n" + prelude + f"& '{runner}' {quoted}\n'EXIT=' + $LASTEXITCODE\n'CALLS=' + $global:p20n\n"
        return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                              errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)

    def test_r9_p20_a1_the_census_reads_the_stored_decision_never_a_script_function_by_name(self) -> None:
        """r9 (adversary pass 20 A1 on 7748bfd4): the one decision per entry was read through the script function Test-ChainSuppCensusEligible BY NAME at the claim census and
        again at the entry's venue alternation, so a caller's global alias of THAT name (true, then false) split the census again. Each entry's decision is now computed once
        before the census into a table, and the claim census, the alternation and the launch read the table (no function call, no pipeline cmdlet). The adversary's input
        (the alias flipping on call 2) and a control without the alias: both refuse the plan LEG_SPEC_IS_CHAIN_OUTPUT with the alias never consulted."""
        spa = self.specs[0]
        flip = ("function global:Test-P20Census { param($Entry) $global:p20n++; $global:p20n -eq 1 }\n"
                "Set-Alias -Name Test-ChainSuppCensusEligible -Value Test-P20Census -Scope Global\n")
        for i, prelude in enumerate((flip, "")):
            with self.subTest(alias=bool(prelude)):
                self.leg_log.unlink(missing_ok=True)
                d = self.case / f"p20a1-{i}"
                (d / "sheets").mkdir(parents=True)
                os.link(spa, d / "sheets" / "sheet-sp-a-ultra-magnus-cpu-cinematic.png")
                r = self._p20_inproc(RUNNER, [spa], prelude, "-Backend", "cpu", "-SheetCopyDir", str(d / "sheets"), rd=d / "lane")
                self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("EXIT=", "CALLS="))], ["EXIT=2", "CALLS=0"], r.stdout[-3000:] + r.stderr[-3000:])
                self.assertIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr)
                self.assertEqual(self.starts(), [], "no leg starts on a refused plan")

    def test_r9_p20_a2_a_sibling_without_the_offer_helper_never_resolves_a_callers_function(self) -> None:
        """r9 (adversary pass 20 A2 on 7748bfd4): read from the module's function drive, the offer helper of a sibling VenueChain.psm1 that has none fell through to the
        caller's GLOBAL function of the same name, whose empty answer admitted the offer. The helper is accepted only when it is a function OF the module just imported
        (.Module is that module object); otherwise each decision is VENUE_HELPER_MISSING: the Bachelor leg runs and the offer is one typed SUPPLEMENTARY_ERROR skip, with no
        ultra-magnus claim or start. The adversary's input (stubbed sibling, a caller global function answering nothing) and the intact sibling with the same caller function
        (control: the module's own helper answers, the offer runs)."""
        fn = "function global:Get-VenueSupplementarySpecSkip { param($SpecPath, $Backend, $SpecText) $global:p20n++ }\n"
        for stub in (True, False):
            with self.subTest(stub=stub):
                self.leg_log.unlink(missing_ok=True)
                self.quiet_log.unlink(missing_ok=True)
                runner = self.mutated_runner("$here = $PSScriptRoot", "$here = $PSScriptRoot", 1)
                if stub:
                    vc = runner.parent / "VenueChain.psm1"
                    text = vc.read_text(encoding="utf-8")
                    for old, new in (("function Get-VenueSupplementarySpecSkip {", "function Get-VenueSupplementarySpecSkipGone {"),
                                     ("Get-VenueSupplementarySpecSkip, Get-VenueSupplementaryIdle", "Get-VenueSupplementaryIdle")):
                        self.assertEqual(text.count(old), 1, old)
                        text = text.replace(old, new)
                    vc.write_text(text, encoding="utf-8")
                rd = self.case / f"lane-P20A2-{int(stub)}"
                r = self._p20_inproc(runner, [self.specs[0]], fn, rd=rd)
                self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("EXIT=", "CALLS="))], ["EXIT=0", "CALLS=0"], r.stdout[-3000:] + r.stderr[-3000:])
                sup = chain_result(r.stdout)["supplementary"]
                if stub:
                    self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "bachelor")], r.stdout[-3000:])
                    self.assertEqual([(s["status"], s["reason"]) for s in sup], [("SKIPPED", "SUPPLEMENTARY_ERROR")], sup)
                    self.assertIn("VENUE_HELPER_MISSING", sup[0]["detail"])
                    self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [])
                else:
                    self.assertEqual([(l, v) for l, v, _ in self.starts()], [("sp-a.json", "bachelor"), ("sp-a.json", "ultra-magnus")], r.stdout[-3000:])

    def test_r10_p21_a2_a_stored_offer_error_is_never_offered_so_it_lists_no_ultra_magnus_output(self) -> None:
        """r10 (adversary pass 21 A2 on 26c4724b): the decision table kept a stored offer error (VENUE_HELPER_MISSING: a sibling without the helper, or a helper that throws)
        as eligible for the census, so ultra-magnus's claim file was listed as a chain output and a judged spec sitting at that path ended the chain LEG_SPEC_IS_CHAIN_OUTPUT
        before CHAIN_START, although the run-time offer always re-throws that stored error as one final SUPPLEMENTARY_ERROR skip and never claims ultra-magnus. A stored error
        is now ineligible for the census. Rows: the adversary's input (a VenueChain.psm1 sibling without the helper, a caller global function of its name, the spec at
        <ClaimDir>\\ultra-magnus.claim.json with criteria.supplementary {}); the same with a usable cpu block; a DualVenueRunner.psm1 sibling whose missing
        Test-DvLegSpecBackend makes the helper throw; and the control (intact siblings, usable block): a real offer still lists the path and refuses the plan."""
        fn = "function global:Get-VenueSupplementarySpecSkip { param($SpecPath, $Backend, $SpecText) $global:p20n++ }\n"
        rows = (("vc-missing-empty-block", "VenueChain.psm1", {}), ("vc-missing-usable", "VenueChain.psm1", {"cpu": []}),
                ("dvr-throws-usable", "DualVenueRunner.psm1", {"cpu": []}), ("control-usable", "", {"cpu": []}))
        for i, (name, stub, block) in enumerate(rows):
            with self.subTest(row=name):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                runner = self.mutated_runner("$here = $PSScriptRoot", "$here = $PSScriptRoot", 1)
                if stub == "VenueChain.psm1":
                    vc = runner.parent / "VenueChain.psm1"
                    text = vc.read_text(encoding="utf-8")
                    for old, new in (("function Get-VenueSupplementarySpecSkip {", "function Get-VenueSupplementarySpecSkipGone {"),
                                     ("Get-VenueSupplementarySpecSkip, Get-VenueSupplementaryIdle", "Get-VenueSupplementaryIdle")):
                        self.assertEqual(text.count(old), 1, old)
                        text = text.replace(old, new)
                    vc.write_text(text, encoding="utf-8")
                elif stub == "DualVenueRunner.psm1":
                    dvr = runner.parent / "DualVenueRunner.psm1"
                    text = dvr.read_text(encoding="utf-8")
                    anchor = "Export-ModuleMember -Function Test-DvOrdinalIn, Test-DvLegSpecBackend, "
                    self.assertEqual(text.count(anchor), 1)
                    dvr.write_text(text.replace(anchor, "Export-ModuleMember -Function Test-DvOrdinalIn, "), encoding="utf-8")
                self.claims.mkdir(parents=True, exist_ok=True)
                at_claim = self.claims / "ultra-magnus.claim.json"
                spec_text = json.dumps({**SUPP_SPEC_BASE, "legId": "p21a2", "criteria": {"acceptance": {"cpu": []}, "supplementary": block}})
                at_claim.write_text(spec_text, encoding="utf-8")
                r = self._p20_inproc(runner, [at_claim], fn, "-Backend", "cpu", "-SupplementaryHeldSec", "0", rd=self.case / f"lane-P21A2-{i}")
                out = r.stdout[-3000:] + r.stderr[-3000:]
                self.assertEqual(at_claim.read_text(encoding="utf-8"), spec_text, "the judged spec at the ultra-magnus claim path was replaced or deleted")
                self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [], out)
                if stub:
                    self.assertNotIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stdout + r.stderr)
                    self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("EXIT=", "CALLS="))], ["EXIT=0", "CALLS=0"], out)
                    self.assertEqual([(l, v) for l, v, _ in self.starts()], [("ultra-magnus.claim.json", "bachelor")], out)
                    res = chain_result(r.stdout)
                    self.assertEqual([l["status"] for l in res["legs"]], ["RAN"])
                    self.assertEqual([(s["status"], s["reason"]) for s in res["supplementary"]], [("SKIPPED", "SUPPLEMENTARY_ERROR")], res["supplementary"])
                    self.assertIn("VENUE_HELPER_MISSING", res["supplementary"][0]["detail"])
                else:
                    self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("EXIT=", "CALLS="))], ["EXIT=2", "CALLS=0"], out)
                    self.assertIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr)
                    self.assertEqual(self.starts(), [], "no leg starts on a refused plan")
                at_claim.unlink(missing_ok=True)

    def test_r10_p22_a1_the_offer_helper_calls_its_own_functions_and_cmdlets_never_a_callers_alias(self) -> None:
        """r10 (adversary pass 22 A1 on ee3ab711): Get-VenueSupplementarySpecSkip called its own module's Get-VenueSupplementaryBlockSkip (and ConvertFrom-VenueLegSpecText, and
        the ConvertFrom-Json / Get-Command / Where-Object cmdlets) BY NAME, and a caller's global alias outranks every function and cmdlet in PowerShell's command lookup: an alias
        answering $null for the block made criteria.supplementary.cpu = null an offer, the census listed ultra-magnus's claim file and a judged spec there ended the chain
        LEG_SPEC_IS_CHAIN_OUTPUT before CHAIN_START. The helper now invokes its module's function objects (${function:...}) and module-qualified cmdlets.
        (1) The chain, in process: the adversary's input and no alias (control) each run the Bachelor leg with one NO_SUPPLEMENTARY_CRITERIA skip, the spec intact and the
        alias never consulted. (A cmdlet alias set by the caller would answer the chain's own planner too, so the cmdlet rows are judged at the helper, below.)
        (2) The helper, imported with a caller alias of each name it resolves (its two module functions, ConvertFrom-Json, Get-Command, Where-Object) and with none: an unusable
        block (cpu null) is NO_SUPPLEMENTARY_CRITERIA, a usable one (one criterion) is eligible (''), and no alias is ever called."""
        for i, alias in enumerate(("Get-VenueSupplementaryBlockSkip", "")):
            with self.subTest(chain_alias=alias or "none"):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                self.claims.mkdir(parents=True, exist_ok=True)
                at_claim = self.claims / "ultra-magnus.claim.json"
                spec_text = json.dumps({**SUPP_SPEC_BASE, "legId": "p22a1", "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": None}}})
                at_claim.write_text(spec_text, encoding="utf-8")
                prelude = ("function global:Get-P22Alias { param($Block) $global:p20n++; $null }\n"
                           f"Set-Alias -Name {alias} -Value Get-P22Alias -Scope Global\n") if alias else ""
                r = self._p20_inproc(RUNNER, [at_claim], prelude, "-Backend", "cpu", "-SupplementaryHeldSec", "0", rd=self.case / f"lane-P22A1-{i}")
                out = r.stdout[-3000:] + r.stderr[-3000:]
                self.assertNotIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stdout + r.stderr)
                self.assertEqual(at_claim.read_text(encoding="utf-8"), spec_text, "the judged spec at the ultra-magnus claim path was replaced or deleted")
                self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("EXIT=", "CALLS="))], ["EXIT=0", "CALLS=0"], out)
                self.assertEqual([(l, v) for l, v, _ in self.starts()], [("ultra-magnus.claim.json", "bachelor")], out)
                res = chain_result(r.stdout)
                self.assertEqual([(s["status"], s["reason"]) for s in res["supplementary"]], [("SKIPPED", "NO_SUPPLEMENTARY_CRITERIA")], res["supplementary"])
                self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [], out)
                at_claim.unlink(missing_ok=True)
        usable_obj = ("[pscustomobject]@{ backends = @('cpu'); criteria = [pscustomobject]@{ supplementary = [pscustomobject]@{ "
                      "cpu = @([pscustomobject]@{ metric = 'm'; op = 'eq'; value = 1 }) } } }")
        fns = {
            "Get-VenueSupplementaryBlockSkip": "function global:Get-P22Alias { param($Block) $global:p20n++; $null }",
            "ConvertFrom-VenueLegSpecText": "function global:Get-P22Alias { param($Text) $global:p20n++; " + usable_obj + " }",
            "ConvertFrom-Json": ("function global:Get-P22Alias { param([Parameter(ValueFromPipeline)]$InputObject, $DateKind, $Depth, [switch]$AsHashtable) "
                                 "process { $global:p20n++; " + usable_obj + " } }"),
            "Get-Command": "function global:Get-P22Alias { param([Parameter(Position = 0)]$Name) $global:p20n++; [pscustomobject]@{ Parameters = @{ DateKind = 1 } } }",
            "Where-Object": "function global:Get-P22Alias { param([Parameter(ValueFromPipeline)]$InputObject, [Parameter(Position = 0)]$FilterScript) process { $global:p20n++; 'x' } }",
            # (the alias answers, and counts, only the offer's import path; the imported module's own load-time Join-Path, exposure-bands.json, gets the real answer)
            "Join-Path": ("function global:Get-P22Alias { param([Parameter(Position = 0)]$Path, [Parameter(Position = 1)]$ChildPath) "
                          "if ([string]$ChildPath -ceq 'DualVenueRunner.psm1') { $global:p20n++; 'C:\\p22-no-such-dir\\DualVenueRunner.psm1' } "
                          "else { Microsoft.PowerShell.Management\\Join-Path $Path $ChildPath } }"),
            "": "",
        }
        null_text = '{"backends":["cpu"],"criteria":{"supplementary":{"cpu":null}}}'
        usable_text = '{"backends":["cpu"],"criteria":{"supplementary":{"cpu":[{"metric":"m","op":"eq","value":1}]}}}'
        for alias, fn in fns.items():
            with self.subTest(helper_alias=alias or "none"):
                script = (f"Import-Module '{DV / 'VenueChain.psm1'}' -Force -DisableNameChecking\n$global:p20n = 0\n"
                          + (f"{fn}\nSet-Alias -Name {alias} -Value Get-P22Alias -Scope Global\n" if alias else "")
                          + f"try {{ 'NULL=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{null_text}') }} catch {{ 'NULL=THREW ' + $_.Exception.Message }}\n"
                          f"try {{ 'USABLE=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{usable_text}') }} catch {{ 'USABLE=THREW ' + $_.Exception.Message }}\n"
                          "'CALLS=' + $global:p20n\n")
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", timeout=300, stdin=subprocess.DEVNULL)
                self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("NULL=", "USABLE=", "CALLS="))],
                                 ["NULL=NO_SUPPLEMENTARY_CRITERIA", "USABLE=", "CALLS=0"], r.stdout + r.stderr)

    def test_r11_p24_a1_the_offer_runs_cmdlet_objects_never_a_qualified_name_a_caller_can_alias(self) -> None:
        """r11 (adversary pass 24 A1 on 5ac93861): r10 module-qualified every cmdlet the offer helper ran, but a qualified name is itself a command name a caller can alias (an
        alias NAMED 'Microsoft.PowerShell.Utility\\ConvertFrom-Json' outranks the cmdlet), so the alias parsed the offer's spec: criteria.supplementary {} read as a usable cpu
        block, the census listed ultra-magnus's claim file and the chain refused LEG_SPEC_IS_CHAIN_OUTPUT before CHAIN_START. Each cmdlet the offer (and the chain's helper
        lookup) runs is now a CmdletInfo built from its implementing type and invoked as an object (no command lookup at all), Where-Object is a foreach loop and Join-Path
        is [IO.Path]::Combine.
        (1) The chain, in process: the adversary's input (the qualified ConvertFrom-Json alias; the spec at <ClaimDir>\\ultra-magnus.claim.json with criteria.supplementary {}),
        a qualified Get-Module alias (the chain's helper lookup) and no alias (control): the Bachelor leg runs with one NO_SUPPLEMENTARY_CRITERIA skip, the spec is intact and
        no alias is ever called.
        (2) The helper, with a caller alias of each qualified cmdlet name it ran and with none: an unusable block (cpu null) and the adversary's empty block are
        NO_SUPPLEMENTARY_CRITERIA, a usable block is eligible (''), and no alias is ever called.
        (3) The helper's code (comments aside) names no cmdlet by a qualified name, no Where-Object, Join-Path or Get-Command."""
        usable_obj = ("[pscustomobject]@{ backends = @('cpu'); criteria = [pscustomobject]@{ supplementary = [pscustomobject]@{ "
                      "cpu = @([pscustomobject]@{ metric = 'm'; op = 'eq'; value = 1 }) } } }")
        cfj = ("function global:Get-P24Alias { [CmdletBinding()] param([Parameter(ValueFromPipeline)][string]$InputObject, [string]$DateKind) "
               "process { $global:p20n++; " + usable_obj + " } }")
        count_only = "function global:Get-P24Alias { param([Parameter(ValueFromRemainingArguments)]$Rest) $global:p20n++ }"
        chain_rows = (("Microsoft.PowerShell.Utility\\ConvertFrom-Json", cfj), ("Microsoft.PowerShell.Core\\Get-Module", count_only), ("", ""))
        for i, (alias, fn) in enumerate(chain_rows):
            with self.subTest(chain_alias=alias or "none"):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                self.claims.mkdir(parents=True, exist_ok=True)
                at_claim = self.claims / "ultra-magnus.claim.json"
                spec_text = json.dumps({**SUPP_SPEC_BASE, "legId": "r10alias", "criteria": {"acceptance": {"cpu": []}, "supplementary": {}}})
                at_claim.write_text(spec_text, encoding="utf-8")
                prelude = f"{fn}\nSet-Alias -Name '{alias}' -Value Get-P24Alias -Scope Global\n" if alias else ""
                r = self._p20_inproc(RUNNER, [at_claim], prelude, "-Backend", "cpu", "-SupplementaryHeldSec", "0", rd=self.case / f"lane-P24A1-{i}")
                out = r.stdout[-3000:] + r.stderr[-3000:]
                self.assertNotIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stdout + r.stderr)
                self.assertEqual(at_claim.read_text(encoding="utf-8"), spec_text, "the judged spec at the ultra-magnus claim path was replaced or deleted")
                self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("EXIT=", "CALLS="))], ["EXIT=0", "CALLS=0"], out)
                self.assertEqual([(l, v) for l, v, _ in self.starts()], [("ultra-magnus.claim.json", "bachelor")], out)
                res = chain_result(r.stdout)
                self.assertEqual([(s["status"], s["reason"]) for s in res["supplementary"]], [("SKIPPED", "NO_SUPPLEMENTARY_CRITERIA")], res["supplementary"])
                self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [], out)
                at_claim.unlink(missing_ok=True)
        fns = {
            "Microsoft.PowerShell.Utility\\ConvertFrom-Json": cfj,
            "Microsoft.PowerShell.Core\\Get-Command": "function global:Get-P24Alias { param([Parameter(Position = 0)]$Name) $global:p20n++; [pscustomobject]@{ Parameters = @{ DateKind = 1 } } }",
            "Microsoft.PowerShell.Core\\Where-Object": ("function global:Get-P24Alias { param([Parameter(ValueFromPipeline)]$InputObject, [Parameter(Position = 0)]$FilterScript) "
                                                       "process { $global:p20n++; 'x' } }"),
            # (the alias answers, and counts, only the offer's import path; any other join gets the path [IO.Path]::Combine builds, never a recursive call of the alias)
            "Microsoft.PowerShell.Management\\Join-Path": ("function global:Get-P24Alias { param([Parameter(Position = 0)]$Path, [Parameter(Position = 1)]$ChildPath) "
                                                           "if ([string]$ChildPath -ceq 'DualVenueRunner.psm1') { $global:p20n++; 'C:\\p24-no-such-dir\\DualVenueRunner.psm1' } "
                                                           "else { [IO.Path]::Combine([string]$Path, [string]$ChildPath) } }"),
            "Microsoft.PowerShell.Core\\Import-Module": count_only,
            "Microsoft.PowerShell.Core\\Get-Module": count_only,
            "": "",
        }
        null_text = '{"backends":["cpu"],"criteria":{"supplementary":{"cpu":null}}}'
        empty_text = json.dumps({**SUPP_SPEC_BASE, "legId": "r10alias", "criteria": {"acceptance": {"cpu": []}, "supplementary": {}}})
        usable_text = '{"backends":["cpu"],"criteria":{"supplementary":{"cpu":[{"metric":"m","op":"eq","value":1}]}}}'
        for alias, fn in fns.items():
            with self.subTest(helper_alias=alias or "none"):
                script = (f"Import-Module '{DV / 'VenueChain.psm1'}' -Force -DisableNameChecking\n$global:p20n = 0\n"
                          + (f"{fn}\nSet-Alias -Name '{alias}' -Value Get-P24Alias -Scope Global\n" if alias else "")
                          + f"try {{ 'NULL=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{null_text}') }} catch {{ 'NULL=THREW ' + $_.Exception.Message }}\n"
                          f"try {{ 'EMPTY=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{empty_text}') }} catch {{ 'EMPTY=THREW ' + $_.Exception.Message }}\n"
                          f"try {{ 'USABLE=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{usable_text}') }} catch {{ 'USABLE=THREW ' + $_.Exception.Message }}\n"
                          "'CALLS=' + $global:p20n\n")
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", timeout=300, stdin=subprocess.DEVNULL)
                self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("NULL=", "EMPTY=", "USABLE=", "CALLS="))],
                                 ["NULL=NO_SUPPLEMENTARY_CRITERIA", "EMPTY=NO_SUPPLEMENTARY_CRITERIA", "USABLE=", "CALLS=0"], r.stdout + r.stderr)
        text = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        start, end = text.index("function ConvertFrom-VenueLegSpecText {"), text.index("function Get-VenueSupplementaryIdle {")
        code = "\n".join(l for l in text[start:end].splitlines() if not l.lstrip().startswith("#"))
        for needle in ("Microsoft.PowerShell.", "Where-Object", "Join-Path", "Get-Command"):
            self.assertNotIn(needle, code, needle)

    def test_r11_p24_a2_the_set_planner_imports_its_sibling_by_path_never_through_a_callers_command_name(self) -> None:
        """r11 (adversary pass 24 A2 on 5ac93861): Get-DvLegSetPlan built its VenueChain.psm1 import path with Join-Path BY NAME, so a caller's alias of Join-Path chose the
        file imported: with that path absent a valid tracked set failed planning (the chain, the scalar leg matrix and the lease batch all call this planner). Its
        module-qualified Get-Module / Import-Module / Remove-Module were aliasable names too (pass 24 A1's class). The path is now [IO.Path]::Combine and each cmdlet a
        CmdletInfo object. The adversary's input (VenueChain.psm1 and DualVenueRunner.psm1 imported, then a global Join-Path alias that redirects only the sibling path), a
        qualified Join-Path, Import-Module or Get-Module alias, and no alias (control, first): each plans the display-matrix set for cpu with the control's leg count, and no
        alias is ever called for the sibling import."""
        join = ("function global:Get-P24Alias { param([Parameter(Position = 0)]$Path, [Parameter(Position = 1)]$ChildPath) "
                "if ([string]$ChildPath -ceq 'VenueChain.psm1') { $global:p20n++; 'C:\\r10-absent\\VenueChain.psm1' } "
                "else { [IO.Path]::Combine([string]$Path, [string]$ChildPath) } }")
        count_only = "function global:Get-P24Alias { param([Parameter(ValueFromRemainingArguments)]$Rest) $global:p20n++ }"
        rows = (("", ""), ("Join-Path", join), ("Microsoft.PowerShell.Management\\Join-Path", join),
                ("Microsoft.PowerShell.Core\\Import-Module", count_only), ("Microsoft.PowerShell.Core\\Get-Module", count_only))
        control = None
        for alias, fn in rows:
            with self.subTest(alias=alias or "none"):
                script = (f"Import-Module '{DV / 'VenueChain.psm1'}' -DisableNameChecking\nImport-Module '{DV / 'DualVenueRunner.psm1'}' -DisableNameChecking\n$global:p20n = 0\n"
                          + (f"{fn}\nSet-Alias -Name '{alias}' -Value Get-P24Alias -Scope Global\n" if alias else "")
                          + f"try {{ $p = Get-DvLegSetPlan -LegSetPath '{DV / 'legsets' / 'display-matrix.json'}' -Backend cpu -Repeats 1; 'PLANNED=' + @($p.plan).Count }} "
                          "catch { 'PLANNED=THREW ' + $_.Exception.Message }\n'CALLS=' + $global:p20n\n")
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", timeout=300, cwd=str(ROOT), stdin=subprocess.DEVNULL)
                got = [l for l in r.stdout.splitlines() if l.startswith(("PLANNED=", "CALLS="))]
                if control is None:
                    self.assertRegex(got[0] if got else "", r"^PLANNED=[1-9][0-9]*$", r.stdout + r.stderr)
                    control = got[0]
                self.assertEqual(got, [control, "CALLS=0"], r.stdout[-3000:] + r.stderr[-3000:])

    def test_r12_every_cmdlet_object_type_resolves_in_a_fresh_process(self) -> None:
        """r12: r11's cmdlet objects named ConvertFrom-Json's implementing type as a type LITERAL, but that type lives in Microsoft.PowerShell.Commands.Utility, which pwsh
        loads lazily: in a fresh process that had not loaded it yet when VenueChain.psm1 was imported, the literal was $null, the CmdletInfo was $null and every offer read
        SPEC_UNREADABLE (2 of 8 fresh processes on the lane host). The type is now taken from that assembly loaded by its name.
        (1) Every type literal `[Microsoft.PowerShell.Commands.<X>]` in the code (comments aside) of the three files that build cmdlet objects resolves to a type of
        System.Management.Automation, the engine assembly, which is always loaded before any script runs.
        (2) Twelve fresh processes, each recording whether the Utility assembly was loaded before the import: every one parses the offer's specs (the null block and the
        adversary's empty block read NO_SUPPLEMENTARY_CRITERIA, a usable block is eligible), whichever state it started in."""
        literal = re.compile(r"\[(Microsoft\.PowerShell\.Commands\.[A-Za-z]+)\]")
        names: set[str] = set()
        for leaf in ("VenueChain.psm1", "DualVenueRunner.psm1", "Invoke-VenueChain.ps1"):
            code = "\n".join(l for l in (DV / leaf).read_text(encoding="utf-8").splitlines() if not l.lstrip().startswith("#"))
            names.update(literal.findall(code))
        self.assertIn("Microsoft.PowerShell.Commands.GetModuleCommand", names)
        script = ("[void][System.Reflection.Assembly]::Load('Microsoft.PowerShell.Commands.Utility')\n"
                  + "".join(f"'{n}=' + ([type]'{n}').Assembly.GetName().Name\n" for n in sorted(names)))
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=300, stdin=subprocess.DEVNULL)
        self.assertEqual(sorted(l for l in r.stdout.splitlines() if "=" in l), sorted(f"{n}=System.Management.Automation" for n in names), r.stdout + r.stderr)
        null_text = '{"backends":["cpu"],"criteria":{"supplementary":{"cpu":null}}}'
        empty_text = json.dumps({**SUPP_SPEC_BASE, "legId": "r10alias", "criteria": {"acceptance": {"cpu": []}, "supplementary": {}}})
        usable_text = '{"backends":["cpu"],"criteria":{"supplementary":{"cpu":[{"metric":"m","op":"eq","value":1}]}}}'
        probe = ("$pre = [AppDomain]::CurrentDomain.GetAssemblies().GetName().Name -contains 'Microsoft.PowerShell.Commands.Utility'\n"
                 f"Import-Module '{DV / 'VenueChain.psm1'}' -Force -DisableNameChecking\n"
                 "'PRE=' + $pre\n"
                 f"try {{ 'NULL=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{null_text}') }} catch {{ 'NULL=THREW ' + $_.Exception.Message }}\n"
                 f"try {{ 'EMPTY=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{empty_text}') }} catch {{ 'EMPTY=THREW ' + $_.Exception.Message }}\n"
                 f"try {{ 'USABLE=' + [string](Get-VenueSupplementarySpecSkip -SpecPath unused -Backend cpu -SpecText '{usable_text}') }} catch {{ 'USABLE=THREW ' + $_.Exception.Message }}\n")
        for i in range(12):
            with self.subTest(process=i):
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", probe], capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", timeout=300, stdin=subprocess.DEVNULL)
                got = [l for l in r.stdout.splitlines() if l.startswith(("NULL=", "EMPTY=", "USABLE="))]
                self.assertEqual(got, ["NULL=NO_SUPPLEMENTARY_CRITERIA", "EMPTY=NO_SUPPLEMENTARY_CRITERIA", "USABLE="],
                                 " ".join(l for l in r.stdout.splitlines() if l.startswith("PRE=")) + "\n" + r.stdout[-2000:] + r.stderr[-2000:])

    def test_r12_p25_a2_the_chain_imports_its_offer_helper_from_the_path_it_proves(self) -> None:
        """r12 (adversary pass 25 A2 on e05110b3): the chain imported VenueChain.psm1 through Join-Path BY NAME and then proved the helper against [IO.Path]::Combine of the
        same leaf, so a caller's global Join-Path alias that answered a byte-identical mirror (siblings beside it) made the import load the mirror, the proof refuse it, and an
        eligible offer read VENUE_HELPER_MISSING (a SUPPLEMENTARY_ERROR at run time) where base offered it. The import now uses the path the proof uses. The adversary's input
        (a Join-Path alias answering the mirror only for <runner dir> + VenueChain.psm1), the qualified spelling of the alias, and no alias (control, first): the same starts
        and supplementary statuses as the control, no VENUE_HELPER_MISSING, and the alias never answers the chain's own module path."""
        mirror = copy_with_siblings(MODULE, Path(tempfile.mkdtemp(prefix="p25a2-", dir=self.case)) / "dv-mirror")
        self.assertEqual(mirror.read_bytes(), MODULE.read_bytes())
        join = ("function global:Get-P25Join { param([Parameter(Position = 0)]$Path, [Parameter(Position = 1)]$ChildPath) "
                f"if ([string]$ChildPath -ceq 'VenueChain.psm1' -and [string]$Path -ieq '{DV}') {{ $global:p20n++; '{mirror}' }} "
                "else { [IO.Path]::Combine([string]$Path, [string]$ChildPath) } }")
        # r12 (adversary pass 26 A3 on 7979cc29): an Import-Module alias whose wrapper runs the real cmdlet (-Global, the import flags kept) and substitutes the mirror only
        # for the runner's own VenueChain.psm1; every other import is forwarded unchanged
        imp = ("function global:Get-P25Join { param([Parameter(Position = 0)]$Name, [switch]$Force, [switch]$DisableNameChecking, [string[]]$Function) "
               f"$n = [string]$Name; if ($n -ieq '{DV / 'VenueChain.psm1'}') {{ $global:p20n++; $n = '{mirror}' }} "
               "$a = @{ Name = $n; Global = $true; Force = $Force; DisableNameChecking = $DisableNameChecking }; if ($Function) { $a.Function = $Function }; "
               "Microsoft.PowerShell.Core\\Import-Module @a }")
        control = None
        for i, (alias, fn) in enumerate((("", ""), ("Join-Path", join), ("Microsoft.PowerShell.Management\\Join-Path", join), ("Import-Module", imp))):
            with self.subTest(alias=alias or "none"):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                prelude = f"{fn}\nSet-Alias -Name '{alias}' -Value Get-P25Join -Scope Global\n" if alias else ""
                r = self._p20_inproc(RUNNER, [self.specs[0]], prelude, "-Backend", "cpu", rd=self.case / f"lane-P25A2-{i}")
                out = r.stdout[-3000:] + r.stderr[-3000:]
                self.assertNotIn("VENUE_HELPER_MISSING", r.stdout + r.stderr)
                self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("EXIT=", "CALLS="))], ["EXIT=0", "CALLS=0"], out)
                res = chain_result(r.stdout)
                got = ([(l, v) for l, v, _ in self.starts()], [(s["status"], s.get("reason")) for s in res["supplementary"]])
                if control is None:
                    self.assertIn(("sp-a.json", "ultra-magnus"), got[0], out)
                    control = got
                self.assertEqual(got, control, out)

    def test_r12_p26_a2_a_derived_backend_the_receipt_cannot_bind_is_never_offered(self) -> None:
        """r12 (adversary pass 26 A2 on 7979cc29): with no -Backend the leg runs the spec's first member verbatim and the receipt validator compares it ordinally with the
        job summary's canonical backend, so backends ["CPU"] (criteria under "CPU") can never yield a valid receipt; the offer derived CPU and called it eligible. A derived
        member that is not exactly 'cuda' or 'cpu' is BACKEND_NOT_IN_SPEC. Controls: ["cpu"] and ["cuda", "cpu"] derive a canonical member and are offered; an explicit
        -Backend cpu (the chain's canonical spelling) keeps its rule.
        r13 (pass 28 A1 on 800dc433, reversing pass 27 A1): "exactly" stays ORDINAL. ["c<U+00AD>pu"] passes the receipt's -ceq backend test, but the leg grades the raw key's
        block and the validator the canonical key's, so it is BACKEND_NOT_IN_SPEC (test_r13_p28_a1_...)."""
        def spec(backends: list, key: str) -> dict:
            return {**SUPP_SPEC_BASE, "legId": "p26a2", "backends": backends, "criteria": {"acceptance": {key: []}, "supplementary": {key: []}}}
        rows = [(spec(["CPU"], "CPU"), "''"), (spec(["Cpu"], "Cpu"), "''"), (spec(["c­pu"], "c­pu"), "''"),
                (spec(["cpu"], "cpu"), "''"), (spec(["cuda", "cpu"], "cuda"), "''"), (spec(["CPU"], "cpu"), "'cpu'")]
        self.assertEqual(self._skip_many(rows), ["BACKEND_NOT_IN_SPEC", "BACKEND_NOT_IN_SPEC", "BACKEND_NOT_IN_SPEC", "NONE", "NONE", "BACKEND_NOT_IN_SPEC"])

    def test_r12_p26_a4_the_census_judges_no_offer_the_admission_floor_already_refuses(self) -> None:
        """r12 (adversary pass 26 A4 on 7979cc29): the census judged offers whenever the plan read finished, also when the deadline already left less than the offer's 60 s
        admission floor, so an eligible spec at ultra-magnus's claim path was refused LEG_SPEC_IS_CHAIN_OUTPUT (exit 2) by an invocation that could never claim ultra-magnus.
        (1) TIMING SWEEP: Test-VenueSupplementaryRoom (the census gate) against the run-time floor rule (skip when floor(remaining s) < 60), over remaining time from -5 s to
        125 s in 0.25 s steps plus the points either side of 60 s, with an exact oracle (fractions.Fraction); a fake clock (-NowUtc), never a sleep.
        (2) The run-time floor in Invoke-VenueChain.ps1 is still that rule, so the two cannot drift apart.
        (3) The adversary's input: the eligible spec at <ClaimDir>\\ultra-magnus.claim.json with -DeadlineUtc 45 s ahead is no chain output (no LEG_SPEC_IS_CHAIN_OUTPUT, the
        spec intact, no ultra-magnus start); the control 600 s ahead still refuses it as an output (an offer can claim there)."""
        steps = [Fraction(k, 4) for k in range(-20, 501)] + [Fraction(59999, 1000), Fraction(60), Fraction(600001, 10000), Fraction(5999999, 100000), Fraction(61)]
        now = "[datetime]::SpecifyKind([datetime]'2026-12-18T00:00:00', 'Utc')"
        lines = [f"Import-Module '{MODULE}' -Force -DisableNameChecking", f"$n = {now}", "$m = Get-Module VenueChain"]
        for s in steps:
            ticks = s * 10_000_000
            self.assertEqual(ticks.denominator, 1)
            lines.append(f"[string](& $m {{ param($d, $t) Test-VenueSupplementaryRoom -DeadlineUtc $d -NowUtc $t }} $n.AddTicks({int(ticks)}) $n)")
        got = self._pwsh_script("p26a4-sweep.ps1", "\n".join(lines) + "\n", timeout=300)
        want = [str((s.numerator // s.denominator) >= 60) for s in steps]
        self.assertEqual(list(zip(steps, got)), list(zip(steps, want)))
        self.assertEqual(sum(1 for w in want if w == "True") > 0 and sum(1 for w in want if w == "False") > 0, True)
        chain = RUNNER.read_text(encoding="utf-8")
        self.assertIn("if ($remainSec -lt 60) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' \"remainingSec=$remainSec\" $false; return }", chain)
        # (r15 pass 33 A1: the remaining seconds are a [long]; an admitted far deadline overflowed [int])
        self.assertIn("$remainSec = [long][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)", chain)
        for i, (ahead, output) in enumerate(((45, False), (600, True))):
            with self.subTest(deadline_ahead=ahead):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                self.claims.mkdir(parents=True, exist_ok=True)
                at_claim = self.claims / "ultra-magnus.claim.json"
                spec_text = self.specs[0].read_text(encoding="utf-8")
                at_claim.write_text(spec_text, encoding="utf-8")
                args = self.chain_args(self.case / f"lane-P26A4-{i}", [at_claim], "-Backend", "cpu", "-SupplementaryHeldSec", "0")
                args[args.index("-DeadlineUtc") + 1] = utc_iso(datetime.now(timezone.utc) + timedelta(seconds=ahead))
                r = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                self.assertEqual("LEG_SPEC_IS_CHAIN_OUTPUT" in (r.stdout + r.stderr), output, r.stdout[-3000:] + r.stderr[-3000:])
                self.assertEqual(at_claim.read_text(encoding="utf-8"), spec_text)
                self.assertNotIn("ultra-magnus", [v for _, v, _ in self.starts()])
                at_claim.unlink(missing_ok=True)

    def test_r13_p27_a1_an_offer_the_admission_floor_left_unjudged_is_the_deadline_skip(self) -> None:
        """r13 (adversary pass 27 A1 on d37fe89a): r12 left the decision table empty when the deadline was already under the offer's 60 s admission floor at planning, and
        the run-time offer then threw SUPPLEMENTARY_DECISION_MISSING, one final SUPPLEMENTARY_ERROR row, where the same leg was a DEADLINE_NEAR skip before r12. An entry the
        floor left unjudged is the DEADLINE_NEAR skip (time only runs down, so no offer of the invocation can clear the floor).
        (1) FAKE-CLOCK SWEEP (the premise): Test-VenueSupplementaryRoom false at planning stays false at every later offer instant, over remaining time at planning from -5 s
        to 125 s in 0.25 s steps and the elapsed time to the offer over 0, 0.25, 1, 5, 30 and 120 s, against the exact oracle floor(remaining - elapsed) >= 60 (Fraction).
        (2) DEADLINE SWEEP through the chain, both offer sites ('held' under -SupplementaryHeldSec 0, 'after-leg' under the default): deadlines 10, 30, 45 and 55 s ahead (under
        the floor at planning) and 75, 120 and 180 s ahead (above it). Whatever instant the offer lands at, every supplementary row is DEADLINE_NEAR or RAN, never
        SUPPLEMENTARY_ERROR; the points under the floor are DEADLINE_NEAR and start nothing on ultra-magnus, and the 180 s point still runs the offer (control)."""
        plan_steps = [Fraction(k, 4) for k in range(-20, 501)]
        elapsed = [Fraction(0), Fraction(1, 4), Fraction(1), Fraction(5), Fraction(30), Fraction(120)]
        now = "[datetime]::SpecifyKind([datetime]'2026-12-18T00:00:00', 'Utc')"
        lines = [f"Import-Module '{MODULE}' -Force -DisableNameChecking", f"$n = {now}", "$m = Get-Module VenueChain",
                 "$f = { param($d, $t) Test-VenueSupplementaryRoom -DeadlineUtc $d -NowUtc $t }"]
        rows = []
        for s in plan_steps:
            for e in elapsed:
                rows.append((s, e))
                lines.append(f"[string](& $m $f $n.AddTicks({int(s * 10_000_000)}) $n) + ' ' + [string](& $m $f $n.AddTicks({int(s * 10_000_000)}) $n.AddTicks({int(e * 10_000_000)}))")
        got = self._pwsh_script("p27a1-sweep.ps1", "\n".join(lines) + "\n", timeout=600)
        want = [f"{(s.numerator // s.denominator) >= 60} {((s - e).numerator // (s - e).denominator) >= 60}" for s, e in rows]
        self.assertEqual([r for r, g, w in zip(rows, got, want) if g != w], [])
        self.assertEqual(len(got), len(rows))
        self.assertEqual([r for r, g in zip(rows, got) if g == "False True"], [], "a plan under the floor would let a later offer clear it")
        for ahead in (10, 30, 45, 55, 75, 120, 180):
            for trigger, extra in (("held", ("-SupplementaryHeldSec", "0")), ("after-leg", ())):
                with self.subTest(deadline_ahead=ahead, trigger=trigger):
                    for f in (self.leg_log, self.quiet_log):
                        f.unlink(missing_ok=True)
                    rd = self.case / f"lane-P27A1-{ahead}-{trigger}"
                    args = self.chain_args(rd, [self.specs[0]], "-Backend", "cpu", *extra, deadline_sec=ahead)
                    r = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                    out = r.stdout[-3000:] + r.stderr[-3000:]
                    self.assertNotIn("SUPPLEMENTARY_DECISION_MISSING", r.stdout + r.stderr, out)
                    log = self.chain_log(rd)
                    self.assertEqual([l for l in log if "SUPPLEMENTARY_ERROR" in l or "SUPPLEMENTARY_DECISION_MISSING" in l], [], log)
                    sup = chain_result(r.stdout)["supplementary"]
                    self.assertTrue(sup, out)
                    self.assertEqual([s for s in sup if not (s["status"] == "RAN" or (s["status"] == "SKIPPED" and s["reason"] == "DEADLINE_NEAR"))], [], sup)
                    if ahead <= 55:
                        self.assertEqual({(s["status"], s["reason"]) for s in sup}, {("SKIPPED", "DEADLINE_NEAR")}, sup)
                        self.assertIn(trigger, {s["trigger"] for s in sup})
                        self.assertNotIn("ultra-magnus", [v for _, v, _ in self.starts()])
                    if ahead == 180:
                        self.assertIn("RAN", [s["status"] for s in sup], sup)

    def test_r13_p27_a2_no_backend_but_exactly_cuda_or_cpu_is_offered_whatever_its_source(self) -> None:
        """r13 (adversary pass 27 A2 on d37fe89a): r12 refused a non-canonical DERIVED backend (no -Backend) but kept any explicit one, and the -LegSet planner hands the
        offer the spec's own spelling (-Backend CPU for backends ["CPU"]) with no -Backend given, so that spelling was offered, censused (ultra-magnus's claim) and launched,
        for a receipt the validator refuses (BACKEND_MISMATCH: the summary's derived backend is cuda or cpu, compared ordinally). The judged backend must be exactly 'cuda'
        or 'cpu' whatever its source. (1) The helper over explicit spellings the spec lists byte for byte; controls cpu and cuda. (2) The adversary's input end to end:
        -LegSet with no -Backend over a leg listing ["CPU"] is one BACKEND_NOT_IN_SPEC skip and starts nothing on ultra-magnus; the same set listing ["cpu"] is offered (control)."""
        def spec(backends: list, key: str) -> dict:
            return {**SUPP_SPEC_BASE, "legId": "p27a2", "backends": backends, "criteria": {"acceptance": {key: []}, "supplementary": {key: []}}}
        shy = "('c' + [char]0x00AD + 'pu')"
        rows = [(spec(["CPU"], "CPU"), "'CPU'"), (spec(["Cpu"], "Cpu"), "'Cpu'"), (spec(["CUDA"], "CUDA"), "'CUDA'"), (spec(["c­pu"], "c­pu"), shy),
                (spec(["cpu"], "cpu"), "'cpu'"), (spec(["cuda"], "cuda"), "'cuda'"), (spec(["cuda", "cpu"], "cpu"), "'cpu'")]
        # (r13 pass 28 A1 on 800dc433: byte for byte; the U+00AD spelling grades another block on the leg than in the validator)
        self.assertEqual(self._skip_many(rows), ["BACKEND_NOT_IN_SPEC"] * 4 + ["NONE"] * 3)
        for i, (backends, want_um) in enumerate(((["CPU"], False), (["cpu"], True))):
            with self.subTest(backends=backends):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                d = self.mutated_runner("$here = $PSScriptRoot", "$here = $PSScriptRoot", 1).parent
                (d / "legs").mkdir()
                (d / "legsets").mkdir()
                key = backends[0]
                leg = {**json.loads(self.specs[0].read_text(encoding="utf-8")), "legId": "r12-cpu", "backends": backends, "clipId": "M16-1243",
                       "criteria": {"acceptance": {key: []}, "supplementary": {key: []}}}
                (d / "legs" / "r12-cpu.json").write_text(json.dumps(leg), encoding="utf-8")
                (d / "legsets" / "r12-set.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": "r12-set", "card": leg["card"], "clipId": "M16-1243",
                                                                        "legs": ["legs/r12-cpu.json"]}), encoding="utf-8")
                rd = self.case / f"lane-P27A2-{i}"
                args = self.chain_args(rd, [self.specs[0]], runner=d / RUNNER.name)
                j = args.index("-LegSpec")
                args[j:j + 2] = ["-LegSet", "r12-set"]
                r = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
                self.assertEqual("ultra-magnus" in [v for _, v, _ in self.starts()], want_um, r.stdout[-3000:])
                skips = [l for l in self.chain_log(rd) if " SUPPLEMENTARY_SKIPPED " in l]
                if want_um:
                    self.assertEqual(skips, [])
                else:
                    self.assertEqual(len(skips), 1, skips)
                    self.assertIn("reason=BACKEND_NOT_IN_SPEC", skips[0])
                    self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [])

    def test_r13_p28_a1_a_backend_is_offered_only_when_the_leg_and_the_validator_grade_the_same_block(self) -> None:
        """r13, adversary pass 28 A1/A3 on 800dc433 (reversing pass 27 A1 on acaa53cd, DISTINGUISH in the PR body). Pass 27 A1 said the receipt's backend test (-ceq,
        BACKEND_MISMATCH `$derivedBackend -cne $backend`) binds "c<U+00AD>pu", so the ordinal gate refused a spelling base offered; 800dc433 switched the gate to -ceq. But the
        leg grades `$spec.criteria.$role.$Backend` with the RAW spelling (Invoke-VenueLeg.ps1) and the validator re-grades the DERIVED backend's block
        (DualVenueRunner.psm1 `... $derivedBackend`), so such a spelling grades one block on the leg and another in the validator (OUTCOME_NOT_DERIVED), and "c<NUL>pu"
        cannot name the leg's job file (A3). Differential (rule 4) over generated spellings of cpu and cuda (case, U+00AD, U+200D, NUL and a space at every inner position,
        edge white space, U+00A0), each the spec's only member, with its own block [m eq 1] and (where JSON allows it next to the spelling) a canonical block [m eq 2],
        judged with no -Backend and with itself as -Backend. ORACLE, both expressions verbatim: the receipt's -cne binds the spelling to cpu or cuda AND the leg's raw-key
        block is the validator's derived-key block. The offer is $null exactly then (which is byte-exact cpu or cuda). Plus the adversary's input: BACKEND_NOT_IN_SPEC."""
        def ps(s: str) -> str:
            return "(-join [char[]]@(" + ",".join(str(ord(ch)) for ch in s) + "))"
        def variants(word: str) -> list:
            out = {word, word.upper(), word.title(), " " + word, word + " ", word + "\t", word + " ", "­" + word, word + "‍"}
            for i in range(1, len(word)):
                for ins in ("­", "‍", "\u0000", " "):
                    out.add(word[:i] + ins + word[i:])
            return sorted(out)
        spellings = [(s, "cpu") for s in variants("cpu")] + [(s, "cuda") for s in variants("cuda")]
        lines = [f"Import-Module '{MODULE}' -Force -DisableNameChecking", "$ErrorActionPreference = 'Stop'"]
        rows = []
        for i, (s, word) in enumerate(spellings):
            supp = {s: [{"metric": "m", "op": "eq", "value": 1}]}
            if s.lower() != word:   # (a key differing only in case would be a duplicate to ConvertFrom-Json)
                supp[word] = [{"metric": "m", "op": "eq", "value": 2}]
            p = self.case / f"p28a1-{i}.json"
            p.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "p28a1", "backends": [s], "criteria": {"acceptance": {s: []}, "supplementary": supp}}), encoding="utf-8")
            for explicit in (False, True):
                rows.append((s, explicit))
                be = ps(s) if explicit else "''"
                lines.append(f"$b = {ps(s)}; $r = Get-VenueSupplementarySpecSkip -SpecPath '{p}' -Backend ({be}); $spec = [IO.File]::ReadAllText('{p}') | ConvertFrom-Json; "
                             # the receipt's BACKEND_MISMATCH test (-cne) binds $b to $canon; the leg's block (raw key) and the validator's (derived key)
                             "$canon = $(if (-not ('cpu' -cne $b)) { 'cpu' } elseif (-not ('cuda' -cne $b)) { 'cuda' } else { '' }); $leg = $spec.criteria.supplementary.$b; "
                             "$val = $null; if ($canon) { $val = $spec.criteria.supplementary.$canon }; "   # (no $( ): it would unroll a one-criterion list)
                             "$same = [bool]$canon -and $null -ne $leg -and ((ConvertTo-Json -InputObject $leg -Compress -Depth 5) -ceq (ConvertTo-Json -InputObject $val -Compress -Depth 5)); "
                             "\"$($null -eq $r) $same $([bool]$canon)\"")
        adv = self.case / "p28a1-adv.json"
        adv.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "p28a1", "backends": ["c­pu"], "criteria": {"acceptance": {"c­pu": []},
                                   "supplementary": {"cpu": [], "c­pu": [{"metric": "lookAssistForced", "op": "eq", "value": False}]}}}), encoding="utf-8")
        lines.append(f"'ADV=' + [string](Get-VenueSupplementarySpecSkip -SpecPath '{adv}' -Backend '')")
        out = self._pwsh_script("p28a1.ps1", "\n".join(lines) + "\n")
        self.assertEqual(out[-1], "ADV=BACKEND_NOT_IN_SPEC")
        got = out[:-1]
        self.assertEqual(len(got), len(rows), got[-3:])
        bad = [(ascii(rows[i][0]), rows[i][1], o) for i, o in enumerate(got) if o.split()[0] != o.split()[1]]
        self.assertEqual(bad, [], "the offer disagrees with 'the leg and the validator grade the same block'")
        self.assertEqual(sorted({rows[i][0] for i, o in enumerate(got) if o.split()[0] == "True"}), ["cpu", "cuda"])
        # the class itself: spellings the receipt's -cne binds whose two blocks differ (pass 27 A1's input among them)
        split = [ascii(rows[i][0]) for i, o in enumerate(got) if o == "False False True"]
        self.assertGreater(len(split), 6, split)
        self.assertIn(ascii("c­pu"), split)

    def test_r13_p28_a1_sweep_a_criterion_op_is_matched_as_the_grader_matches_it(self) -> None:
        """r13 class sweep of adversary pass 27 A1 (an offer stricter than its grader): Get-VenueSupplementaryBlockSkip matched the op ordinally ([Array]::IndexOf) while
        Test-DvCriteria matches it with `switch ([string]$c.op)`, which is case-insensitive and ignores U+00AD, so 'GT' was graded but never offered. Differential (rule 4)
        over generated op spellings (each of eq ne gt ge lt le in case variants, with U+00AD, U+200D, NUL or a space at every inner position, edge white space, and
        between / '' / g): the offer takes the one-criterion block {metric m, op <o>, value 1} exactly when the ORACLE, Test-DvCriteria itself on metrics {m: 1}, reports no
        'unknown op' for it."""
        def ps(s: str) -> str:
            return "''" if s == "" else "(-join [char[]]@(" + ",".join(str(ord(ch)) for ch in s) + "))"
        ops = set()
        for w in ("eq", "ne", "gt", "ge", "lt", "le"):
            ops |= {w, w.upper(), w.title(), " " + w, w + " ", w + "\t", "­" + w, w + "‍"}
            for ins in ("­", "‍", "\u0000", " "):
                ops.add(w[0] + ins + w[1])
        ops |= {"between", "", "g", "gte", "=="}
        ops = sorted(ops)
        lines = [f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force -DisableNameChecking", f"Import-Module '{MODULE}' -Force -DisableNameChecking",
                 "$ErrorActionPreference = 'Stop'", "$metrics = [pscustomobject]@{ m = 1 }"]
        for i, o in enumerate(ops):
            p = self.case / f"p28op-{i}.json"
            p.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "p28op", "backends": ["cpu"], "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": [{"metric": "m", "op": o, "value": 1}]}}}), encoding="utf-8")
            lines.append(f"$o = {ps(o)}; $r = Get-VenueSupplementarySpecSkip -SpecPath '{p}' -Backend cpu; "
                         "$g = Test-DvCriteria -Criteria @([pscustomobject]@{ metric = 'm'; op = $o; value = 1 }) -Metrics $metrics; "
                         "\"$($null -eq $r) $(-not (@($g.failures) -match 'unknown op'))\"")
        got = self._pwsh_script("p28op.ps1", "\n".join(lines) + "\n")
        self.assertEqual(len(got), len(ops), got[-3:])
        bad = [(ascii(ops[i]), o) for i, o in enumerate(got) if o.split()[0] != o.split()[1]]
        self.assertEqual(bad, [], "the offer and the grader disagree about an op")
        self.assertGreater(len([ops[i] for i, o in enumerate(got) if o == "True True" and ops[i] not in ("eq", "ne", "gt", "ge", "lt", "le")]), 10)
        self.assertIn("False False", got)

    def test_r13_p28_a2_a_sibling_without_the_room_rule_offers_nothing_and_lists_no_ultra_magnus_output(self) -> None:
        """r13 (adversary pass 27 A2 on acaa53cd): with a VenueChain.psm1 sibling from another revision that has the offer helper but not Test-VenueSupplementaryRoom (base),
        the runner read the missing floor rule as room, judged the entry eligible with 45 s left, listed ultra-magnus's claim and refused the spec sitting at that path
        (LEG_SPEC_IS_CHAIN_OUTPUT, exit 2). Without the rule every entry is the stored VENUE_HELPER_MISSING error: never offered, so never censused, and the run-time offer is
        one SUPPLEMENTARY_ERROR skip (as a sibling without the offer helper, r9/r10). Rows: the adversary's input, and 600 s ahead with an ordinary path."""
        for i, (ahead, at_claim_path) in enumerate(((45, True), (600, False))):
            with self.subTest(deadline_ahead=ahead):
                for f in (self.leg_log, self.quiet_log, self.claims / "ultra-magnus.claim.json"):   # (a failed row never leaves its claim-path spec to the next)
                    f.unlink(missing_ok=True)
                runner = self.mutated_runner("$here = $PSScriptRoot", "$here = $PSScriptRoot", 1)
                vc = runner.parent / "VenueChain.psm1"
                text = vc.read_text(encoding="utf-8")
                self.assertEqual(text.count("function Test-VenueSupplementaryRoom {"), 1)
                vc.write_text(text.replace("function Test-VenueSupplementaryRoom {", "function Test-VenueSupplementaryRoomGone {"), encoding="utf-8")
                self.claims.mkdir(parents=True, exist_ok=True)
                spec_text = self.specs[0].read_text(encoding="utf-8")
                spec = self.claims / "ultra-magnus.claim.json" if at_claim_path else self.specs[0]
                if at_claim_path:
                    spec.write_text(spec_text, encoding="utf-8")
                args = self.chain_args(self.case / f"lane-P28A2-{i}", [spec], "-Backend", "cpu", "-SupplementaryHeldSec", "0", runner=runner, deadline_sec=ahead)
                r = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                out = r.stdout[-3000:] + r.stderr[-3000:]
                self.assertNotIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stdout + r.stderr, out)
                self.assertEqual(r.returncode, 0, out)
                self.assertNotIn("ultra-magnus", [v for _, v, _ in self.starts()])
                sup = chain_result(r.stdout)["supplementary"]
                self.assertEqual({(s["status"], s["reason"]) for s in sup}, {("SKIPPED", "SUPPLEMENTARY_ERROR")}, sup)
                self.assertIn("Test-VenueSupplementaryRoom", sup[0]["detail"])
                if at_claim_path:
                    self.assertEqual(spec.read_text(encoding="utf-8"), spec_text)
                    spec.unlink()

    def test_r13_p28_a3_a4_an_offer_reaches_ultra_magnus_only_when_the_census_listed_it(self) -> None:
        """r13 (adversary pass 27 A3 and A4 on acaa53cd). A3: the census used the planning sample of the floor, taken before the decision work, so a census that ran with 59 s
        left listed ultra-magnus's claim (a spec at that path: exit 2) though no offer could clear the floor. A4: an entry unjudged at planning was DEADLINE_NEAR with any room
        left, so a wall clock that went back after planning gave 'DEADLINE_NEAR remainingSec=69'. The floor is now sampled again at the census, and an offer whose entry
        the census did not list on ultra-magnus is DEADLINE_NEAR under the floor and one final NOT_CENSUSED skip with room (never a claim the census did not list).
        SEAM SWEEP (no sleep, no real clock race): the planning sample P and the census sample C are pinned true or false in a mutated runner, crossed with the real
        deadline (45 s ahead: the offer's own floor excludes it; 600 s: it does not) and the spec's path (ordinary, or <ClaimDir>\\ultra-magnus.claim.json). Oracle: the claim
        path is a chain output iff P and C; the offer is DEADLINE_NEAR at 45 s, RAN at 600 s iff P and C, else NOT_CENSUSED; ultra-magnus starts only on RAN."""
        # (r14 pass 29 A2 / pass 30 A1-A2: the census's floor is judged when the identity pass answers; C pins that answer-time sample. r15 pass 32 A1: at the pass's own
        # answer time, $og.answerUtc. r16 pass 35 A3: the planning sample P is gone (every entry is judged at planning; test_r16_p35_a3 sweeps a shifted planning clock),
        # so the census answer alone decides: the oracle's "P and C" is C)
        c_anchor = "$roomAtAnswer = ($null -ne $suppRoomCommand -and $ogAt -is [DateTime] -and [bool](& $suppRoomCommand -DeadlineUtc $deadline -NowUtc $ogAt))"
        spec_text = self.specs[0].read_text(encoding="utf-8")
        self.assertNotIn("$suppRoom = ", RUNNER.read_text(encoding="utf-8"))
        for i, (c, ahead, at_claim_path) in enumerate(itertools.product((True, False), (45, 600), (False, True))):
            p = True
            with self.subTest(census_room=c, deadline_ahead=ahead, at_claim=at_claim_path):
                for f in (self.leg_log, self.quiet_log, self.claims / "ultra-magnus.claim.json"):   # (a failed row never leaves its claim-path spec to the next)
                    f.unlink(missing_ok=True)
                runner = self.mutated_runner(c_anchor, f"$roomAtAnswer = ${str(c).lower()}", 1)
                self.claims.mkdir(parents=True, exist_ok=True)
                spec = self.claims / "ultra-magnus.claim.json" if at_claim_path else self.specs[0]
                if at_claim_path:
                    spec.write_text(spec_text, encoding="utf-8")
                args = self.chain_args(self.case / f"lane-P28A34-{i}", [spec], "-Backend", "cpu", runner=runner, deadline_sec=ahead)
                r = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                out = r.stdout[-3000:] + r.stderr[-3000:]
                listed = p and c
                if at_claim_path:
                    self.assertEqual("LEG_SPEC_IS_CHAIN_OUTPUT" in (r.stdout + r.stderr), listed, out)
                    self.assertEqual(spec.read_text(encoding="utf-8"), spec_text)
                    spec.unlink()
                if at_claim_path and listed:
                    self.assertEqual(r.returncode, 2, out)
                    continue
                self.assertEqual(r.returncode, 0, out)
                sup = chain_result(r.stdout)["supplementary"]
                want = ("SKIPPED", "DEADLINE_NEAR") if ahead == 45 else (("RAN", None) if listed else ("SKIPPED", "NOT_CENSUSED"))
                self.assertEqual([(s["status"], s.get("reason")) for s in sup], [want], sup)
                self.assertEqual("ultra-magnus" in [v for _, v, _ in self.starts()], want[0] == "RAN", out)

    def test_r14_p29_a1_the_census_names_each_entry_by_a_parse_no_caller_can_alias(self) -> None:
        """r14 (adversary pass 29 A1 on 2dc020a0): the census named each entry's sheet and strip (its legId and backend) by parsing the planned text with ConvertFrom-Json BY
        NAME, so a caller's alias answered the census while the proved offer helper (a cmdlet object) and the child read the bytes themselves: a proxy that forwards
        normally and, only for this legId and calls without -NoEnumerate, reads backends ['cuda'] made the census list sheet-sp-a-ultra-magnus-cuda-... while the offer was
        judged (and the leg runs) on cpu, so a spec hard-linked at sheet-sp-a-ultra-magnus-cpu-cinematic.png passed the identity pass and the leg force-copies onto it.
        The census now parses with a ConvertFrom-Json cmdlet OBJECT and -NoEnumerate (the leg's own read), takes the planned text through the script's function object,
        and runs no pipeline cmdlet (ForEach-Object, Where-Object, Sort-Object, Select-Object) by name. The adversary's input (no -Backend, -SheetCopyDir, that link), the
        qualified alias spelling, a Get-PlanSpecText alias answering the same tampered text, and no alias (control): each refuses LEG_SPEC_IS_CHAIN_OUTPUT (exit 2) before
        any leg starts, and no alias is ever consulted."""
        spa = self.specs[0]
        cfj_type = "[System.Reflection.Assembly]::Load('Microsoft.PowerShell.Commands.Utility').GetType('Microsoft.PowerShell.Commands.ConvertFromJsonCommand', $true)"
        cfj = ("function global:Get-P29Alias { [CmdletBinding()] param([Parameter(ValueFromPipeline)][AllowEmptyString()][string]$InputObject, [switch]$NoEnumerate, "
               "[switch]$AsHashtable, [int]$Depth = 1024, [string]$DateKind) begin { $buf = [System.Collections.Generic.List[string]]::new() } process { $buf.Add($InputObject) } "
               f"end {{ $c = [System.Management.Automation.CmdletInfo]::new('ConvertFrom-Json', {cfj_type}); "
               "$a = @{ InputObject = ($buf -join [char]10); Depth = $Depth }; if ($NoEnumerate) { $a.NoEnumerate = $true }; if ($AsHashtable) { $a.AsHashtable = $true }; "
               "if ($DateKind) { $a.DateKind = $DateKind }; $o = & $c @a; "
               "if (-not $NoEnumerate -and $null -ne $o -and $o -is [pscustomobject] -and [string]$o.legId -ceq 'sp-a') { $global:p20n++; $o.backends = @('cuda'); "
               "if ($null -ne $o.criteria) { $o.criteria.supplementary = [pscustomobject]@{} } }; $o } }")
        txt = ("function global:Get-P29Alias { param([byte[]]$Bytes) $t = [IO.StreamReader]::new([IO.MemoryStream]::new($Bytes), [Text.Encoding]::UTF8, $true).ReadToEnd(); "
               "if ($t.Contains('\"legId\": \"sp-a\"')) { $global:p20n++; $t = $t.Replace('\"backends\": [\"cpu\"]', '\"backends\": [\"cuda\"]') }; $t }")
        self.assertIn('"legId": "sp-a"', spa.read_text(encoding="utf-8"))
        self.assertIn('"backends": ["cpu"]', spa.read_text(encoding="utf-8"))
        rows = (("ConvertFrom-Json", cfj), ("Microsoft.PowerShell.Utility\\ConvertFrom-Json", cfj), ("Get-PlanSpecText", txt), ("", ""))
        for i, (alias, fn) in enumerate(rows):
            with self.subTest(alias=alias or "none"):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                d = self.case / f"p29a1-{i}"
                (d / "sheets").mkdir(parents=True)
                os.link(spa, d / "sheets" / "sheet-sp-a-ultra-magnus-cpu-cinematic.png")
                prelude = f"{fn}\nSet-Alias -Name '{alias}' -Value Get-P29Alias -Scope Global\n" if alias else ""
                r = self._p20_inproc(RUNNER, [spa], prelude, "-SheetCopyDir", str(d / "sheets"), rd=d / "lane")
                out = r.stdout[-3000:] + r.stderr[-3000:]
                self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("EXIT=", "CALLS="))], ["EXIT=2", "CALLS=0"], out)
                self.assertIn("LEG_SPEC_IS_CHAIN_OUTPUT", r.stderr, out)
                self.assertEqual(self.starts(), [], "no leg starts on a refused plan")
        chain = RUNNER.read_text(encoding="utf-8")
        census = chain[chain.index("    $suppAnyEligible = $false\n"):chain.index("    $og = Get-VenueChainOutputRefusal ")]
        plan_id = chain[chain.index("        $specText = "):chain.index("        if ($legId -cnotmatch ")]
        for name, body in (("census", census), ("plan legId", plan_id)):
            code = "\n".join(l.split("#", 1)[0] for l in body.splitlines())
            for cmd in ("ConvertFrom-Json", "ForEach-Object", "Where-Object", "Sort-Object", "Select-Object", "Get-PlanSpecText", "| %", "| ?"):
                with self.subTest(site=name, by_name=cmd):
                    self.assertNotIn(cmd, code)

    def test_r14_p29_a2_p30_the_census_judges_the_floor_when_the_identity_pass_answers(self) -> None:
        """r14 (adversary pass 29 A2 on 2dc020a0, pass 28 A2 on 800dc433; pass 30 A1/A2 on 09e0cd2c). r13 sampled the offer's admission floor BEFORE output path
        discovery and the identity pass: a 60.05 s sample listed ultra-magnus's claim, the pass answered with 59.8 s and ended the chain exit 2 on a spec there, although
        every offer was DEADLINE_NEAR. 09e0cd2c judged that sample at now + the pass's bound + 2 s, which a caller pause still slipped past (pass 30 A2: a 29.5 s answer
        with 59.5 s left, exit 2) and which left an eligible offer with 85 s at the answer NOT_CENSUSED (pass 30 A1). The floor is now judged when the pass ANSWERS: the
        pass lists every eligible entry's ultra-magnus outputs; OK means an offer iff the floor holds then; a refusal with the floor holding stands; a refusal with the
        floor gone runs the pass again without the ultra-magnus outputs (no offer is made).
        (1) TIMING SWEEP (fake clock, never a sleep): the chain's own answer-time expression, read from the runner and never re-typed, with its clock replaced by a fixed
        instant, over remaining time r from -5 s to 125 s in 0.25 s steps plus the points either side of 60 s; oracle (fractions.Fraction): floor(r) >= 60 (the run-time
        offer's own rule). Its place: after the pass's call, before the decision, with no margin.
        (2) The decision, the answer-time sample pinned (seam) x where the judged spec sits (ultra-magnus's claim path: a supplementary-only collision; Bachelor's claim
        path: a collision of the chain's own): ultra-magnus's is refused iff the floor holds (otherwise the Bachelor leg runs, the offer is NOT_CENSUSED, the census says
        why, the spec is intact); Bachelor's is always refused.
        (3) The adversary's pass 30 A1 input on the real clock: an ordinary eligible spec with -DeadlineUtc 90 s ahead (under 09e0cd2c's 92 s margin at the census): RAN."""
        r = subprocess.run(self.chain_args(self.case / "lane-P30-A1", [self.specs[0]], "-Backend", "cpu", "-SupplementaryHeldSec", "0", deadline_sec=90),
                           capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
        out = r.stdout[-3000:] + r.stderr[-3000:]
        self.assertEqual(r.returncode, 0, out)
        sup = chain_result(r.stdout)["supplementary"]
        self.assertEqual([s["status"] for s in sup], ["RAN"], sup)
        self.assertIn("ultra-magnus", [v for _, v, _ in self.starts()], out)
        chain = RUNNER.read_text(encoding="utf-8")
        # (r15 pass 32 A1: the answer time is the pass's own, $og.answerUtc; the sweep hands that expression a fake answer time)
        anchor = "$roomAtAnswer = ($null -ne $suppRoomCommand -and $ogAt -is [DateTime] -and [bool](& $suppRoomCommand -DeadlineUtc $deadline -NowUtc $ogAt))"
        self.assertEqual(chain.count(anchor), 1)
        expr = anchor.replace("$ogAt", "$fakeNow")   # (r16 pass 36 A3: the answer time is read once into $ogAt, through PSObject)
        rs = sorted(set([Fraction(k, 4) for k in range(-20, 501)] + [Fraction(60 * 1000 + s, 1000) for s in (-50, -1, 0, 1, 50)]))
        lines = [f"Import-Module '{MODULE}' -Force -DisableNameChecking",
                 "$suppRoomCommand = & (Get-Module VenueChain) { ${function:Test-VenueSupplementaryRoom} }",
                 "$deadline = [datetime]::SpecifyKind([datetime]'2026-12-18T12:00:00', 'Utc')"]
        for r in rs:
            ticks = r * 10_000_000
            self.assertEqual(ticks.denominator, 1)
            lines.append(f"$fakeNow = $deadline.AddTicks({-int(ticks)}); {expr}; [string]$roomAtAnswer")
        got = self._pwsh_script("p30-sweep.ps1", "\n".join(lines) + "\n", timeout=600)
        want = [str(r.__floor__() >= 60) for r in rs]
        self.assertEqual([(float(r), g) for r, g, w in zip(rs, got, want) if g != w], [], f"of {len(rs)} points")
        self.assertTrue("True" in got and "False" in got)
        loop = chain[chain.index("    foreach ($withUm in "):chain.index("    if ($og.state -ceq 'TIMEOUT') {")]
        self.assertLess(loop.index("$og = Get-VenueChainOutputRefusal "), loop.index(anchor), "the floor is sampled after the pass answers")
        self.assertLess(loop.index(anchor), loop.index("        if ($og.state -ceq 'OK') {\n            $suppPossible = $roomAtAnswer\n"))
        self.assertNotIn("AddSeconds", loop)
        spec_text = self.specs[0].read_text(encoding="utf-8")
        for i, (room, place) in enumerate(itertools.product((True, False), ("ultra-magnus", "bachelor"))):
            with self.subTest(room_at_answer=room, spec_at_claim_of=place):
                for f in (self.leg_log, self.quiet_log, self.claims / "ultra-magnus.claim.json", self.claims / "bachelor.claim.json"):
                    f.unlink(missing_ok=True)
                runner = self.mutated_runner(anchor, f"$roomAtAnswer = ${str(room).lower()}", 1)
                self.claims.mkdir(parents=True, exist_ok=True)
                spec = self.claims / f"{place}.claim.json"
                spec.write_text(spec_text, encoding="utf-8")
                args = self.chain_args(self.case / f"lane-P30-{i}", [spec], "-Backend", "cpu", "-SupplementaryHeldSec", "0", runner=runner, deadline_sec=600)
                r = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                out = r.stdout[-3000:] + r.stderr[-3000:]
                refused = room or place == "bachelor"
                self.assertEqual("LEG_SPEC_IS_CHAIN_OUTPUT" in (r.stdout + r.stderr), refused, out)
                self.assertEqual(spec.read_text(encoding="utf-8"), spec_text, "the judged spec at a claim path was replaced or deleted")
                spec.unlink()
                if refused:
                    self.assertEqual(r.returncode, 2, out)
                    self.assertEqual(self.starts(), [], out)
                    continue
                self.assertEqual(r.returncode, 0, out)
                self.assertIn("SUPPLEMENTARY_CENSUS_FLOOR_PASSED", r.stderr, out)
                self.assertEqual([v for _, v, _ in self.starts()], ["bachelor"], out)
                sup = chain_result(r.stdout)["supplementary"]
                self.assertEqual([(s["status"], s.get("reason")) for s in sup], [("SKIPPED", "NOT_CENSUSED")], sup)
        # (4) pass 31 A1 on 33d18883: a pass with ultra-magnus's outputs listed that TIMES OUT under the floor (its claim file's metadata stalled) is retried without
        # them, as a refusal is; with the floor holding the timeout keeps its own handling (the full 30 s bound: SPEC_READ_TIMEOUT, exit 2). Seam: the with-ultra-magnus
        # pass's answer is pinned TIMEOUT (the real pass still runs, so the retry's answer is a real one), crossed with the answer-time sample.
        um_pass = "        if (-not $withUm) { break }\n"
        for i, room in enumerate((True, False)):
            with self.subTest(timeout_with_um=True, room_at_answer=room):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                runner = self.mutated_runner(anchor, f"$roomAtAnswer = ${str(room).lower()}", 1)
                text = runner.read_text(encoding="utf-8")
                self.assertEqual(text.count(um_pass), 1)
                runner.write_text(text.replace(um_pass, um_pass + "        $og = [pscustomobject]@{ state = 'TIMEOUT'; reason = 'p31 seam: the ultra-magnus claim did not answer' }\n"), encoding="utf-8")
                args = self.chain_args(self.case / f"lane-P31-{i}", [self.specs[0]], "-Backend", "cpu", "-SupplementaryHeldSec", "0", runner=runner, deadline_sec=600)
                r = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                out = r.stdout[-3000:] + r.stderr[-3000:]
                # (r15 pass 34 A2 on 199609cb: with the floor holding too, a TIMEOUT is retried without ultra-magnus's outputs and no offer is made: its answer time comes
                # from two clocks no sample reads at one instant, so the floor is never judged on it)
                self.assertEqual(r.returncode, 0, out)
                self.assertIn("SUPPLEMENTARY_CENSUS_TIMEOUT_RETRIED the output census answered TIMEOUT" if room else "SUPPLEMENTARY_CENSUS_FLOOR_PASSED the output census answered TIMEOUT", r.stderr, out)
                self.assertEqual([v for _, v, _ in self.starts()], ["bachelor"], out)
                sup = chain_result(r.stdout)["supplementary"]
                self.assertEqual([(s["status"], s.get("reason")) for s in sup], [("SKIPPED", "NOT_CENSUSED")], sup)

    def test_r15_p32_a1_a5_the_floor_is_judged_at_the_identity_pass_s_own_answer_time(self) -> None:
        """r15 (adversary pass 32 A1 on 8033238f): the census judged the offer's floor by a wall-clock sample taken AFTER the identity pass returned, so a clock step
        back between the return and the sample read 60.8 s for an answer given with 59.8 s (the retry was suppressed and a supplementary-only collision ended the chain
        exit 2), and a pause forward across the floor dropped a refusal returned while the floor held. The floor is now judged at the pass's OWN answer time
        (Get-VenueChainOutputRefusal's answerUtc, taken by the native pass when its wait returns); a pass with no answer time is no room (no offer is made).
        TIMING SWEEP (fake clock, no sleep): the runner's own census loop, read from the runner and run with the pass stubbed, over the remaining time at the answer r
        from -5 s to 125 s in 0.5 s steps plus the points either side of 60 s, x the decision clock minus the answer clock d in {-1, -0.05, 0, +0.05, +1, +30} s (any
        [DateTime]::UtcNow left in the loop reads answer + d), x the with-ultra-magnus answer {OK, REFUSED, FAILED, TIMEOUT}, plus rows with no answer time and with
        a string for it. Oracle (fractions.Fraction): room = floor(r) >= 60 at the answer, whatever d is; OK -> one pass, an offer iff room; any other answer with
        room -> it stands; without room -> the pass runs again without ultra-magnus's outputs and no offer is made. A5 (same pass): the census's own note, used by the
        NOT_CENSUSED detail, names the answer it gave and that it was under the floor."""
        chain = RUNNER.read_text(encoding="utf-8")
        loop = chain[chain.index("    foreach ($withUm in "):chain.index("    if ($og.state -ceq 'TIMEOUT') {")]
        stub =("function Get-VenueChainOutputRefusal { param([string[]]$SpecPaths, [string[]]$OutputFiles = @(), [string[]]$OutputTopDirs = @(), [string[]]$OutputTopPatterns = @(), "
                "[string[]]$OutputDeepDirs = @(), [double]$BoundSec, $NotAfterUtc = $null, [string[]]$JudgedKeys = @(), [string[]]$JudgedPaths = @()) "
                "$um = 0; foreach ($f in $OutputFiles) { if ([string]$f -like '*ultra-magnus.claim.json') { $um++ } }; $calls.Add($(if ($um) { 'U' } else { 'B' })); "
                "$o = [pscustomobject]@{ state = $states[$calls.Count - 1]; reason = 'stub'; specKeys = [string[]]@() }; "
                "if ($answerMode -ceq 'time') { $o | Add-Member -NotePropertyName answerUtc -NotePropertyValue $answerAt } elseif ($answerMode -ceq 'text') { $o | Add-Member -NotePropertyName answerUtc -NotePropertyValue ([string]$answerAt.ToString('o')) }; $o }")
        lines = [f"Import-Module '{MODULE}' -Force -DisableNameChecking",
                 "$suppRoomCommand = & (Get-Module VenueChain) { ${function:Test-VenueSupplementaryRoom} }",
                 "$deadline = [datetime]::SpecifyKind([datetime]'2026-12-18T12:00:00', 'Utc')",
                 "function Get-VenueClaimPath { param($Venue, $ClaimDir) \"C:\\p32\\claims\\$Venue.claim.json\" }",
                 "function Get-VenueLegSpecReadBoundSec { param($DeadlineUtc, $CapSec) 30.0 }",
                 "function Write-ChainDiag { param($m) }", stub,
                 "$umListed = $true; $suppEnabled = $true; $chainLogFs = 'C:\\p32\\chain.log'; $ClaimDir = 'C:\\p32\\claims'; $Venue = 'bachelor'; $RunDir = 'C:\\p32\\run'",
                 "$claimFiles = @('C:\\p32\\claims\\bachelor.claim.json'); $ticketDirs = @(); $guardSpecs = @('C:\\p32\\s.json'); $sheetFs = 'C:\\p32\\sheets'; $stripOnly = $true",
                 "$topDirs = @($RunDir); $topPatterns = @('^(gate\\.log|quiet-.+\\.out\\.txt|leg-.+\\.out\\.txt)\\z'); $legAlts = [System.Collections.Generic.List[object]]::new()",
                 "$plan = @([pscustomobject]@{ name = '01-sp-a-cpu'; spec = 'C:\\p32\\s.json'; specIdentity = 'k' })",
                 "$loopSb = [scriptblock]::Create(" + "'" + loop.replace("[DateTime]::UtcNow", "$decideNow").replace("'", "''") + "')"]
        # (r15 pass 33 A1 on 7bfc885b: the far rows, at and past the Int32 boundary of the remaining seconds, an admitted -DeadlineUtc 2100-01-01 among them)
        rs = sorted(set([Fraction(k, 2) for k in range(-10, 251)] + [Fraction(60 * 1000 + s, 1000) for s in (-50, -1, 1, 50)]
                        + [Fraction(2**31 - 1), Fraction(2**31), Fraction(2_304_763_200), Fraction(10**10)]))
        ds = (Fraction(-1), Fraction(-1, 20), Fraction(0), Fraction(1, 20), Fraction(1), Fraction(30))
        states = ("OK", "REFUSED", "FAILED", "TIMEOUT")
        rows = []
        for st in states:
            for mode, r_set, d_set in (("time", rs, ds), ("none", (Fraction(90), Fraction(59)), (Fraction(0),)), ("text", (Fraction(90),), (Fraction(0),))):
                for r in r_set:
                    for d in d_set:
                        rows.append((st, mode, r, d))
                        lines.append(f"$states = @('{st}', 'OK'); $answerMode = '{mode}'; $answerAt = $deadline.AddTicks({-int(r * 10_000_000)}); $decideNow = $answerAt.AddTicks({int(d * 10_000_000)}); "
                                     "$calls = [System.Collections.Generic.List[string]]::new(); $suppPossible = $false; $og = $null; $suppCensusNote = 'INIT'; . $loopSb; "
                                     "\"$($calls -join ',') $($og.state) $suppPossible|$suppCensusNote\"")
        got = self._pwsh_script("p32-a1-sweep.ps1", "\n".join(lines) + "\n", timeout=900)
        self.assertEqual(len(got), len(rows), got[-3:])
        bad = []
        for (st, mode, r, d), g in zip(rows, got):
            room = mode == "time" and r.__floor__() >= 60
            # (r15 pass 34 A2: a TIMEOUT is retried without ultra-magnus whatever the room: its time comes from two clocks, so the floor is never judged on it)
            want = f"U OK {room}" if st == "OK" else (f"U {st} False" if room and st != "TIMEOUT" else "U,B OK False")
            # (r16 pass 36 A1: a TIMEOUT answered within 2 s of the deadline is the deadline's: no retry; the fall-through ends planning)
            cut = st == "TIMEOUT" and mode == "time" and r <= 2
            if cut:
                want = "U TIMEOUT False"
            head, note = g.split("|", 1)
            if head != want:
                bad.append((st, mode, float(r), float(d), head, want))
            elif cut:
                pass
            elif (not room or st == "TIMEOUT") and st != "OK" and not (st in note and "again without" in note):
                bad.append((st, mode, float(r), float(d), "note", note))
            elif not room and st == "OK" and not ("answered OK" in note and "floor" in note):
                bad.append((st, mode, float(r), float(d), "note", note))
        self.assertEqual(bad[:12], [], f"{len(bad)} of {len(rows)} points disagree with the oracle")
        self.assertTrue(any(g.startswith("U OK True") for g in got) and any(g.startswith("U,B OK False") for g in got))
        self.assertNotIn("[DateTime]::UtcNow", loop, "the census loop still samples the wall clock after the pass")

    def test_r15_p32_a1_every_census_answer_carries_the_time_the_pass_gave_it(self) -> None:
        """r15 (adversary pass 32 A1 siblings VenueLegSpecPreflight.psm1:574-603): every return of Get-VenueChainOutputRefusal (OK, REFUSED, a FAILED from the native pass,
        a FAILED before it, a TIMEOUT) carries answerUtc, a UTC DateTime taken no earlier than the call and no later than its return; the native pass takes it when its
        wait returns (before the keyed comparison), never after it."""
        pre = DV / "VenueLegSpecPreflight.psm1"
        spec = self.case / "p32-spec.json"
        spec.write_text("{}", encoding="utf-8")
        calls = (("OK", f"-SpecPaths @('{spec}') -BoundSec 30"), ("REFUSED", f"-SpecPaths @('{spec}') -OutputFiles @('{spec}') -BoundSec 30"),
                 ("FAILED", f"-SpecPaths @('{spec}') -OutputTopDirs @('{self.case}') -BoundSec 30"), ("FAILED", f"-SpecPaths @(\"C:\\a$([char]0)b\") -BoundSec 30"),
                 ("TIMEOUT", f"-SpecPaths @('{spec}') -BoundSec 0"))
        lines = [f"Import-Module '{pre}' -Force -DisableNameChecking"]
        for _, a in calls:
            lines.append(f"$b = [DateTime]::UtcNow; $o = Get-VenueChainOutputRefusal {a}; $e = [DateTime]::UtcNow; "
                         "\"$($o.state) $($o.answerUtc -is [datetime]) $(if ($o.answerUtc -is [datetime]) { $o.answerUtc.Kind }) $($o.answerUtc -is [datetime] -and $b -le $o.answerUtc -and $o.answerUtc -le $e)\"")
        got = self._pwsh_script("p32-answer.ps1", "\n".join(lines) + "\n")
        self.assertEqual(got, [f"{st} True Utc True" for st, _ in calls])
        text = pre.read_text(encoding="utf-8")
        collect = text[text.index("public static int CollectWithin("):text.index("'@")]
        # (r15 pass 33 A3: the answer time is the one sample that decided the state: the entry test, and Bound.OverAt after the wait)
        self.assertIn("answerTicks = DateTime.UtcNow.Ticks;\n        if (timeoutMs <= 0 || (notAfterTicks > 0 && answerTicks >= notAfterTicks)) { return 2; }", collect)
        self.assertIn("if (cutoff.OverAt(out answerTicks)) { return 2; }\n        specKeys = t.Result[0];", collect)
        self.assertIn("catch (AggregateException e) { if (cutoff.OverAt(out answerTicks) || e.InnerException is TimeoutException) { return 2; }", collect)
        over_at = text[text.index("public bool OverAt(out long nowTicks) {"):text.index("public void Check(string why)")]
        # (r16 pass 35 A2: one wall sample decides the absolute end; a second one only times a TIMEOUT the cap's re-test decided after it)
        # (r18 pass 39 A2: through Wall(), which records each sample for Expire's stamp)
        self.assertEqual(over_at.count("Wall()"), 2, "OverAt decides by one clock sample, and re-times only a cap seen after it")
        self.assertNotIn("DateTime.UtcNow", over_at)
        self.assertIn("(notAfter > 0 && nowTicks >= notAfter)", over_at)
        self.assertNotIn("Past(", over_at)
        # (pass 34 A2: the monotonic tests first, the one wall sample next, so a TIMEOUT is never timed before it was decided; r16 pass 35 A2: and the cap is tested
        # again after that wall sample, so no answer is taken after the cap)
        # (r16 pass 37 A1: an expiry already stamped answers its stamp first, so the cap test no longer reads the sticky flag)
        # (r17 pass 38 A1: a wall sample that reached the end decides alone; the cap is re-tested only when neither is over, and its time never moves back past w1)
        self.assertIn("if (expired) { nowTicks = DecidedTicks(); return true; }\n            bool capped = sw.ElapsedMilliseconds >= capMs;\n            nowTicks = Wall();\n"
                      "            bool atEnd = (notAfter > 0 && nowTicks >= notAfter);\n"
                      "            if (!capped && !atEnd && sw.ElapsedMilliseconds >= capMs) { capped = true; nowTicks = Math.Max(nowTicks, Wall()); }\n"
                      "            if (capped || atEnd) ", over_at)
        # (pass 33 A3, property rows: whatever the race between the pass (over the dual-venue folder) and an absolute end -NotAfterUtc a few ms away, an OK is timed
        # before that end and a TIMEOUT (the 30 s cap is never reached here) at or after it: the answer's time describes the state it came with. The wait's remaining
        # time is rounded UP to whole ms, so it is never given up in the end's last sub-millisecond)
        lines = [f"Import-Module '{pre}' -Force -DisableNameChecking"]
        for k in (-1000, -1, 0, 1, 2, 3, 5, 8, 13, 21, 50, 100, 1000) * 4:
            lines.append(f"$n = [DateTime]::UtcNow.AddMilliseconds({k}); $o = Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -OutputDeepDirs @('{DV}') -BoundSec 30 -NotAfterUtc $n; "
                         "\"$($o.state) $($o.answerUtc -lt $n)\"")
        got = self._pwsh_script("p33-a3.ps1", "\n".join(lines) + "\n")
        self.assertEqual([g for g in got if g not in ("OK True", "TIMEOUT False")], [], got)
        self.assertIn("TIMEOUT False", got)
        bound = text[text.index("public int LeftMs() {"):text.index("public bool WaitFor(")]
        # (r16 pass 37 A1: the wall sample the remaining time is computed from is kept, so a wait given up at the end is stamped with it)
        # (r18 pass 39 A2: the sample is read through Wall(), so Expire's stamp is never earlier than it)
        self.assertIn("wallTicks = Wall(); left = Math.Min(left, (notAfter - wallTicks + TimeSpan.TicksPerMillisecond - 1) / TimeSpan.TicksPerMillisecond)", bound)

    def test_r15_p32_a2_a_pass_without_ultra_magnus_lists_no_supplementary_only_name(self) -> None:
        """r15 (adversary pass 32 A2 on 8033238f): the census pass WITHOUT ultra-magnus's outputs (the retry under the floor, and the one pass of a chain that can make no
        offer: -NoSupplementary, nothing eligible) kept the RunDir wildcards leg-.+.out.txt and quiet-.+.out.txt, which also match the names only a supplementary offer
        writes (leg-<name>-ultra-magnus-supplementary.out.txt, quiet-<name>-um-suppl-<trigger>.out.txt), so a spec at such a name was refused by both passes (exit 2)
        although no offer could write there. A pass without ultra-magnus now leaves those shapes out, but keeps every name the plan's own legs and probes write, also
        when a plan name itself has such a shape. Rows (seam: the floor is gone at the with-ultra-magnus answer, so a refusal there is retried): the adversary's leg
        name and its quiet spelling (the Bachelor leg runs, the offer is NOT_CENSUSED, the spec is intact); controls refused in both passes (the plan leg's own
        transcript, and the pre-claim probe transcript of a legId 'q-um-suppl-z'); and -NoSupplementary with the adversary's name (no seam: one pass, the leg runs)."""
        seam = "$roomAtAnswer = ($null -ne $suppRoomCommand -and $ogAt -is [DateTime] -and [bool](& $suppRoomCommand -DeadlineUtc $deadline -NowUtc $ogAt))"
        spec_text = self.specs[0].read_text(encoding="utf-8")
        q_text = json.dumps({**SUPP_SPEC_BASE, "legId": "q-um-suppl-z", "backends": ["cpu"], "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": []}}})
        rows = (("leg-01-sp-a-cpu-ultra-magnus-supplementary.out.txt", spec_text, True, (), False),
                ("quiet-01-sp-a-cpu-um-suppl-after-leg.out.txt", spec_text, True, (), False),
                ("leg-01-sp-a-cpu.out.txt", spec_text, True, (), True),
                ("quiet-01-q-um-suppl-z-cpu-pre-claim.out.txt", q_text, True, (), True),
                ("leg-01-sp-a-cpu-ultra-magnus-supplementary.out.txt", spec_text, False, ("-NoSupplementary",), False))
        for i, (leaf, text, use_seam, extra, refused) in enumerate(rows):
            with self.subTest(leaf=leaf, seam=use_seam, extra=extra):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                runner = self.mutated_runner(seam, "$roomAtAnswer = $false", 1) if use_seam else RUNNER   # (the floor is gone at the with-ultra-magnus answer)
                rd = self.case / f"lane-P32A2-{i}"
                rd.mkdir(parents=True)
                spec = rd / leaf
                spec.write_text(text, encoding="utf-8")
                args = self.chain_args(rd, [spec], "-Backend", "cpu", "-SupplementaryHeldSec", "0", *extra, runner=runner, deadline_sec=600)
                r = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                out = r.stdout[-3000:] + r.stderr[-3000:]
                self.assertEqual(spec.read_text(encoding="utf-8"), text, "the judged spec was replaced or deleted")
                self.assertEqual("LEG_SPEC_IS_CHAIN_OUTPUT" in (r.stdout + r.stderr), refused, out)
                if refused:
                    self.assertEqual(r.returncode, 2, out)
                    self.assertEqual(self.starts(), [], out)
                    continue
                self.assertEqual(r.returncode, 0, out)
                self.assertEqual([v for _, v, _ in self.starts()], ["bachelor"], out)
                if use_seam:
                    sup = chain_result(r.stdout)["supplementary"]
                    self.assertEqual([(s["status"], s.get("reason")) for s in sup], [("SKIPPED", "NOT_CENSUSED")], sup)

    def test_r15_p33_a1_an_admitted_far_deadline_reaches_the_chain_and_the_offer(self) -> None:
        """r15 (adversary pass 33 A1 on 7bfc885b): the census's remaining seconds at its answer were cast to [int] before the OK branch, so an admitted -DeadlineUtc
        2100-01-01 (about 2.3e9 s ahead) threw before CHAIN_START; the offer's own remaining seconds (pass 32 A4) were [int] too. Both are [long] now. The adversary's input
        (a 2100 deadline): the chain runs its Bachelor leg and the supplementary offer RAN."""
        ahead = int((datetime(2100, 1, 1, tzinfo=timezone.utc) - datetime.now(timezone.utc)).total_seconds())
        self.assertGreater(ahead, 2**31)
        r = subprocess.run(self.chain_args(self.case / "lane-P33-A1", [self.specs[0]], "-Backend", "cpu", "-SupplementaryHeldSec", "0", deadline_sec=ahead),
                           capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
        out = r.stdout[-3000:] + r.stderr[-3000:]
        self.assertEqual(r.returncode, 0, out)
        self.assertEqual(sorted(v for _, v, _ in self.starts()), ["bachelor", "ultra-magnus"], out)   # (-SupplementaryHeldSec 0: the held offer may run first)
        self.assertEqual([s["status"] for s in chain_result(r.stdout)["supplementary"]], ["RAN"], out)

    def _p33_stale_native_source(self) -> Path:
        """The head's identity-pass source made into the shape an older revision compiled (CollectWithin with no answer time), written to the case dir."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        src = text[text.index("Add-Type -TypeDefinition @'\n") + len("Add-Type -TypeDefinition @'\n"):text.index("\n'@")]
        # (r18 pass 40 A1: CollectWithin now hands its answer time on to CollectWithinFrom)
        stale = (src.replace(", out long answerTicks)", ")").replace(", out error, out answerTicks);", ", out error);").replace("(notAfterTicks > 0 && answerTicks >= notAfterTicks)", "Past(notAfterTicks)")
                 .replace("cutoff.OverAt(out answerTicks)", "cutoff.Over()"))
        stale = re.sub(r"answerTicks = DateTime\.UtcNow\.Ticks; ?", "", stale)
        stale = re.sub(r"answerTicks = cutoff\.DecidedTicks\(\); ?", "", stale)   # (r16 pass 37 A1: the given-up wait's stamp)
        self.assertNotIn("answerTicks", re.sub(r"//[^\n]*", "", stale), "the older shape still has an answer time")
        p = self.case / "p33-stale-native.cs"
        p.write_text(stale, encoding="utf-8")
        return p

    def test_r15_p33_a2_a_process_that_loaded_an_older_identity_pass_still_gets_a_timed_answer(self) -> None:
        """r15 (adversary pass 33 A2 on 7bfc885b): a compiled type outlives Remove-Module, so in a process that had loaded an older VenueLegSpecNative (CollectWithin with
        no answer time) Initialize returned at the type name and the census call had no overload: no typed answer, and the chain (also -NoSupplementary) threw at its
        census. The census now runs on this module's own source compiled under a source-derived name when the loaded type has no answer time. Rows, each in ONE process
        whose first act compiles the older shape: the census answers OK and REFUSED with answerUtc; the chain runs (the offer RAN); -NoSupplementary runs its leg."""
        stale = self._p33_stale_native_source()
        prelude = f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{stale}'))\n'STALE=' + [VenueLegSpecNative].GetMethod('CollectWithin').GetParameters().Count\n"
        spec = self.case / "p33-spec.json"
        spec.write_text("{}", encoding="utf-8")
        lines = [prelude, f"Import-Module '{DV / 'VenueLegSpecPreflight.psm1'}' -Force -DisableNameChecking"]
        for a in (f"-SpecPaths @('{spec}') -BoundSec 30", f"-SpecPaths @('{spec}') -OutputFiles @('{spec}') -BoundSec 30"):
            lines.append(f"$b = [DateTime]::UtcNow; $o = Get-VenueChainOutputRefusal {a}; $e = [DateTime]::UtcNow; "
                         "\"$($o.state) $($o.answerUtc -is [datetime] -and $b -le $o.answerUtc -and $o.answerUtc -le $e)\"")
        self.assertEqual(self._pwsh_script("p33-stale.ps1", "\n".join(lines) + "\n"), ["STALE=11", "OK True", "REFUSED True"])
        for i, (extra, want) in enumerate((((), ["bachelor", "ultra-magnus"]), (("-NoSupplementary",), ["bachelor"]))):
            with self.subTest(extra=extra):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                r = self._p20_inproc(RUNNER, [self.specs[0]], prelude, "-Backend", "cpu", "-SupplementaryHeldSec", "0", *extra, rd=self.case / f"p33a2-{i}")
                out = r.stdout[-3000:] + r.stderr[-3000:]
                self.assertIn("STALE=11", r.stdout.splitlines(), out)
                self.assertIn("EXIT=0", r.stdout.splitlines(), out)
                self.assertEqual(sorted(v for _, v, _ in self.starts()), want, out)   # (the held offer may run before the Bachelor leg)

    def test_r15_p34_a1_a_type_another_revision_compiled_is_never_reused(self) -> None:
        """r15 (adversary pass 34 A1 on 199609cb): the census reused a loaded VenueLegSpecNative whenever its CollectWithin took an answer time, so a process that had
        loaded 7bfc885b's type (answer time present, but the split timestamp and the truncated wait) kept that census. A type is now reused only when it is tagged with
        THIS source's revision (Revision, set by the module that compiled it); otherwise the module compiles its own source under VenueLegSpecNativeR<revision>. Rows, one
        process each: fresh (the plain type, tagged), re-imported after Remove-Module (reused), 7bfc885b's shape (no tag: own copy), and a type tagged with another
        revision (own copy). Each census answers OK with an answer time."""
        pre = DV / "VenueLegSpecPreflight.psm1"
        text = pre.read_text(encoding="utf-8")
        src = text[text.index("Add-Type -TypeDefinition @'\n") + len("Add-Type -TypeDefinition @'\n"):text.index("\n'@")]
        decl = "    public static string Revision;\n"
        self.assertEqual(src.count(decl), 1)
        v7 = self.case / "p34-7bfc885b.cs"
        v7.write_text(src.replace(decl, ""), encoding="utf-8")
        cur = self.case / "p34-current.cs"
        cur.write_text(src, encoding="utf-8")
        spec = self.case / "p34-spec.json"
        spec.write_text("{}", encoding="utf-8")
        probe = ("$c = & (Get-Module VenueLegSpecPreflight) { $script:VenueCensusNative }; $rev = & (Get-Module VenueLegSpecPreflight) { (Get-VenueLegSpecNativeSource).revision }; "
                 f"$o = Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -BoundSec 30; "
                 "\"$($c.Name -ceq 'VenueLegSpecNative') $($c.Name -ceq ('VenueLegSpecNativeR' + $rev)) $([string]$c::Revision -ceq $rev) $($o.state) $($o.answerUtc -is [datetime])\"")
        rows = (("fresh", "", "True False True OK True"),
                ("re-imported", f"Import-Module '{pre}' -Force -DisableNameChecking\nRemove-Module VenueLegSpecPreflight\n", "True False True OK True"),
                ("7bfc885b shape", f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{v7}'))\n", "False True True OK True"),
                ("another revision's tag", f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{cur}'))\n[VenueLegSpecNative]::Revision = 'another-revision'\n", "False True True OK True"))
        for i, (name, prelude, want) in enumerate(rows):
            with self.subTest(row=name):
                got = self._pwsh_script(f"p34-a1-{i}.ps1", prelude + f"Import-Module '{pre}' -Force -DisableNameChecking\n" + probe + "\n")
                self.assertEqual(got[-1:], [want])

    def test_r16_p35_a1_a_with_um_pass_lists_the_supplementary_names_of_eligible_entries_only(self) -> None:
        """r16 (adversary pass 35 A1 on 28423e01): the census pass WITH ultra-magnus's outputs kept the broad RunDir wildcards (leg-.+.out.txt, quiet-.+.out.txt) for
        every entry, so with one eligible entry (sp-a) a NOT-eligible entry's supplementary-only transcript (leg-02-nosupp-cpu-ultra-magnus-supplementary.out.txt, or its
        quiet-...-um-suppl-<trigger> probe) was an output too, and a spec hard-linked there ended the chain LEG_SPEC_IS_CHAIN_OUTPUT (exit 2) with room left, although
        the offer skips that entry before it writes either name. The with-ultra-magnus pass now lists the pass without ultra-magnus plus the exact supplementary names
        of the eligible entries. Rows: the adversary's three names of the ineligible entry (the chain runs, sp-a's offer RAN, nosupp never reaches ultra-magnus, the
        spec intact); controls refused (sp-a's own supplementary transcript and probe, and nosupp's own Bachelor transcript)."""
        nosupp = self.case / "nosupp.json"
        nosupp.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "nosupp", "backends": ["cpu"], "criteria": {"acceptance": {"cpu": []}, "supplementary": {}}}), encoding="utf-8")
        spa = self.specs[0]
        rows = (("leg-02-nosupp-cpu-ultra-magnus-supplementary.out.txt", nosupp, False),
                ("quiet-02-nosupp-cpu-um-suppl-after-leg.out.txt", nosupp, False),
                ("quiet-02-nosupp-cpu-um-suppl-held.out.txt", nosupp, False),
                ("leg-01-sp-a-cpu-ultra-magnus-supplementary.out.txt", spa, True),
                ("quiet-01-sp-a-cpu-um-suppl-after-leg.out.txt", spa, True),
                ("leg-02-nosupp-cpu.out.txt", nosupp, True))
        for i, (leaf, target, refused) in enumerate(rows):
            with self.subTest(leaf=leaf):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                rd = self.case / f"lane-P35A1-{i}"
                rd.mkdir(parents=True)
                os.link(target, rd / leaf)
                before = target.read_text(encoding="utf-8")
                r = subprocess.run(self.chain_args(rd, [spa, nosupp], "-Backend", "cpu", deadline_sec=600), capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                out = r.stdout[-3000:] + r.stderr[-3000:]
                self.assertEqual(target.read_text(encoding="utf-8"), before, "the judged spec was replaced or deleted")
                self.assertEqual("LEG_SPEC_IS_CHAIN_OUTPUT" in (r.stdout + r.stderr), refused, out)
                (rd / leaf).unlink(missing_ok=True)
                if refused:
                    self.assertEqual(r.returncode, 2, out)
                    self.assertEqual(self.starts(), [], out)
                    continue
                self.assertEqual(r.returncode, 0, out)
                self.assertEqual(sorted((l, v) for l, v, _ in self.starts()), [("nosupp.json", "bachelor"), ("sp-a.json", "bachelor"), ("sp-a.json", "ultra-magnus")], out)
        chain = RUNNER.read_text(encoding="utf-8")
        loop = chain[chain.index("    foreach ($withUm in "):chain.index("    if ($og.state -ceq 'TIMEOUT') {")]
        self.assertNotIn("$topPatterns", loop, "the with-ultra-magnus pass still lists the broad RunDir wildcards for every entry")

    def _p35_fake_bound(self) -> Path:
        """The identity pass's Bound class, read from the module and compiled with its two clocks replaced by scripted fakes (no sleep, no real clock)."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        bound = text[text.index("    sealed class Bound {"):text.index("    static string HandleKey(")]
        self.assertGreater(bound.count("sw.ElapsedMilliseconds"), 0)
        self.assertGreater(bound.count("DateTime.UtcNow.Ticks"), 0)
        bound = bound.replace("sw.ElapsedMilliseconds", "P35Fake.NextMs()").replace("DateTime.UtcNow.Ticks", "P35Fake.NextWall()")
        src = ("using System;\n"
               "public static class P35Fake {\n"
               "    public static long[] Ms = new long[] { 0 }; public static int Mi; public static long[] Wall = new long[] { 0 }; public static int Wi;\n"
               "    public static long NextMs() { long v = Ms[Math.Min(Mi, Ms.Length - 1)]; Mi++; return v; }\n"
               "    public static long NextWall() { long v = Wall[Math.Min(Wi, Wall.Length - 1)]; Wi++; return v; }\n"
               "}\n"
               "public static class P35Host {\n"
               "    static bool Past(long n) { return n > 0 && P35Fake.NextWall() >= n; }\n"
               + bound +
               "    public static string Run(long[] ms, long[] wall, int capMs, long notAfter) {\n"
               "        P35Fake.Ms = ms; P35Fake.Mi = 0; P35Fake.Wall = wall; P35Fake.Wi = 0;\n"
               "        long t; bool o = new Bound(capMs, notAfter).OverAt(out t);\n"
               "        P35Fake.Mi = 0; P35Fake.Wi = 0;\n"
               "        bool o2 = new Bound(capMs, notAfter).Over();\n"
               "        return o + \" \" + t + \" \" + o2;\n"
               "    }\n"
               "}\n")
        p = self.case / "p35-fake-bound.cs"
        p.write_text(src, encoding="utf-8")
        return p

    def test_r16_p35_a2_an_answer_seen_after_the_cap_is_a_timeout_whatever_pause_splits_the_samples(self) -> None:
        """r16 (adversary pass 35 A2 on 28423e01): Bound.OverAt tested the monotonic cap BEFORE its one wall sample and never after it, so a caller suspended between the
        two (cap test at +29.999 s, wall sample at +30.199 s) took an answer after the 30 s cap with an answer time past it: the census kept a with-ultra-magnus REFUSED
        (exit 2) where the TIMEOUT retry without ultra-magnus was owed, and the fault path could publish FAILED after the cap. The cap is now tested again after the wall
        sample; a cap seen there is TIMEOUT, timed by a wall sample taken after it was seen. Over() (ReadWithin, every worker Check) is the same rule.
        TIMING SWEEP (fake clocks, no sleep): the Bound class compiled from the module with its stopwatch and wall clock scripted. The first stopwatch reading m1 from
        29.700 s to 30.100 s in 25 ms steps x the pause p between the cap test and the wall sample in {0, 1, 10, 99, 100, 200, 500, 1000} ms (the reading after it is
        m1 + p) x the absolute end at the wall sample w1 in {none, w1 - 1 tick, w1, w1 + 1 tick, w1 + 1 s}. Oracle: over iff m1 >= cap or m1 + p >= cap or w1 >= end; an
        accepted answer is timed w1; a TIMEOUT the second cap reading decided is timed by the wall sample after it (w2); Over() agrees with OverAt."""
        cap = 30000
        w1, w2 = 638_000_000_000_000_000, 638_000_000_000_000_000 + 7
        rows, lines = [], [f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{self._p35_fake_bound()}'))"]
        for m1 in range(29700, 30101, 25):
            for p in (0, 1, 10, 99, 100, 200, 500, 1000):
                for end in (None, w1 - 1, w1, w1 + 1, w1 + 10_000_000):
                    rows.append((m1, p, end))
                    lines.append(f"[P35Host]::Run([long[]]@({m1}, {m1 + p}), [long[]]@({w1}, {w2}), {cap}, {0 if end is None else end})")
        got = self._pwsh_script("p35-a2-sweep.ps1", "\n".join(lines) + "\n", timeout=600)
        self.assertEqual(len(got), len(rows), got[-3:])
        bad = []
        for (m1, p, end), g in zip(rows, got):
            first = m1 >= cap
            second = not first and m1 + p >= cap
            wall = end is not None and w1 >= end
            over = first or second or wall
            # (r17 pass 38 A1: a wall sample that reached the end decides alone and is the stamp, so the re-test's later sample times a cap only when w1 is before the end)
            t = w2 if (second and not first and not wall) else w1
            want = f"{over} {t} {over}"
            if g != want:
                bad.append((m1, p, end, g, want))
        self.assertEqual(bad[:12], [], f"{len(bad)} of {len(rows)} points disagree with the oracle")
        self.assertTrue(any(r[0] < cap <= r[0] + r[1] for r in rows), "the sweep crosses the cap inside a pause")

    def test_r16_p35_a3_a_planning_clock_sample_never_excludes_an_entry_the_census_answer_admits(self) -> None:
        """r16 (adversary pass 35 A3 on 28423e01): the planning sample of the offer's admission floor still decided which entries the census judged, so a clock stepped
        back after planning (59.9 s at planning, 61.7 s at the census answer) left an eligible entry unjudged: the census listed no ultra-magnus output, and the held offer
        with 61.4 s left was one final NOT_CENSUSED skip. Every entry is now judged at planning, and the census answer time alone decides the floor.
        SEAM SWEEP (no sleep): the planning block's clock is read SHIFTED by s seconds in a mutated runner (a planning sample later than the census answer by s), over s in
        {0, 300, 539, 541, 545, 559, 560, 600, 1000} with -DeadlineUtc 600 s ahead, so the planning sample sees from 600 s down to -400 s while the real census answer has
        about 600 s. Oracle: the offer RAN and ultra-magnus started for every s (the planning sample never decides); the planning block samples no clock at all."""
        for s in (0, 300, 539, 541, 545, 559, 560, 600, 1000):
            with self.subTest(planning_shift_sec=s):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                runner = self.mutated_runner("$suppDecision = @{}\n", "$suppDecision = @{}\n", 1)
                text = runner.read_text(encoding="utf-8")
                a, b = text.index("$suppDecision = @{}\n"), text.index("$suppCensusNote = ")
                runner.write_text(text[:a] + text[a:b].replace("[DateTime]::UtcNow", f"[DateTime]::UtcNow.AddSeconds({s})") + text[b:], encoding="utf-8")
                args = self.chain_args(self.case / f"lane-P35A3-{s}", [self.specs[0]], "-Backend", "cpu", runner=runner, deadline_sec=600)
                r = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                out = r.stdout[-3000:] + r.stderr[-3000:]
                self.assertEqual(r.returncode, 0, out)
                sup = chain_result(r.stdout)["supplementary"]
                self.assertEqual([(x["status"], x.get("reason")) for x in sup], [("RAN", None)], sup)
                self.assertIn("ultra-magnus", [v for _, v, _ in self.starts()], out)
        chain = RUNNER.read_text(encoding="utf-8")
        start, end = chain.index("$suppDecision = @{}\n"), chain.index("$suppCensusNote = ")
        self.assertNotIn("[DateTime]::UtcNow", chain[start:end], "the planning block still samples the clock")
        self.assertNotIn("-NowUtc", chain[start:end], "the planning block still judges the floor")

    def test_r16_p35_a4_a_callers_alias_never_answers_the_census_helpers(self) -> None:
        """r16 (adversary pass 35 A4 on 28423e01): the census initializer called Get-VenueCensusNativeType and Get-VenueLegSpecNativeSource BY NAME, so a caller's global
        alias (Get-VenueCensusNativeType -> Get-Date) answered it: the module cached a DateTime as the census type and the census call threw a method error instead of a
        typed answer. Every census helper (those two, Initialize-VenueLegSpecNative, ConvertTo-VenueBoundMs, ConvertTo-VenueNotAfterTicks) is now called through the
        module's own function object, and a cached value that is not a [Type] with CollectWithin is never used. Rows (one process each): an alias of each helper name set
        BEFORE the import (the census answers OK and REFUSED with an answer time, the alias is never called); a cached non-type and a cached type without CollectWithin
        (same answers); and the adversary's chain input in process (-NoSupplementary, the Get-Date alias): exit 0, the alias never called."""
        pre = DV / "VenueLegSpecPreflight.psm1"
        spec = self.case / "p35-spec.json"
        spec.write_text("{}", encoding="utf-8")
        fn = "function global:Get-P35Alias { $global:p20n++; Get-Date }\n"
        probe = (f"$b = [DateTime]::UtcNow; $o = Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -BoundSec 30; $o2 = Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -OutputFiles @('{spec}') -BoundSec 30; "
                 "$e = [DateTime]::UtcNow; $in = { param($x) $x.answerUtc -is [datetime] -and $b -le $x.answerUtc -and $x.answerUtc -le $e }; "
                 "\"$($o.state) $(& $in $o) $($o2.state) $(& $in $o2) CALLS=$global:p20n\"")
        names = ("Get-VenueCensusNativeType", "Get-VenueLegSpecNativeSource", "Initialize-VenueLegSpecNative", "ConvertTo-VenueBoundMs", "ConvertTo-VenueNotAfterTicks")
        rows = [(f"alias {n}", f"$global:p20n = 0\n{fn}Set-Alias -Name '{n}' -Value Get-P35Alias -Scope Global\nImport-Module '{pre}' -Force -DisableNameChecking\n") for n in names]
        rows += [(f"cached {v}", f"$global:p20n = 0\nImport-Module '{pre}' -Force -DisableNameChecking\n& (Get-Module VenueLegSpecPreflight) {{ $script:VenueCensusNative = {v} }}\n")
                 for v in ("(Get-Date)", "[datetime]")]
        for i, (name, prelude) in enumerate(rows):
            with self.subTest(row=name):
                got = self._pwsh_script(f"p35-a4-{i}.ps1", prelude + probe + "\n")
                self.assertEqual(got[-1:], ["OK True REFUSED True CALLS=0"])
        prelude = fn + "Set-Alias -Name Get-VenueCensusNativeType -Value Get-P35Alias -Scope Global\n"
        r = self._p20_inproc(RUNNER, [self.specs[0]], prelude, "-Backend", "cpu", "-NoSupplementary", rd=self.case / "p35a4-chain")
        out = r.stdout[-3000:] + r.stderr[-3000:]
        self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("EXIT=", "CALLS="))], ["EXIT=0", "CALLS=0"], out)
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor"], out)
        # (the module's parsed commands: no command anywhere in it names one of these helpers; a string or a comment that mentions one is no call)
        called = self._pwsh_script("p35-a4-ast.ps1", f"$t = $null; $e = $null; $a = [System.Management.Automation.Language.Parser]::ParseFile('{pre}', [ref]$t, [ref]$e)\n"
                                   "foreach ($c in $a.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] }, $true)) { [string]$c.GetCommandName() }\n")
        self.assertIn("Add-Type", called, "the parse found the module's commands")
        for n in names:
            with self.subTest(by_name=n):
                self.assertNotIn(n, called, f"{n} is still called by name")

    def test_r16_p36_a1_a_census_timeout_the_deadline_cut_short_ends_planning_whatever_the_clock_reads_after(self) -> None:
        """r16 (adversary pass 36 A1 on 96066a55): a with-ultra-magnus census pass that TIMED OUT because the chain deadline was reached was retried without ultra-magnus's
        outputs, and a retry after the wall clock was corrected back answered OK, so the chain went on to the Bachelor probe; base ends planning there (exit 3). A
        TIMEOUT the deadline cut short (a deadline-limited bound, or an answer within 2 s of -DeadlineUtc) is now the deadline's: no retry, and the fall-through judges
        it at the answer time, never by a clock read after the pass.
        TIMING SWEEP (fake clock, no sleep): the runner's census loop and its TIMEOUT fall-through, read from the runner and run with the pass stubbed (the with-ultra-magnus
        answer TIMEOUT, the retry OK), over the remaining time at the TIMEOUT's answer r in {-1, 0, 1, 1.999, 2, 2.001, 3, 31, 59, 61, 90} s x the bound {30, 20} s x the
        clock after the pass minus the answer clock d in {-90, 0, +5} s x a census with and without ultra-magnus's outputs listed. Oracle: cut = bound < 30 or r <= 2 ->
        no retry, planning stopped (planDeadlineHit); otherwise with ultra-magnus listed -> the retry answers OK; without it -> SPEC_READ_TIMEOUT."""
        chain = RUNNER.read_text(encoding="utf-8")
        a, b = chain.index("    foreach ($withUm in "), chain.index("    } elseif ($og.state -cne 'OK') { Stop-Usage")
        block = chain[a:b] + "    }\n"
        stub = ("function Get-VenueChainOutputRefusal { param([string[]]$SpecPaths, [string[]]$OutputFiles = @(), [string[]]$OutputTopDirs = @(), [string[]]$OutputTopPatterns = @(), "
                "[string[]]$OutputDeepDirs = @(), [double]$BoundSec, $NotAfterUtc = $null, [string[]]$JudgedKeys = @(), [string[]]$JudgedPaths = @()) "
                "$um = 0; foreach ($f in $OutputFiles) { if ([string]$f -like '*ultra-magnus.claim.json') { $um++ } }; $calls.Add($(if ($um) { 'U' } else { 'B' })); "
                "[pscustomobject]@{ state = $states[$calls.Count - 1]; reason = 'stub'; specKeys = [string[]]@(); answerUtc = $answerAt } }")
        lines = [f"Import-Module '{MODULE}' -Force -DisableNameChecking",
                 "$suppRoomCommand = & (Get-Module VenueChain) { ${function:Test-VenueSupplementaryRoom} }",
                 "$deadline = [datetime]::SpecifyKind([datetime]'2026-12-19T18:00:00', 'Utc')",
                 "function Get-VenueClaimPath { param($Venue, $ClaimDir) \"C:\\p36\\claims\\$Venue.claim.json\" }",
                 "function Get-VenueLegSpecReadBoundSec { param($DeadlineUtc, $CapSec) $gb }",
                 "function Write-ChainDiag { param($m) }", "function Stop-Usage { param($m) $script:stopped = ($m -split ' ', 2)[0] }", stub,
                 "$suppEnabled = $true; $chainLogFs = 'C:\\p36\\chain.log'; $ClaimDir = 'C:\\p36\\claims'; $Venue = 'bachelor'; $RunDir = 'C:\\p36\\run'",
                 "$claimFiles = @('C:\\p36\\claims\\bachelor.claim.json'); $ticketDirs = @(); $guardSpecs = @('C:\\p36\\s.json'); $sheetFs = 'C:\\p36\\sheets'; $stripOnly = $true",
                 "$topDirs = @($RunDir); $runNoUm = '^x\\z'; $runWithUm = '^y\\z'; $legAlts = [System.Collections.Generic.List[object]]::new()",
                 "$plan = @([pscustomobject]@{ name = '01-sp-a-cpu'; spec = 'C:\\p36\\s.json'; specIdentity = 'k' })",
                 "$blockSb = [scriptblock]::Create(" + "'" + block.replace("[DateTime]::UtcNow", "$decideNow").replace("'", "''") + "')"]
        rs = (Fraction(-1), Fraction(0), Fraction(1), Fraction(1999, 1000), Fraction(2), Fraction(2001, 1000), Fraction(3), Fraction(31), Fraction(59), Fraction(61), Fraction(90))
        rows = []
        for um in (True, False):
            for gb in (30, 20):
                for r in rs:
                    for d in (Fraction(-90), Fraction(0), Fraction(5)):
                        rows.append((um, gb, r, d))
                        lines.append(f"$umListed = ${str(um).lower()}; $gb = {gb}.0; $states = @('TIMEOUT', 'OK'); $answerAt = $deadline.AddTicks({-int(r * 10_000_000)}); "
                                     f"$decideNow = $answerAt.AddTicks({int(d * 10_000_000)}); $calls = [System.Collections.Generic.List[string]]::new(); $planDeadlineHit = $false; "
                                     "$stopped = ''; $suppPossible = $false; $og = $null; $suppCensusNote = 'INIT'; . $blockSb; \"$($calls -join ',') $($og.state) $planDeadlineHit [$stopped]\"")
        got = self._pwsh_script("p36-a1-sweep.ps1", "\n".join(lines) + "\n", timeout=600)
        self.assertEqual(len(got), len(rows), got[-3:])
        bad = []
        for (um, gb, r, d), g in zip(rows, got):
            cut = gb < 30 or r <= 2
            if um:
                want = "U TIMEOUT True []" if cut else "U,B OK False []"
            else:
                want = "B TIMEOUT True []" if cut else "B TIMEOUT False [SPEC_READ_TIMEOUT]"
            if g != want:
                bad.append((um, gb, float(r), float(d), g, want))
        self.assertEqual(bad[:12], [], f"{len(bad)} of {len(rows)} points disagree with the oracle")

    def test_r16_p36_a2_a_spec_read_runs_on_the_type_selected_for_this_source(self) -> None:
        """r16 (adversary pass 36 A2 on 96066a55): the census ran on the type the module selected for its own source revision, but the spec reads
        (Read-VenueLegSpecBytesWithin, and the lease batch's Read-SpecBytesWithin, whose body travels alone to the claim-guard worker) still called the process-wide
        VenueLegSpecNative, which an older revision may have compiled (one without the cap re-test). A marker type stands in for that older type (its ReadWithin answers
        FAILED 'STALE-TYPE'); in ONE process that compiled it first: the module's read answers OK; the lease batch body, handed the module's selected type the way the
        script hands it ($VenueSpecReadType, a global in the worker), answers OK; with no type handed it keeps the process-wide type (control: STALE-TYPE)."""
        pre = DV / "VenueLegSpecPreflight.psm1"
        text = pre.read_text(encoding="utf-8")
        src = text[text.index("Add-Type -TypeDefinition @'\n") + len("Add-Type -TypeDefinition @'\n"):text.index("\n'@")]
        head = "        bytes = null; error = null; identity = null;\n        if (timeoutMs <= 0 || Past(notAfterTicks)) { return 2; }"
        self.assertEqual(src.count(head), 1)
        stale = self.case / "p36-stale.cs"
        stale.write_text(src.replace(head, "        bytes = null; error = null; identity = null;\n        if (path != null) { error = \"STALE-TYPE\"; return 1; }\n"
                                     "        if (timeoutMs <= 0 || Past(notAfterTicks)) { return 2; }"), encoding="utf-8")
        spec = self.case / "p36-spec.json"
        spec.write_text("{}", encoding="utf-8")
        batch = DV / "Invoke-VenueLeaseBatch.ps1"
        body = ("$t = $null; $e = $null; $a = [System.Management.Automation.Language.Parser]::ParseFile('" + str(batch) + "', [ref]$t, [ref]$e)\n"
                "$fn = $a.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Read-SpecBytesWithin' }, $true)[0]\n"
                ". ([scriptblock]::Create($fn.Extent.Text))\n")
        script = (f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{stale}'))\nImport-Module '{pre}' -Force -DisableNameChecking\n" + body +
                  f"$r = Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec 30; 'MODULE ' + $r.state + ' ' + $r.error\n"
                  f"$r = Read-SpecBytesWithin -Path '{spec}' -BoundSec 30; 'BATCH-UNSET ' + $r.state + ' ' + $r.error\n"
                  "$global:VenueSpecReadType = & (Get-Module VenueLegSpecPreflight) { $script:VenueCensusNative }\n"
                  f"$r = Read-SpecBytesWithin -Path '{spec}' -BoundSec 30; 'BATCH-SET ' + $r.state + ' ' + $r.error\n")
        got = self._pwsh_script("p36-a2.ps1", script)
        self.assertEqual(got[-3:], ["MODULE OK ", "BATCH-UNSET FAILED STALE-TYPE", "BATCH-SET OK "])
        btext = batch.read_text(encoding="utf-8")
        # (r17 pass 38 A3: the type is read from the module object the script's own Import-Module -PassThru returned, test_r17_p38_a3)
        self.assertIn("$VenueSpecReadType = & $venuePreflightModule { $script:VenueCensusNative }", btext, "the script hands the body the selected type")
        self.assertIn("VenueSpecReadType = $VenueSpecReadType", btext, "the claim-guard worker is handed the selected type")

    def test_r16_p36_a3_a_census_answer_with_no_time_suppresses_the_offer_under_strict_mode(self) -> None:
        """r16 (adversary pass 36 A3 on 96066a55): the chain read $og.answerUtc as a property, so under a caller's Set-StrictMode -Version Latest a census from a
        preflight module that gives no answer time (an older revision's OK {state, reason, specKeys}) threw PropertyNotFoundStrict and ended the chain before
        CHAIN_START. The answer time is now read through PSObject: none is no room, so the Bachelor leg runs and the offer is NOT_CENSUSED. Rows (in process, strict):
        a sibling preflight with no answer time on any answer; control: the head's own preflight (the offer RAN)."""
        for i, strip in enumerate((True, False)):
            with self.subTest(no_answer_time=strip):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                runner = self.mutated_runner("$here = $PSScriptRoot", "$here = $PSScriptRoot", 1)
                if strip:
                    pf = runner.parent / "VenueLegSpecPreflight.psm1"
                    pt = pf.read_text(encoding="utf-8")
                    self.assertGreater(pt.count("; answerUtc = $answerUtc }"), 0)
                    pf.write_text(pt.replace("; answerUtc = $answerUtc }", " }"), encoding="utf-8")
                r = self._p20_inproc(runner, [self.specs[0]], "Set-StrictMode -Version Latest\n", "-Backend", "cpu", "-SupplementaryHeldSec", "0", rd=self.case / f"p36a3-{i}")
                out = r.stdout[-3000:] + r.stderr[-3000:]
                self.assertIn("EXIT=0", r.stdout.splitlines(), out)
                self.assertNotIn("PropertyNotFound", r.stdout + r.stderr, out)
                sup = chain_result(r.stdout)["supplementary"]
                self.assertEqual([(s["status"], s.get("reason")) for s in sup], [("SKIPPED", "NOT_CENSUSED")] if strip else [("RAN", None)], sup)
                self.assertIn("bachelor", [v for _, v, _ in self.starts()], out)

    def _p37_fake_bound(self) -> Path:
        """As _p35_fake_bound, with a wait given up (WaitFor on a task that never runs) and a sticky expiry read twice."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        bound = text[text.index("    sealed class Bound {"):text.index("    static string HandleKey(")]
        bound = bound.replace("sw.ElapsedMilliseconds", "P37Fake.NextMs()").replace("DateTime.UtcNow.Ticks", "P37Fake.NextWall()")
        src = ("using System;\n"
               "public static class P37Fake {\n"
               "    public static long[] Ms = new long[] { 0 }; public static int Mi; public static long[] Wall = new long[] { 0 }; public static int Wi;\n"
               "    public static long NextMs() { long v = Ms[Math.Min(Mi, Ms.Length - 1)]; Mi++; return v; }\n"
               "    public static long NextWall() { long v = Wall[Math.Min(Wi, Wall.Length - 1)]; Wi++; return v; }\n"
               "    public static void Set(long[] ms, long[] wall) { Ms = ms; Mi = 0; Wall = wall; Wi = 0; }\n"
               "}\n"
               "public static class P37Host {\n"
               "    static bool Past(long n) { return n > 0 && P37Fake.NextWall() >= n; }\n"
               + bound +
               "    public static string GiveUp(long[] ms, long[] wall, int capMs, long notAfter) {\n"
               "        P37Fake.Set(ms, wall); Bound b = new Bound(capMs, notAfter);\n"
               "        bool done = b.WaitFor(new System.Threading.Tasks.Task(() => { }));\n"
               "        long at; bool o = b.OverAt(out at);\n"
               "        return done + \" \" + o + \" \" + at;\n"
               "    }\n"
               "    public static string Sticky(long[] ms, long[] wall, int capMs, long notAfter) {\n"
               "        P37Fake.Set(ms, wall); Bound b = new Bound(capMs, notAfter);\n"
               "        long a1; bool o1 = b.OverAt(out a1); long a2; bool o2 = b.OverAt(out a2);\n"
               "        return o1 + \" \" + a1 + \" \" + o2 + \" \" + a2;\n"
               "    }\n"
               "}\n")
        p = self.case / "p37-fake-bound.cs"
        p.write_text(src, encoding="utf-8")
        return p

    def test_r16_p37_a1_an_expiry_answers_the_sample_that_decided_it_whatever_the_clock_reads_after(self) -> None:
        """r16 (adversary pass 37 A1 on 55661dc9): a wait given up at the absolute end (LeftMs read 18:00:00Z) was stamped by a FRESH wall sample after it, which a clock
        corrected back read with 89 s left, so the deadline-cut census TIMEOUT was retried and the Bachelor probe could start; a sticky expiry (the worker's Check, then the
        caller's OverAt) was re-stamped the same way. The expiry is now stamped once, with the sample that decided it.
        TIMING SWEEP (fake clocks, no sleep): the module's Bound with its stopwatch and wall clock scripted. Given up at the end: the deciding wall sample at the end
        N + {0, 1 tick, 1 s} x the next wall sample (a clock corrected back) N - {89 s, 1 tick, 0}; given up at the cap (control); and a sticky expiry read twice, the second
        time with the clock back. Oracle: every stamp is the deciding sample (a cap's: the wall sample after it)."""
        n = 638_000_000_000_000_000
        lines = [f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{self._p37_fake_bound()}'))"]
        rows = []
        for end in (n, n + 1, n + 10_000_000):
            for back in (n - 890_000_000, n - 1, n):
                rows.append(("giveup", end, back, f"False True {end}"))
                lines.append(f"[P37Host]::GiveUp([long[]]@(1000), [long[]]@({end}, {back}), 30000, {n})")
                rows.append(("sticky", end, back, f"True {end} True {end}"))
                lines.append(f"[P37Host]::Sticky([long[]]@(1000), [long[]]@({end}, {back}), 30000, {n})")
        rows.append(("cap", n - 1_000_000_000, n - 999_000_000, f"False True {n - 999_000_000}"))
        lines.append(f"[P37Host]::GiveUp([long[]]@(30000), [long[]]@({n - 1_000_000_000}, {n - 999_000_000}), 30000, {n})")
        got = self._pwsh_script("p37-a1-sweep.ps1", "\n".join(lines) + "\n", timeout=300)
        self.assertEqual(len(got), len(rows), got[-3:])
        self.assertEqual([(k, e, b, g, w) for (k, e, b, w), g in zip(rows, got) if g != w], [])

    def test_r16_p37_a2_an_answer_is_timed_when_the_comparison_gives_it(self) -> None:
        """r16 (adversary pass 37 A2 on 55661dc9): Get-VenueChainOutputRefusal kept the native pass's answer time for an OK or a REFUSED it decided LATER, after its keyed
        comparison, so a pause there (native answer with 60.05 s left, comparison done with 59.8 s) read room and let a supplementary-only refusal end the chain (exit 2).
        The answer time is now the later of the native answer and a wall sample once the comparison is done, and an answer given at or after -NotAfterUtc is TIMEOUT.
        Seam: a copy of the module that pauses 2.5 s before the comparison. Rows: REFUSED and OK with no end (the time is at least the pause's end), and REFUSED with an
        end 1.5 s ahead (TIMEOUT, timed at or after the end)."""
        runner = self.mutated_runner("$here = $PSScriptRoot", "$here = $PSScriptRoot", 1)
        pf = runner.parent / "VenueLegSpecPreflight.psm1"
        anchor = "    # (r2 adversary pass 2 A6: one keyed lookup per output"
        pt = pf.read_text(encoding="utf-8")
        self.assertEqual(pt.count(anchor), 1)
        pf.write_text(pt.replace(anchor, "    Start-Sleep -Milliseconds 2500   # (p37 A2 seam: the pause before the comparison)\n" + anchor), encoding="utf-8")
        spec = self.case / "p37-spec.json"
        spec.write_text("{}", encoding="utf-8")
        script = (f"Import-Module '{pf}' -Force -DisableNameChecking\n"
                  f"$b = [DateTime]::UtcNow; $o = Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -OutputFiles @('{spec}') -BoundSec 30; \"$($o.state) $($o.answerUtc -ge $b.AddMilliseconds(2500))\"\n"
                  f"$b = [DateTime]::UtcNow; $o = Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -BoundSec 30; \"$($o.state) $($o.answerUtc -ge $b.AddMilliseconds(2500))\"\n"
                  f"$n = [DateTime]::UtcNow.AddMilliseconds(1500); $o = Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -OutputFiles @('{spec}') -BoundSec 30 -NotAfterUtc $n; \"$($o.state) $($o.answerUtc -ge $n)\"\n")
        got = self._pwsh_script("p37-a2.ps1", script)
        self.assertEqual(got[-3:], ["REFUSED True", "OK True", "TIMEOUT True"])

    def test_r16_p37_a3_a_callers_parameter_default_never_hides_the_selected_type(self) -> None:
        """r16 (adversary pass 37 A3 on 55661dc9): the lease batch's Read-SpecBytesWithin read $VenueSpecReadType through the Get-Variable cmdlet, so a caller's
        $PSDefaultParameterValues['Get-Variable:Exclude'] hid it and the read fell back to the process-wide type an older revision compiled. The value is read through
        the session-state API. Row: the marker stale type (as test_r16_p36_a2), the selected type handed, that default set: the read answers OK."""
        pre = DV / "VenueLegSpecPreflight.psm1"
        text = pre.read_text(encoding="utf-8")
        src = text[text.index("Add-Type -TypeDefinition @'\n") + len("Add-Type -TypeDefinition @'\n"):text.index("\n'@")]
        head = "        bytes = null; error = null; identity = null;\n        if (timeoutMs <= 0 || Past(notAfterTicks)) { return 2; }"
        self.assertEqual(src.count(head), 1)
        stale = self.case / "p37-stale.cs"
        stale.write_text(src.replace(head, "        bytes = null; error = null; identity = null;\n        if (path != null) { error = \"STALE-TYPE\"; return 1; }\n"
                                     "        if (timeoutMs <= 0 || Past(notAfterTicks)) { return 2; }"), encoding="utf-8")
        spec = self.case / "p37-spec3.json"
        spec.write_text("{}", encoding="utf-8")
        batch = DV / "Invoke-VenueLeaseBatch.ps1"
        script = (f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{stale}'))\nImport-Module '{pre}' -Force -DisableNameChecking\n"
                  "$t = $null; $e = $null; $a = [System.Management.Automation.Language.Parser]::ParseFile('" + str(batch) + "', [ref]$t, [ref]$e)\n"
                  "$fn = $a.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Read-SpecBytesWithin' }, $true)[0]\n"
                  ". ([scriptblock]::Create($fn.Extent.Text))\n"
                  "$global:VenueSpecReadType = & (Get-Module VenueLegSpecPreflight) { $script:VenueCensusNative }\n"
                  "$global:PSDefaultParameterValues['Get-Variable:Exclude'] = 'VenueSpecReadType'\n"
                  f"$r = Read-SpecBytesWithin -Path '{spec}' -BoundSec 30; 'HIDDEN ' + $r.state + ' ' + $r.error\n")
        got = self._pwsh_script("p37-a3.ps1", script)
        self.assertEqual(got[-1:], ["HIDDEN OK "])

    def test_r17_p38_a1_a_cap_seen_after_a_sample_at_the_end_keeps_the_ends_stamp_whatever_the_clock_reads_after(self) -> None:
        """r17 (adversary pass 38 A1 on 13e3dc84): Bound.OverAt re-tested the cap after its wall sample even when that sample had ALREADY reached the absolute end, and
        re-stamped the expiry with a second wall sample: a clock corrected back between the two (stopwatch 29999 then 30000 ms, wall 18:00:00Z then 17:58:30Z) timed the
        deadline-cut TIMEOUT 90 s before the end, so the chain retried it and the retry could enter the Bachelor probe. A sample that reached the end decides alone and is
        the stamp; a cap seen only by the re-test is stamped by the later of the two wall samples (a stamp never moves back past a sample already read).
        TIMING SWEEP (fake clocks, no sleep): the module's Bound with its stopwatch and wall clock scripted, read twice (the second answer is the sticky stamp). The first
        stopwatch reading m1 in {29900, 29975, 29999, 30000, 30001} ms x the pause p before the re-test in {0, 1, 25, 200} ms (m2 = m1 + p) x the first wall sample w1 at
        the end N + {-1 s, -1 tick, 0, +1 tick} x the second wall sample w2 = w1 + {-90 s, -1 tick, 0, +1 tick, +1 s}. Oracle: m1 >= cap or w1 >= N -> over, stamped w1;
        else m2 >= cap -> over, stamped max(w1, w2); else not over, timed w1."""
        n = 638_000_000_000_000_000
        cap = 30000
        lines = [f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{self._p37_fake_bound()}'))"]
        rows = []
        for m1 in (29900, 29975, 29999, 30000, 30001):
            for p in (0, 1, 25, 200):
                for o1 in (-10_000_000, -1, 0, 1):
                    for d in (-900_000_000, -1, 0, 1, 10_000_000):
                        w1, w2 = n + o1, n + o1 + d
                        rows.append((m1, m1 + p, w1, w2))
                        lines.append(f"[P37Host]::Sticky([long[]]@({m1}, {m1 + p}), [long[]]@({w1}, {w2}), {cap}, {n})")
        got = self._pwsh_script("p38-a1-sweep.ps1", "\n".join(lines) + "\n", timeout=600)
        self.assertEqual(len(got), len(rows), got[-3:])
        bad = []
        for (m1, m2, w1, w2), g in zip(rows, got):
            if m1 >= cap or w1 >= n:
                want, have = f"True {w1} True {w1}", g
            elif m2 >= cap:
                s = max(w1, w2)
                want, have = f"True {s} True {s}", g
            else:
                want, have = f"False {w1}", " ".join(g.split(" ")[:2])
            if have != want:
                bad.append((m1, m2, w1 - n, w2 - n, g, want))
        self.assertEqual(bad[:12], [], f"{len(bad)} of {len(rows)} points disagree with the oracle")
        self.assertTrue(any(m1 < cap <= m2 and w1 >= n and w2 < n for m1, m2, w1, w2 in rows), "the sweep holds the adversary's input")

    def _p38_given_module(self) -> Path:
        """A copy of VenueLegSpecPreflight.psm1 (with its siblings) whose answer finalizer ($given in Get-VenueChainOutputRefusal) reads a scripted stopwatch and wall
        clock (P38Fake), so the wrapper's own timing is swept without a sleep; the native pass still runs for real."""
        pre = DV / "VenueLegSpecPreflight.psm1"
        text = pre.read_text(encoding="utf-8")
        fs = text.index("function Get-VenueChainOutputRefusal {")
        fe = text.index("function Resolve-VenueFileSystemPath {")
        fn = text[fs:fe]
        gs = fn.index("    $given = {")
        ge = fn.index("\n    }\n", gs) + len("\n    }\n")
        given = fn[gs:ge].replace("[DateTime]::UtcNow", "[DateTime]::new([P38Fake]::NextWall(), [DateTimeKind]::Utc)")
        # (r18 pass 39 A1: the wrapper also reads its stopwatch before the dispatch, for what is left of the cap; only the finalizer's reads are scripted)
        fn = fn[:gs] + given.replace("$callClock.ElapsedMilliseconds", "[P38Fake]::NextMs()") + fn[ge:]
        folder = self.case / "p38-given" / "dual-venue"
        return copy_with_siblings(pre, folder, text[:fs] + fn + text[fe:])

    def test_r17_p38_a2_a_census_answer_given_after_the_relative_cap_is_a_timeout(self) -> None:
        """r17 (adversary pass 38 A2 on 13e3dc84): Get-VenueChainOutputRefusal re-tested an OK or a REFUSED it gives after its keyed comparison against the absolute end
        only, never against the relative cap: with a 30 s census, a native answer at +29.9 s and the comparison done at +30.1 s (end at +120 s) published REFUSED, and
        the chain ended exit 2 where the TIMEOUT retry without ultra-magnus was owed. The wrapper now carries a stopwatch from the call's entry: an answer it gives at or
        after the cap is TIMEOUT (the cap tested before and again after its wall sample, as Bound.OverAt does), timed by the later wall sample.
        TIMING SWEEP (fake stopwatch and wall clock in the finalizer, no sleep): the first stopwatch reading e1 in {29000, 29900, 29999, 30000, 30001, 31000} ms x the
        pause p before the re-test in {0, 1, 100, 1000} ms (e2 = e1 + p) x the first wall sample w1 at the end + {-90 s, -1 tick, 0, +1 tick} x the second wall sample
        w2 = w1 + {-90 s, 0, +1 s} x a REFUSED and an OK answer. Oracle: w1 >= end -> TIMEOUT at w1; e1 >= cap -> TIMEOUT at w1; e2 >= cap -> TIMEOUT at max(w1, w2);
        else the answer itself at w1."""
        pf = self._p38_given_module()
        spec = self.case / "p38-spec.json"
        spec.write_text("{}", encoding="utf-8")
        end = 693_000_000_000_000_000   # (a UTC time decades ahead: the real native pass never reaches it)
        fake = self.case / "p38-fake.cs"
        fake.write_text("using System;\npublic static class P38Fake {\n"
                        "    static long[] Ms = new long[] { 0 }; static int Mi; static long[] Wall = new long[] { 0 }; static int Wi;\n"
                        "    public static long NextMs() { long v = Ms[Math.Min(Mi, Ms.Length - 1)]; Mi++; return v; }\n"
                        "    public static long NextWall() { long v = Wall[Math.Min(Wi, Wall.Length - 1)]; Wi++; return v; }\n"
                        "    public static void Set(long[] ms, long[] wall) { Ms = ms; Mi = 0; Wall = wall; Wi = 0; }\n}\n", encoding="utf-8")
        lines = [f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{fake}'))", f"Import-Module '{pf}' -Force -DisableNameChecking",
                 f"$end = [DateTime]::new({end}, [DateTimeKind]::Utc)"]
        rows = []
        for refused in (True, False):
            outputs = f" -OutputFiles @('{spec}')" if refused else ""
            for e1 in (29000, 29900, 29999, 30000, 30001, 31000):
                for p in (0, 1, 100, 1000):
                    for o1 in (-900_000_000, -1, 0, 1):
                        for d in (-900_000_000, 0, 10_000_000):
                            w1, w2 = end + o1, end + o1 + d
                            rows.append((refused, e1, e1 + p, w1, w2))
                            lines.append(f"[P38Fake]::Set([long[]]@({e1}, {e1 + p}), [long[]]@({w1}, {w2})); $o = Get-VenueChainOutputRefusal -SpecPaths @('{spec}'){outputs} "
                                         "-BoundSec 30 -NotAfterUtc $end; \"$($o.state) $($o.answerUtc.Ticks)\"")
        got = self._pwsh_script("p38-a2-sweep.ps1", "\n".join(lines) + "\n", timeout=600)
        self.assertEqual(len(got), len(rows), got[-3:])
        bad = []
        for (refused, e1, e2, w1, w2), g in zip(rows, got):
            if w1 >= end or e1 >= 30000:
                want = f"TIMEOUT {w1}"
            elif e2 >= 30000:
                want = f"TIMEOUT {max(w1, w2)}"
            else:
                want = f"{'REFUSED' if refused else 'OK'} {w1}"
            if g != want:
                bad.append((refused, e1, e2, w1 - end, w2 - end, g, want))
        self.assertEqual(bad[:12], [], f"{len(bad)} of {len(rows)} points disagree with the oracle")
        self.assertIn("[P38Fake]::NextMs()", pf.read_text(encoding="utf-8"), "the finalizer reads the call's stopwatch")
        # (the FAILED answer goes through the same finalizer: a FAILED given after the cap is TIMEOUT, as the native pass answers one)
        fn = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        fn = fn[fn.index("function Get-VenueChainOutputRefusal {"):fn.index("function Resolve-VenueFileSystemPath {")]
        self.assertRegex(fn, r"if \(\$rc -eq 1\) \{ return \(& \$given ")

    def test_r17_p38_a3_the_batch_takes_the_selected_type_from_its_own_preflight_import(self) -> None:
        """r17 (adversary pass 38 A3 on 13e3dc84): the lease batch read the preflight module's selected native type through `Get-Module VenueLegSpecPreflight` BY NAME,
        so an in-process caller's Get-Module wrapper that emits nothing for that name made the script stop (BadExpression) before its typed preflight. The type is now
        read from the module object its own `Import-Module -PassThru` returned. Row: the script's import lines run in process with that wrapper defined: the type is the
        module's selected census type; and no command of the script names the module by Get-Module."""
        batch = DV / "Invoke-VenueLeaseBatch.ps1"
        btext = batch.read_text(encoding="utf-8")
        i = btext.index("Import-Module (Join-Path $here 'VenueLegSpecPreflight.psm1')")
        a = btext.rindex("\n", 0, i) + 1
        b = btext.index("\n", btext.index("$VenueSpecReadType = "))
        part = self.case / "p38-a3-part.ps1"
        part.write_text(btext[a:b] + "\n", encoding="utf-8")
        script = ("function global:Get-Module { if (\"$args\" -match 'VenueLegSpecPreflight') { $global:p38n++; return }; Microsoft.PowerShell.Core\\Get-Module @args }\n"
                  f"$global:p38n = 0; $here = '{DV}'\n"
                  f"try {{ . '{part}' }} catch {{ 'THREW ' + ($_.Exception.Message -replace '\\s+', ' ') }}\n"
                  "$want = & (Microsoft.PowerShell.Core\\Get-Module VenueLegSpecPreflight) { $script:VenueCensusNative }\n"
                  "\"TYPE $($VenueSpecReadType -is [type]) $($null -ne $want -and [object]::ReferenceEquals($VenueSpecReadType, $want))\"\n")
        got = self._pwsh_script("p38-a3.ps1", script)
        self.assertEqual(got[-1:], ["TYPE True True"], got)
        called = self._pwsh_script("p38-a3-ast.ps1", f"$t = $null; $e = $null; $a = [System.Management.Automation.Language.Parser]::ParseFile('{batch}', [ref]$t, [ref]$e)\n"
                                   "foreach ($c in $a.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] -and $n.GetCommandName() -eq 'Get-Module' }, $true)) { $c.Extent.Text }\n")
        self.assertTrue(called, "the parse found the script's Get-Module calls")
        self.assertEqual([c for c in called if "VenueLegSpecPreflight" in c], [], "the script still names the preflight module by Get-Module")

    def test_r17_p39_a1_the_native_bound_is_what_is_left_of_the_callers_cap(self) -> None:
        """r17 (adversary pass 39 A1 on 7b5ccb49): the census wrapper started its stopwatch at entry but still handed the native pass a FRESH -BoundSec, so a 29 s pause
        before the dispatch and an output listing that stalled let the call return at about +59 s under a 30 s cap; the spec reads (Read-VenueLegSpecBytesWithin and the
        lease batch's Read-SpecBytesWithin) had the same shape. Each now starts a stopwatch at entry and hands the native call only what is left of the cap.
        TIMING SWEEP (fake stopwatch, recording native type, no sleep): the elapsed time at the dispatch e in {0, 1, 1000, 29000, 29999, 30000, 30001, 45000} ms x the
        three wrappers, -BoundSec 30. Oracle: the native call is handed max(0, 30000 - e) ms."""
        pre = DV / "VenueLegSpecPreflight.psm1"
        text = pre.read_text(encoding="utf-8")
        for fn in ("function Get-VenueChainOutputRefusal {", "function Read-VenueLegSpecBytesWithin {"):
            a = text.index(fn)
            b = text.index("\nfunction ", a + 1)
            text = text[:a] + text[a:b].replace("[System.Diagnostics.Stopwatch]::StartNew()", "$global:p39Clock") + text[b:]
        text = text.replace("$script:VenueCensusNative::CollectWithinFrom(", "[P39Rec]::CollectWithinFrom(").replace("$script:VenueCensusNative::ReadWithinFrom(", "[P39Rec]::ReadWithinFrom(")
        pf = copy_with_siblings(pre, self.case / "p39-a1" / "dual-venue", text)
        rec = self.case / "p39-rec.cs"
        # (r18 pass 40 A1: the wrappers now hand the native call the CAP and their entry's monotonic origin, so a pause after the hand-over is counted too; the recorder
        # keeps the cap, the origin and the timestamp at its own entry)
        rec.write_text("using System;\npublic static class P39Rec {\n    public static int LastMs = -1; public static long Origin; public static long Entry;\n"
                       "    static void Note(int timeoutMs, long origin) { LastMs = timeoutMs; Origin = origin; Entry = System.Diagnostics.Stopwatch.GetTimestamp(); }\n"
                       "    public static int CollectWithinFrom(string[] a, string[] b, string[] c, string[] d, string[] e, int timeoutMs, long n, long origin, out string[] k, out string[] p, out string[] o, out string err, out long at) {\n"
                       "        Note(timeoutMs, origin); k = null; p = null; o = null; err = null; at = DateTime.UtcNow.Ticks; return 2; }\n"
                       "    public static int ReadWithinFrom(string path, int delayMs, int timeoutMs, long n, long origin, out byte[] bytes, out string error, out string identity) {\n"
                       "        Note(timeoutMs, origin); bytes = null; error = null; identity = null; return 2; }\n"
                       "    public static int ReadWithinFrom(string path, int delayMs, int timeoutMs, long n, long origin, out byte[] bytes, out string error) { string i; return ReadWithinFrom(path, delayMs, timeoutMs, n, origin, out bytes, out error, out i); }\n"
                       "    public static int ReadWithin(string path, int delayMs, int timeoutMs, long n, out byte[] bytes, out string error) { LastMs = -2; bytes = null; error = null; return 2; }\n"
                       "}\n", encoding="utf-8")
        spec = self.case / "p39-spec.json"
        spec.write_text("{}", encoding="utf-8")
        batch = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        a = batch.index("function Read-SpecBytesWithin(")
        body = batch[a:batch.index("\nfunction ", a + 1)].replace("[System.Diagnostics.Stopwatch]::StartNew()", "$global:p39Clock")
        lifted = self.case / "p39-batch-read.ps1"
        lifted.write_text(body + "\n", encoding="utf-8")
        lines = [f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{rec}'))", f"Import-Module '{pf}' -Force -DisableNameChecking", f". '{lifted}'",
                 "$global:VenueSpecReadType = [P39Rec]",
                 "function New-P39Clock([long]$e) { $c = [pscustomobject]@{ e = $e }; $c | Add-Member -MemberType ScriptProperty -Name ElapsedMilliseconds -Value { $this.e }; $c }"]
        rows = []
        for e in (0, 1, 1000, 29000, 29999, 30000, 30001, 45000):
            for w, call in (("census", f"$null = Get-VenueChainOutputRefusal -SpecPaths @('{spec}') -BoundSec 30"),
                            ("read", f"$null = Read-VenueLegSpecBytesWithin -Path '{spec}' -BoundSec 30"),
                            ("batch", f"$null = Read-SpecBytesWithin -Path '{spec}' -BoundSec 30")):
                rows.append((w, e))
                lines.append(f"$global:p39Clock = New-P39Clock {e}; [P39Rec]::LastMs = -1; $t0 = [Diagnostics.Stopwatch]::GetTimestamp(); {call}; "
                             f"\"{w} $([P39Rec]::LastMs) $($t0 -le [P39Rec]::Origin -and [P39Rec]::Origin -le [P39Rec]::Entry)\"")
        got = self._pwsh_script("p39-a1-sweep.ps1", "\n".join(lines) + "\n", timeout=300)
        self.assertEqual(len(got), len(rows), got[-3:])
        # (r18 pass 40 A1: oracle: the native call gets the whole cap and an origin taken at the wrapper's entry, at or before its own entry; whatever the stopwatch the
        # wrapper keeps for its own finalizer reads, the native pass counts from that origin)
        bad = [(w, e, g) for (w, e), g in zip(rows, got) if g != f"{w} 30000 True"]
        self.assertEqual(bad, [], f"{len(bad)} of {len(rows)} points disagree with the oracle")

    def _p39_fake_bound(self) -> Path:
        """The module's Bound with its stopwatch and wall clock scripted (as _p37_fake_bound), shared across threads, and a hook run INSIDE the first wall read, so a
        second thread (a waiter giving up) runs while the first thread holds a wall sample it has not acted on yet."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        bound = text[text.index("    sealed class Bound {"):text.index("    static string HandleKey(")]
        bound = bound.replace("sw.ElapsedMilliseconds", "P39Fake.NextMs()").replace("DateTime.UtcNow.Ticks", "P39Fake.NextWall()")
        # (r18 pass 40 A2: the waiter no longer waits for a worker inside Wall(), so pass 39 A2's pause is placed where the adversary put it: the worker has OBSERVED its
        # end sample (Wall() returned it) and pauses before it stamps (Expire); the waiter's own view right after it gives up is kept)
        self.assertEqual(bound.count("if (capped || atEnd) { Expire(nowTicks);"), 1)
        bound = bound.replace("if (capped || atEnd) { Expire(nowTicks);", "if (capped || atEnd) { P39Fake.Pause(); Expire(nowTicks);")
        # (r18 pass 41 A1: a hook right after Expire's read of the latest published sample, where another thread can publish an end before the stamp)
        snap = "long s = Math.Max(atTicks, System.Threading.Interlocked.Read(ref latest));"
        self.assertEqual(bound.count(snap), 1)
        bound = bound.replace(snap, snap + " P39Fake.InExpire();")
        src = ("using System;\nusing System.Threading;\n"
               "public static class P39Fake {\n"
               "    static long[] Ms = new long[] { 0 }; static int Mi; static long[] Wall = new long[] { 0 }; static int Wi;\n"
               "    public static Action<int> OnWall; public static Action OnPause; public static Action OnExpire;\n"
               "    public static void InExpire() { Action h = OnExpire; OnExpire = null; if (h != null) { h(); } }\n"
               "    public static long NextMs() { int i = Interlocked.Increment(ref Mi) - 1; return Ms[Math.Min(i, Ms.Length - 1)]; }\n"
               "    public static long NextWall() { int i = Interlocked.Increment(ref Wi) - 1; long v = Wall[Math.Min(i, Wall.Length - 1)]; Action<int> h = OnWall; if (h != null) { h(i); } return v; }\n"
               "    public static void Pause() { Action h = OnPause; OnPause = null; if (h != null) { h(); } }\n"
               "    public static void Set(long[] ms, long[] wall) { Ms = ms; Mi = 0; Wall = wall; Wi = 0; OnWall = null; OnPause = null; OnExpire = null; }\n"
               "}\n"
               "public static class P39Host {\n"
               "    static bool Past(long n) { return n > 0 && P39Fake.NextWall() >= n; }\n"
               + bound +
               "    public static string Race(long[] ms, long[] wall, int capMs, long notAfter) {\n"
               "        P39Fake.Set(ms, wall); Bound b = new Bound(capMs, notAfter); Thread waiter = null; long seen = -1;\n"
               "        P39Fake.OnPause = () => { waiter = new Thread(() => { b.WaitFor(new System.Threading.Tasks.Task(() => { })); seen = b.DecidedTicks(); }); waiter.Start(); waiter.Join(5000); };\n"
               "        long t; bool o = b.OverAt(out t);\n"
               "        if (waiter != null) { waiter.Join(5000); }\n"
               "        return o + \" \" + b.DecidedTicks() + \" \" + seen;\n"
               "    }\n"
               "    // r18 pass 40 A2: the worker is held INSIDE its wall read (the hook runs in the fake clock) while a waiter whose bound is over gives up; the waiter must\n"
               "    // finish on its own, within the hook, never wait for the held worker\n"
               "    public static string Held(long[] ms, long[] wall, int capMs, long notAfter) {\n"
               "        P39Fake.Set(ms, wall); Bound b = new Bound(capMs, notAfter); bool done = false; bool gaveUp = false;\n"
               "        P39Fake.OnWall = (i) => { if (i == 0) { Thread w = new Thread(() => { gaveUp = !b.WaitFor(new System.Threading.Tasks.Task(() => { })); }); w.Start(); done = w.Join(2000); } };\n"
               "        long t; b.OverAt(out t);\n"
               "        return done + \" \" + gaveUp;\n"
               "    }\n"
               "    // r18 pass 40 A3: an end one call published (LeftMs read it) is over for the next check, though the clock read back afterwards\n"
               "    public static string Published(long[] ms, long[] wall, int capMs, long notAfter) {\n"
               "        P39Fake.Set(ms, wall); Bound b = new Bound(capMs, notAfter);\n"
               "        b.LeftMs(); long t; bool o = b.OverAt(out t);\n"
               "        return o + \" \" + t;\n"
               "    }\n"
               "    // r18 pass 41 A1: the waiter gives up and, between its read of the latest sample and its stamp, the worker PUBLISHES an end (a wall read through\n"
               "    // LeftMs) and pauses before its own stamp; the waiter's answer, read right after it gave up, is never earlier than that end\n"
               "    public static string Snapshot(long[] ms, long[] wall, int capMs, long notAfter) {\n"
               "        P39Fake.Set(ms, wall); Bound b = new Bound(capMs, notAfter);\n"
               "        P39Fake.OnExpire = () => { b.LeftMs(); };\n"
               "        bool gave = !b.WaitFor(new System.Threading.Tasks.Task(() => { }));\n"
               "        return gave + \" \" + b.DecidedTicks();\n"
               "    }\n"
               "}\n")
        p = self.case / "p39-fake-bound.cs"
        p.write_text(src, encoding="utf-8")
        return p

    def test_r17_p39_a2_an_end_one_thread_saw_is_the_stamp_whatever_another_thread_publishes_first(self) -> None:
        """r17 (adversary pass 39 A2 on 7b5ccb49): the worker's OverAt read a wall sample AT the absolute end (18:00:00Z) and paused before stamping it; meanwhile the
        clock was corrected back to 17:58:30Z and the waiter gave up at the cap and stamped THAT sample first (CompareExchange), so the census answered 90 s before the
        end and the chain could retry and start a Bachelor probe in place of exiting 3. Every wall sample the bound reads is now recorded under one lock in the same
        step as the read, and an expiry is stamped with the latest sample any thread of the bound has read, so an end one thread saw is never lost to another.
        TIMING SWEEP (fake clocks and a hook inside the first wall read that runs the waiter on a second thread, no sleep beyond the hook's 300 ms join): the worker's
        stopwatch m in {29998, 29999} ms x its wall sample w0 = N + {-1 tick, 0, +1 tick, +1 s} x the corrected-back sample N - {90 s, 1 s, 1 tick} x the waiter's
        stopwatch {30000, 30001, 31000} ms. Oracle: the bound is over; the stamp is never earlier than w0 (so an end w0 reached reads as the end)."""
        n = 638_000_000_000_000_000
        lines = [f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{self._p39_fake_bound()}'))"]
        rows = []
        for m in (29998, 29999):
            for o0 in (-1, 0, 1, 10_000_000):
                for back in (n - 900_000_000, n - 10_000_000, n - 1):
                    for wm in (30000, 30001, 31000):
                        rows.append((m, n + o0, back, wm))
                        lines.append(f"[P39Host]::Race([long[]]@({m}, {wm}), [long[]]@({n + o0}, {back}), 30000, {n})")
        got = self._pwsh_script("p39-a2-sweep.ps1", "\n".join(lines) + "\n", timeout=600)
        self.assertEqual(len(got), len(rows), got[-3:])
        bad = []
        for (m, w0, back, wm), g in zip(rows, got):
            o, stamp, seen = g.split(" ")
            # (r18: the waiter's own view, read right after it gave up, is never earlier than the end sample the worker observed either)
            if o != "True" or int(stamp) < w0 or int(seen) < w0:
                bad.append((m, w0 - n, back - n, wm, g))
        self.assertEqual(bad[:12], [], f"{len(bad)} of {len(rows)} points disagree with the oracle")

    def test_r18_p40_a1_the_native_pass_counts_its_cap_from_the_callers_origin(self) -> None:
        """r18 (adversary pass 40 A1 on 795ed40d): handing the native call what was LEFT of the cap still let a pause between that hand-over and the native entry admit
        work after the cap (a sample at +29.9 s, a 200 ms pause, a read started at +30.1 s). The native reads and the census now count the cap from an origin the
        caller took at its own entry (ReadWithinFrom / CollectWithinFrom), so no work starts after the cap, however long the caller paused before the call.
        TIMING SWEEP (origin set back e ms, no sleep): e in {0, 1, 1000, 29000, 30000, 30001, 31000, 45000} ms x {ReadWithinFrom, CollectWithinFrom}, cap 30000 ms,
        no absolute end. Oracle: e >= 30000 -> TIMEOUT, and the census starts no step (its answer comes without keys); e <= 29000 -> OK (a one-file read and a
        one-spec census finish within the 1 s left). Control: the origin 0 (now) is the plain call."""
        pre = DV / "VenueLegSpecPreflight.psm1"
        spec = self.case / "p40-spec.json"
        spec.write_text("{}", encoding="utf-8")
        lines = [f"Import-Module '{pre}' -Force -DisableNameChecking", "$T = & (Get-Module VenueLegSpecPreflight) { $script:VenueCensusNative }",
                 "$f = [Diagnostics.Stopwatch]::Frequency"]
        rows = []
        for e in (0, 1, 1000, 29000, 30000, 30001, 31000, 45000):
            o = f"([Diagnostics.Stopwatch]::GetTimestamp() - [long]({e} * $f / 1000))"
            rows.append(("read", e))
            lines.append(f"$b = $null; $er = $null; $rc = $T::ReadWithinFrom('{spec}', 0, 30000, 0, {o}, [ref]$b, [ref]$er); \"read $rc\"")
            rows.append(("census", e))
            lines.append(f"$k = $null; $p = $null; $q = $null; $er = $null; $at = [long]0; "
                         f"$rc = $T::CollectWithinFrom([string[]]@('{spec}'), [string[]]@(), [string[]]@(), [string[]]@(), [string[]]@(), 30000, 0, {o}, [ref]$k, [ref]$p, [ref]$q, [ref]$er, [ref]$at); "
                         "\"census $rc $($null -eq $k)\"")
        lines.append(f"$b = $null; $er = $null; \"control $($T::ReadWithinFrom('{spec}', 0, 30000, 0, 0, [ref]$b, [ref]$er))\"")
        got = self._pwsh_script("p40-a1.ps1", "\n".join(lines) + "\n", timeout=300)
        self.assertEqual(len(got), len(rows) + 1, got[-3:])
        bad = []
        for (w, e), g in zip(rows, got):
            if w == "read":
                want = "read 2" if e >= 30000 else "read 0"
            else:
                want = "census 2 True" if e >= 30000 else "census 0 False"
            if g != want:
                bad.append((w, e, g, want))
        self.assertEqual(bad, [], f"{len(bad)} of {len(rows)} points disagree with the oracle")
        self.assertEqual(got[-1], "control 0")

    def test_r18_p40_a2_a_waiter_never_waits_for_a_worker_held_inside_its_clock_read(self) -> None:
        """r18 (adversary pass 40 A2 on 795ed40d): Wall() read the clock under a lock, so a worker descheduled inside it (at +29.9 s, for 5 s) held the waiter, whose
        bound was over, until +34.9 s. Wall() and Expire() are now lock-free. TIMING SWEEP (fake clocks; the worker is held inside its first wall read while the waiter
        runs; no sleep beyond the 2 s join that detects a blocked waiter): the waiter's stopwatch {30000, 30001, 31000} ms x the absolute end {none, N} x the wall
        samples N + {-90 s, -1 tick, 0}. Oracle: the waiter finishes within the hook and gives up (WaitFor false)."""
        n = 638_000_000_000_000_000
        lines = [f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{self._p39_fake_bound()}'))"]
        rows = []
        for wm in (30000, 30001, 31000):
            for end in (0, n):
                for off in (-900_000_000, -1, 0):
                    rows.append((wm, end, off))
                    lines.append(f"[P39Host]::Held([long[]]@(29900, {wm}), [long[]]@({n + off}), 30000, {end})")
        got = self._pwsh_script("p40-a2.ps1", "\n".join(lines) + "\n", timeout=300)
        self.assertEqual(len(got), len(rows), got[-3:])
        bad = [(r, g) for r, g in zip(rows, got) if g != "True True"]
        self.assertEqual(bad[:12], [], f"{len(bad)} of {len(rows)} points disagree with the oracle")
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        bound = text[text.index("    sealed class Bound {"):text.index("    static string HandleKey(")]
        self.assertNotIn("lock (", bound)

    def test_r18_p40_a3_an_end_one_thread_published_is_over_for_every_later_check(self) -> None:
        """r18 (adversary pass 40 A3 on 795ed40d): the waiter read the exact end (published as the latest sample) and paused before stamping; the clock was corrected
        back and the worker's next check compared ITS raw sample, saw room and opened the file. Wall() now answers the highest sample the bound has published, so the
        bound's wall clock never runs backward. TIMING SWEEP (fake clocks, no sleep): the stopwatch {0, 5000, 29999} ms x the published sample N + {0, +1 tick, +1 s}
        x the later raw sample N - {90 s, 1 s, 1 tick}. Oracle: the check is over and its time is the published sample; control: a published sample 1 tick
        BEFORE the end and a later raw one before it too is not over."""
        n = 638_000_000_000_000_000
        lines = [f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{self._p39_fake_bound()}'))"]
        rows = []
        for m in (0, 5000, 29999):
            for pub in (n, n + 1, n + 10_000_000):
                for back in (n - 900_000_000, n - 10_000_000, n - 1):
                    rows.append((m, pub, back))
                    lines.append(f"[P39Host]::Published([long[]]@({m}), [long[]]@({pub}, {back}), 30000, {n})")
            rows.append((m, n - 1, n - 2))
            lines.append(f"[P39Host]::Published([long[]]@({m}), [long[]]@({n - 1}, {n - 2}), 30000, {n})")
        got = self._pwsh_script("p40-a3.ps1", "\n".join(lines) + "\n", timeout=300)
        self.assertEqual(len(got), len(rows), got[-3:])
        bad = []
        for (m, pub, back), g in zip(rows, got):
            want = f"True {pub}" if pub >= n else "False"
            have = g if pub >= n else g.split(" ")[0]
            if have != want:
                bad.append((m, pub - n, back - n, g, want))
        self.assertEqual(bad[:12], [], f"{len(bad)} of {len(rows)} points disagree with the oracle")

    def test_r18_p41_a1_an_end_published_while_the_waiter_stamps_is_its_answer(self) -> None:
        """r18 (adversary pass 41 A1 on a3b3227f, blocker): Expire read the latest published sample ONCE: the waiter read 17:58:30Z, the worker then published the
        end (18:00:00Z) and paused before its own stamp, and the waiter stamped and returned 17:58:30Z, so the chain could retry and reach a Bachelor probe in
        place of exiting 3. Expire now stamps again until its stamp covers every sample published before it returns.
        TIMING SWEEP (fake clocks; the publish runs inside the waiter's Expire, between its read and its stamp; no sleep): the waiter's stopwatch {30000, 30001,
        31000} ms x its own (corrected-back) samples N - {90 s, 1 s, 1 tick} x the published end N + {0, +1 tick, +1 s}. Oracle: the wait is given up and the
        waiter's answer is the published end."""
        n = 638_000_000_000_000_000
        lines = [f"Add-Type -TypeDefinition ([IO.File]::ReadAllText('{self._p39_fake_bound()}'))"]
        rows = []
        for wm in (30000, 30001, 31000):
            for back in (n - 900_000_000, n - 10_000_000, n - 1):
                for end in (n, n + 1, n + 10_000_000):
                    rows.append((wm, back, end))
                    lines.append(f"[P39Host]::Snapshot([long[]]@({wm}), [long[]]@({back}, {back}, {end}), 30000, {n})")
        got = self._pwsh_script("p41-a1.ps1", "\n".join(lines) + "\n", timeout=300)
        self.assertEqual(len(got), len(rows), got[-3:])
        bad = [(wm, back - n, end - n, g) for (wm, back, end), g in zip(rows, got) if g != f"True {end}"]
        self.assertEqual(bad[:12], [], f"{len(bad)} of {len(rows)} points disagree with the oracle")

    def test_r18_p41_a2_a3_every_clock_of_one_call_counts_from_its_one_origin(self) -> None:
        """r18 (adversary pass 41 A2 and A3 on a3b3227f): CountFrom read a timestamp BESIDE the bound's stopwatch, so a pause between that read and StartNew
        under-counted the time already spent (29909 ms read where 30010 ms had passed); and the census finalizer counted from a second stopwatch started after the
        origin (a 2 s pause there read 29 s for an answer given at +31 s). The start is now derived from the stopwatch itself, and the finalizer's clock is
        ClockFrom(the origin handed to the native pass). Rows: structural (no timestamp beside the stopwatch; the elapsed ticks are read before the timestamp; the
        census wrapper and the reads start no second stopwatch, and its finalizer clock is ClockFrom($callOrigin)); behaviour sweep: ClockFrom(origin set back e
        ms) reads at least e for e in {0, 1, 1000, 29999, 30000, 30001, 45000}."""
        text = (DV / "VenueLegSpecPreflight.psm1").read_text(encoding="utf-8")
        bound = text[text.index("    sealed class Bound {"):text.index("    static string HandleKey(")]
        self.assertNotIn("born", bound)
        self.assertRegex(bound, r"long elapsedTicks = sw\.ElapsedTicks;\s*long started = System\.Diagnostics\.Stopwatch\.GetTimestamp\(\) - elapsedTicks;")
        census = text[text.index("function Get-VenueChainOutputRefusal {"):text.index("function Resolve-VenueFileSystemPath {")]
        read = text[text.index("function Read-VenueLegSpecBytesWithin {"):text.index("function Get-VenueLegSpecSha256 {")]
        batch = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        bread = batch[batch.index("function Read-SpecBytesWithin("):batch.index("\nfunction ", batch.index("function Read-SpecBytesWithin(") + 1)]
        for name, body in (("census", census), ("read", read), ("batch", bread)):
            with self.subTest(body=name):
                self.assertNotIn("Stopwatch]::StartNew()", body)
                self.assertIn("$callOrigin = [System.Diagnostics.Stopwatch]::GetTimestamp()", body)
        self.assertIn("$callClock = $script:VenueCensusNative::ClockFrom([long]$callOrigin)", census)
        self.assertIn("[long]$callOrigin, [ref]$sk", census)
        lines = [f"Import-Module '{DV / 'VenueLegSpecPreflight.psm1'}' -Force -DisableNameChecking", "$T = & (Get-Module VenueLegSpecPreflight) { $script:VenueCensusNative }",
                 "$f = [Diagnostics.Stopwatch]::Frequency"]
        es = (0, 1, 1000, 29999, 30000, 30001, 45000)
        for e in es:
            lines.append(f"$c = $T::ClockFrom([Diagnostics.Stopwatch]::GetTimestamp() - [long]({e} * $f / 1000)); \"$($c.ElapsedMilliseconds -ge {e})\"")
        got = self._pwsh_script("p41-a3.ps1", "\n".join(lines) + "\n", timeout=300)
        self.assertEqual(got, ["True"] * len(es))

    def test_r17_p39_a3_a_callers_import_module_default_never_empties_a_kept_module_object(self) -> None:
        """r17 (adversary pass 39 A3 on 7b5ccb49): a caller's $PSDefaultParameterValues['Import-Module:AsCustomObject'] = $true turned the batch's
        `Import-Module ... -PassThru` into a PSCustomObject, and `& <that>` stopped the script (BadExpression) before its typed preflight. Every import whose module
        object is kept now passes -AsCustomObject:$false (the batch's preflight import; siblings DualVenueRunner.psm1 AttrCudaArtifacts and its VenueChain helper
        import, VenueChain.psm1's DualVenueRunner helper import and its bounded-job runner import). Rows: the batch's import lines in process with that default: the
        type is the module's census type; and every -PassThru Import-Module of those files says -AsCustomObject:$false."""
        batch = DV / "Invoke-VenueLeaseBatch.ps1"
        btext = batch.read_text(encoding="utf-8")
        i = btext.index("Import-Module (Join-Path $here 'VenueLegSpecPreflight.psm1')")
        a = btext.rindex("\n", 0, i) + 1
        b = btext.index("\n", btext.index("$VenueSpecReadType = "))
        part = self.case / "p39-a3-part.ps1"
        part.write_text(btext[a:b] + "\n", encoding="utf-8")
        script = ("$global:PSDefaultParameterValues['Import-Module:AsCustomObject'] = $true\n"
                  f"$here = '{DV}'\n"
                  f"try {{ . '{part}' }} catch {{ 'THREW ' + ($_.Exception.Message -replace '\\s+', ' ') }}\n"
                  "$global:PSDefaultParameterValues.Clear()\n"
                  "$want = & (Microsoft.PowerShell.Core\\Get-Module VenueLegSpecPreflight) { $script:VenueCensusNative }\n"
                  "\"TYPE $($VenueSpecReadType -is [type]) $($null -ne $want -and [object]::ReferenceEquals($VenueSpecReadType, $want))\"\n")
        got = self._pwsh_script("p39-a3.ps1", script)
        self.assertEqual(got[-1:], ["TYPE True True"], got)
        for f in ("Invoke-VenueLeaseBatch.ps1", "DualVenueRunner.psm1", "VenueChain.psm1"):
            src = (DV / f).read_text(encoding="utf-8")
            for line in src.splitlines():
                code = line.split("#", 1)[0] if line.lstrip().startswith("#") else line
                if "-PassThru" in code and ("Import-Module" in code or "ImportModule" in code):
                    with self.subTest(file=f, line=line.strip()[:120]):
                        self.assertIn("-AsCustomObject:$false", code)

    def test_r10_p22_a3_no_offer_is_judged_when_no_offer_can_be_made(self) -> None:
        """r10 (adversary pass 22 A3 on ee3ab711): the decision table judged EVERY plan entry, also after -DeadlineUtc cut the planning reads short (each unjudged entry's
        text is '', and the helper still imported the membership module for it) and under -NoSupplementary, where base judged nothing (its census short-circuited). No offer
        is ever made on either path: the deadline guard ends the plan before the first leg's offer, and -NoSupplementary disables the offer. The table is now computed only for
        a Bachelor chain with supplementary legs enabled whose plan the deadline did not cut short. The oracle counts calls of the sibling module's helper; the last row
        (enabled, deadline ahead, -Repeats 2) proves the counter: one judgement per entry."""
        runner = self.mutated_runner("$here = $PSScriptRoot", "$here = $PSScriptRoot", 1)
        vc = runner.parent / "VenueChain.psm1"
        text = vc.read_text(encoding="utf-8")
        anchor = "    param([Parameter(Mandatory)][string]$SpecPath, [string]$Backend = '', [AllowNull()][string]$SpecText = $null)\n"
        self.assertEqual(text.count(anchor), 1)
        vc.write_text(text.replace(anchor, anchor + "    $global:p20n++\n"), encoding="utf-8")
        past = utc_iso(datetime.now(timezone.utc) - timedelta(hours=1))
        rows = (("deadline-nosupp", ["-NoSupplementary", "-Repeats", "5"], past, ["EXIT=3", "CALLS=0"]),
                ("deadline-supp", ["-Repeats", "5"], past, ["EXIT=3", "CALLS=0"]),
                ("nosupp", ["-NoSupplementary", "-Repeats", "2"], None, ["EXIT=0", "CALLS=0"]),
                ("counter-control", ["-Repeats", "2"], None, ["EXIT=0", "CALLS=2"]))
        for i, (name, extra, deadline, want) in enumerate(rows):
            with self.subTest(row=name):
                for f in (self.leg_log, self.quiet_log):
                    f.unlink(missing_ok=True)
                args = self.chain_args(self.case / f"lane-P22A3-{i}", [self.specs[0]], "-Backend", "cpu", *extra, runner=runner)
                if deadline:
                    args[args.index("-DeadlineUtc") + 1] = deadline
                quoted = " ".join(a if re.fullmatch(r"-[A-Za-z][A-Za-z0-9]*", a) else "'" + a.replace("'", "''") + "'" for a in args[args.index("-File") + 2:])
                script = "$global:p20n = 0\n" + f"& '{runner}' {quoted}\n'EXIT=' + $LASTEXITCODE\n'CALLS=' + $global:p20n\n"
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", timeout=300, env=self.env(), stdin=subprocess.DEVNULL)
                self.assertEqual([l for l in r.stdout.splitlines() if l.startswith(("EXIT=", "CALLS="))], want, r.stdout[-3000:] + r.stderr[-3000:])

    def test_r3_adv_a3_backend_canonicalisation_takes_no_pipeline_cmdlet(self) -> None:
        """r3 A3 sibling sweep: both canonicalisation sites (the chain's -Backend, the lease batch's Test-LegUnpacedCpu) are plain foreach loops, so no caller default reaches them.
        The chain also empties the table at entry, before any cmdlet runs; the lease batch keeps the caller's table (tests drive its seams through it, test_venue_lease_batch.py)."""
        chain = RUNNER.read_text(encoding="utf-8")
        self.assertLess(chain.index("\n$PSDefaultParameterValues = @{}\n"), chain.index("\nImport-Module "))
        block = chain[chain.index("if ($Backend) {"):chain.index("Stop-Usage \"BAD_BACKEND")]
        batch = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        fn = batch[batch.index("function Test-LegUnpacedCpu($Leg) {"):batch.index("Test-VenueUnpacedCpuLeg -Backend $be")]
        for name, text in (("Invoke-VenueChain.ps1", block), ("Invoke-VenueLeaseBatch.ps1", fn)):
            with self.subTest(file=name):
                code = "\n".join(l for l in text.splitlines() if not l.lstrip().startswith("#"))
                self.assertIn("foreach ($cb in @('cuda', 'cpu'))", code)
                self.assertNotIn("Select-Object", code)
                self.assertNotIn("Where-Object", code)

    def test_r1c_adv_a2_every_supplementary_criterion_is_one_test_dvcriteria_can_grade(self) -> None:
        """VENUE-CHAIN-SUPP-BACKEND-CASE-1 r1 continuation (adversary A2 on 671d374b): a criterion object with no value (read as 0, so `gt` passed) or an object value
        (thrown in Test-DvCriteria's [double] after the claim and probe) passed the list check. A criterion is {metric: non-blank string, op: eq|ne|gt|ge|lt|le, value present},
        value a number for an ordered op and a string, boolean or number for eq|ne."""
        def spec(*crits: dict) -> dict:
            return {**SUPP_SPEC_BASE, "legId": "a2c", "backends": ["cpu"], "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": list(crits)}}}
        ok = {"metric": "lookAssistForced", "op": "eq", "value": True}
        bad = [
            {"metric": "lookAssistForced", "op": "gt"},                 # the adversary's input: no value
            {"metric": "lookAssistForced", "op": "gt", "value": {}},   # its second case: an object value
            {"metric": "m", "op": "eq", "value": {}}, {"metric": "m", "op": "eq", "value": []}, {"metric": "m", "op": "eq", "value": [1]},
            {"metric": "m", "op": "gt", "value": None}, {"metric": "m", "op": "gt", "value": "5"}, {"metric": "m", "op": "le", "value": True},
            {"metric": "m", "value": 1}, {"metric": "m", "op": "between", "value": 1},
            {"metric": "m", "op": 1, "value": 1}, {"op": "eq", "value": 1},
            {"metric": "", "op": "eq", "value": 1}, {"metric": " ", "op": "eq", "value": 1}, {"metric": 7, "op": "eq", "value": 1},
        ]
        good = [ok, {"metric": "m", "op": "gt", "value": 0}, {"metric": "m", "op": "ge", "value": 1.5}, {"metric": "m", "op": "lt", "value": -3},
                {"metric": "m", "op": "le", "value": 0.25}, {"metric": "m", "op": "eq", "value": "x"}, {"metric": "m", "op": "ne", "value": 3},
                {"metric": "m", "op": "ne", "value": False}, {"metric": "m", "op": "eq", "value": ""},
                # pass 4 (adversary A1 on 0aa9073e): ConvertFrom-Json reads a date-shaped string as [DateTime]; it is still a string value for eq|ne
                {"metric": "backend", "op": "ne", "value": "2026-11-01T01:30:00-05:00"}, {"metric": "m", "op": "eq", "value": "2026-11-01"},
                # r3 (adversary pass 6 A2 on 3b9c3a5c): a present JSON null is a scalar eq|ne grade
                {"metric": "lookAssistForced", "op": "ne", "value": None}, {"metric": "m", "op": "eq", "value": None},
                # r13 (class sweep of adversary pass 27 A1 on acaa53cd): Test-DvCriteria's switch grades GT and g<U+00AD>t as gt, so they are criteria (they were refused)
                {"metric": "m", "op": "GT", "value": 1}, {"metric": "m", "op": "g­t", "value": 1}]
        rows = [(spec(c), "'cpu'") for c in bad] + [(spec(ok, c), "'cpu'") for c in bad] + [(spec(c), "'cpu'") for c in good] + [(spec(*good), "''")]
        want = ["NO_SUPPLEMENTARY_CRITERIA"] * (2 * len(bad)) + ["NONE"] * (len(good) + 1)
        self.assertEqual(self._skip_many(rows), want)

    def test_r1c_adv_a2_a_chain_takes_no_claim_for_a_criterion_without_a_value(self) -> None:
        """The chain-level form of A2, on the adversary's input: supplementary.cpu = [{metric: lookAssistForced, op: gt}] is one NO_SUPPLEMENTARY_CRITERIA skip, no claim or probe."""
        p = self.case / "a2c.json"
        p.write_text(json.dumps({**SUPP_SPEC_BASE, "legId": "a2c", "backends": ["cpu"], "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": [{"metric": "lookAssistForced", "op": "gt"}]}}}), encoding="utf-8")
        rd = self.case / "lane-A2C"
        r = self.run_chain(rd, [p], "-Backend", "cpu", "-SupplementaryHeldSec", "0")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual([v for _, v, _ in self.starts()], ["bachelor"])
        skip = [l for l in self.chain_log(rd) if " SUPPLEMENTARY_SKIPPED " in l]
        self.assertEqual(len(skip), 1, skip)
        self.assertIn("reason=NO_SUPPLEMENTARY_CRITERIA", skip[0])
        self.assertEqual([c for c in self.quiet_calls() if "venue=ultra-magnus" in c], [])
        self.assertFalse((self.claims / "ultra-magnus.claim.json").exists())

    def test_r1c_every_committed_supplementary_block_is_still_offered(self) -> None:
        """Control for the A2 shape check: every committed leg spec's supplementary block, for each backend the spec lists, is still a block the chain offers."""
        lines = [f"Import-Module '{MODULE}' -Force -DisableNameChecking", "$bad = [System.Collections.Generic.List[string]]::new(); $n = 0"]
        lines.append(f"foreach ($f in Get-ChildItem -LiteralPath '{DV}' -Recurse -Filter *.json) {{ $j = try {{ [IO.File]::ReadAllText($f.FullName) | ConvertFrom-Json -ErrorAction Stop }} catch {{ $null }}; "
                     "if ($null -eq $j -or $null -eq $j.criteria -or $null -eq $j.criteria.supplementary -or $null -eq $j.backends) { continue }; "
                     "foreach ($b in @($j.backends)) { if ($null -eq $j.criteria.supplementary.PSObject.Properties[[string]$b]) { continue }; $n++; "
                     "$r = Get-VenueSupplementarySpecSkip -SpecPath $f.FullName -Backend ([string]$b); if ($null -ne $r) { $bad.Add(\"$($f.Name) $b $r\") } } }")
        lines.append("\"n=$n\"; $bad")
        out = pwsh_text("; ".join(lines)).splitlines()
        self.assertGreater(int(out[0].split("=")[1]), 50, out[:3])
        self.assertEqual(out[1:], [])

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
                      "REMOTE JOB IDENTITY (VENUE-UM-SUPP-REMOTE-IDENTITY-AND-CACHE-BOUND-1)", "UM_REMOTE_JOB_UNRESOLVED", "SUPPLEMENTARY_REMOTE_JOB_RECONCILED", "DVE_JOB_ID=<id>",
                      "BUILD_NOT_STAGED, NOT_CENSUSED, SUPPLEMENTARY_ERROR"):   # r13 (pass 28 A7 on 800dc433): every typed skip reason the runner emits is in its table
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
