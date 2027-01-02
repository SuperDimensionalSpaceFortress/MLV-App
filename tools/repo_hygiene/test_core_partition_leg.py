"""Tests for BACHELOR-CORE-PARTITION-AB-1: the opt-in core-partition leg (bench affinity, an MLV-owned E-core load, a telemetry helper).

WHAT IS PINNED
  * the five new generator arguments reach the job ONLY through the generator's one seam ($corePartitionEmit): a copy of the generator with
    that seam turned off, given every argument, emits byte-for-byte the job without them (the partition legs' own cpu shape -- forced cinematic
    Look Assist, unpaced, windowed, scale 1 -- and its cuda twin), and with no arguments byte-for-byte the default job; and a job without the
    arguments carries no core-partition token. (r6 of BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1: this replaced a byte comparison with a frozen
    base commit's generator, which every later legitimate edit to the generator or a module it embeds turned red.);
  * every generation-time refusal is a typed CORE_PARTITION_* throw;
  * the bracketed regions exist ONLY with -CorePartitionTelemetry, wrap ONLY the measured smoke launch, and once they (and the three wrapper
    lines they need) are taken out the job is exactly the job without telemetry;
  * the job and the encoded helper both parse, and the helper carries its spliced functions;
  * Invoke-VenueLeg maps the five generatorArgs (offline test mode, stub generator), and maps nothing when they are absent;
  * the leg-spec schema accepts the three partition legs and refuses a bad mask or thread count;
  * the pure helpers (mask parse, topology class check, MHz math, feed window, counter summary, worker count, summary scalars) are lifted
    from the generator by AST and fed fixtures.
VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1 adds the playback worker-thread cap (generatorArgs.playbackMaxThreads -> -Threads <n>) and its fail-closed gate.
No test launches MLVApp (owner rule 2026-10-11): the generator only writes job text, and the runner runs against stubs.
"""

from __future__ import annotations

import base64
import json
import os
import random
import re
import shutil
import subprocess
import tempfile
import unittest
from fractions import Fraction
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import test_dual_venue_evidence as dve
from tools.repo_hygiene.synthetic_mlv import FRAMES_30S_AT_23976, write_synthetic_mlv
from tools.repo_hygiene.test_dual_venue_evidence import (
    DV,
    FIXTURE_IDS,
    GENERATOR,
    MLV_EXT,
    OWNER_CLIP,
    ROOT,
    STUB_GENERATOR,
    RunnerHarness,
    git,
    lf,
    requires_windows_pwsh,
    run_pwsh_many,
)

# CORE-PARTITION-R10-B1-ENDPOINT-GAP-1 r3 (sol r2): a fixture knob is set by the test that wants it and by nothing else. An inherited one reached runs
# that never asked: the B1 exit sweep re-runs the prelude at 292 points, so an inherited 2500 ms host pause was 730 s of real sleeps there. Each is set
# empty (every reader tests the value) in every pwsh this file starts through run_pwsh; env_extra overrides.
FIXTURE_KNOBS = ("CP_SETUP_DELAY_MS", "CP_ENUM_DELAY_MS", "CP_LOAD_STARVE_MS", "CP_LOAD_JOIN_HOLD_MS", "CP_TEARDOWN_DELAY_MS", "CP_HOST_PAUSE",
                 "CP_WALL_STALL_MS", "CP_FIXTURE_NOW_UTC")


def run_pwsh(args: list[str], env_extra: dict | None = None, timeout: int = 600) -> subprocess.CompletedProcess:
    return dve.run_pwsh(args, {**dict.fromkeys(FIXTURE_KNOBS, ""), **(env_extra or {})}, timeout)

# The generator's one core-partition seam, and the line a copy of the generator gets instead to turn every core-partition emission off.
SEAM_ON = re.compile(r"(?m)^\$corePartitionEmit = \[bool\]\$CorePartitionTelemetry(?=\r?$)")
SEAM_OFF = "$corePartitionEmit = $false"
# Text no job without the core-partition arguments may carry (compared case-insensitively): the marks, the variables, the schema and exit names.
CORE_PARTITION_TOKENS = ("corepartition", "core-partition", "core_partition", "partitionload", "benchaffinity")
OPEN = "# BACHELOR-CORE-PARTITION-AB-1 >>>"
CLOSE = "# BACHELOR-CORE-PARTITION-AB-1 <<<"
LEGS = {
    "a": "legs/m16-1243-partition-a-unpaced-windowed-s1.json",
    "b1": "legs/m16-1243-partition-b1-pcore-unpaced-windowed-s1.json",
    "b2": "legs/m16-1243-partition-b2-pcore-eload-unpaced-windowed-s1.json",
}
# The partition legs' generator shape (what Invoke-VenueLeg passes for the cpu backend of the three specs, minus the new arguments).
SHAPE = ["-Backend", "cpu", "-ScaleFactor", "1", "-ExpectedScaleRequest", "1", "-DisplayMode", "windowed", "-TelemetryArm", "LIGHT",
         "-CpuQuiescenceThresholdPercent", "95", "-ForceLookAssist", "-LookPaceLeg", "-LookFlavor", "cinematic", "-SwapInterval", "0",
         "-Unpaced", "-PresentTrace"]
HELPER = ["-CorePartitionTelemetry", "-CorePartitionHelperMask", "0xFF000"]
ARM_A = [*SHAPE, *HELPER]
ARM_B1 = [*SHAPE, *HELPER, "-BenchAffinityMask", "0x00FFF"]
ARM_B2 = [*ARM_B1, "-PartitionLoadMask", "0xFF000", "-PartitionLoadThreads", "8"]
CUDA_SHAPE = ["-Backend", "cuda", "-ScaleFactor", "1", "-ExpectedScaleRequest", "1", "-DisplayMode", "windowed", "-ForceLookAssist", "-LookPaceLeg",
              "-LookFlavor", "cinematic", "-Unpaced"]
CUDA_B2 = [*CUDA_SHAPE, *HELPER, "-BenchAffinityMask", "0x00FFF", "-PartitionLoadMask", "0xFF000", "-PartitionLoadThreads", "8"]
REFUSALS = {
    "CORE_PARTITION_MASK_FORMAT": [*HELPER, "-BenchAffinityMask", "FFF"],
    "CORE_PARTITION_MASK_FORMAT ": [*HELPER, "-BenchAffinityMask", "0x1FFFFF"],
    "CORE_PARTITION_MASK_ZERO": [*HELPER, "-BenchAffinityMask", "0x0"],
    "CORE_PARTITION_LOAD_NEEDS_BENCH": [*HELPER, "-PartitionLoadMask", "0xFF000", "-PartitionLoadThreads", "8"],
    "CORE_PARTITION_MASK_OVERLAP": ["-CorePartitionTelemetry", "-CorePartitionHelperMask", "0xF0000", "-BenchAffinityMask", "0x00FFF", "-PartitionLoadMask", "0x01F00", "-PartitionLoadThreads", "2"],
    "CORE_PARTITION_LOAD_THREADS": [*HELPER, "-BenchAffinityMask", "0x00FFF", "-PartitionLoadMask", "0xFF000"],
    "CORE_PARTITION_LOAD_THREADS ": [*HELPER, "-BenchAffinityMask", "0x00FFF", "-PartitionLoadMask", "0xFF000", "-PartitionLoadThreads", "17"],
    "CORE_PARTITION_LOAD_THREADS  ": [*HELPER, "-BenchAffinityMask", "0x00FFF", "-PartitionLoadThreads", "4"],
    "CORE_PARTITION_NEEDS_TELEMETRY": ["-BenchAffinityMask", "0x00FFF"],
    "CORE_PARTITION_NEEDS_TELEMETRY ": ["-CorePartitionHelperMask", "0xFF000"],
    "CORE_PARTITION_NEEDS_HELPER_MASK": ["-CorePartitionTelemetry"],
    "CORE_PARTITION_HELPER_OVERLAP": ["-CorePartitionTelemetry", "-CorePartitionHelperMask", "0x01F00", "-BenchAffinityMask", "0x00FFF"],
}
# sol r2 (A6): a mask ending in LF slipped past the `$`-anchored format check (.NET `$` matches before a final LF) and reached the untyped converter
# throw; each of the three mask fields must get the typed CORE_PARTITION_MASK_FORMAT refusal for a trailing LF, a trailing CRLF and a doubled LF.
EOL_SUFFIXES = {"lf": "\n", "crlf": "\r\n", "lflf": "\n\n"}
EOL_FIELDS = {
    "BenchAffinityMask": lambda v: [*HELPER, "-BenchAffinityMask", "0x00FFF" + v],
    "PartitionLoadMask": lambda v: [*HELPER, "-BenchAffinityMask", "0x00FFF", "-PartitionLoadMask", "0xFF000" + v, "-PartitionLoadThreads", "8"],
    "CorePartitionHelperMask": lambda v: ["-CorePartitionTelemetry", "-CorePartitionHelperMask", "0xFF000" + v],
}
SCALAR_NAMES = ["corePartitionTelemetry", "corePartitionTopologyOk", "appAffinityObserved", "benchAffinityRequested", "benchAffinityApplied", "partitionLoadMask",
                "partitionLoadThreads", "partitionLoadApplied", "partitionLoadGBps", "pkgWattsMean", "pkgWattsMax", "pkgTempCMean", "pkgTempCMax", "pkgThrottledRows",
                "pkgTempCAtStart", "pcoreMHzMean", "ecoreMHzMean", "pcoreParkedSampleFraction", "playbackWorkerThreads", "corePartitionNullReasons"]
REGION = re.compile(r"(?ms)^[ \t]*" + re.escape(OPEN) + r"\n.*?^[ \t]*" + re.escape(CLOSE) + r"\n")


def strip_regions(text: str) -> str:
    """The job with every bracketed region and the three wrapper lines (the outer try, its finally and its closing brace) taken out."""
    out = REGION.sub("", lf(text))
    out = out.replace("Write-JobTrace 'step smoke-launch start (app launch + load + playback)'\ntry {\ntry {\n",
                      "Write-JobTrace 'step smoke-launch start (app launch + load + playback)'\ntry {\n", 1)
    return out.replace("    $smokeLaunchException = $_\n}\n} finally {\n}\nWrite-JobTrace \"step smoke-launch done rc=$smokeRc\"",
                       "    $smokeLaunchException = $_\n}\nWrite-JobTrace \"step smoke-launch done rc=$smokeRc\"", 1)


# r2 (Dot B1): the job's pre-launch region run for real, with a fake HWiNFO feed and a stand-in helper that is only ready after a delay. The helper
# first writes low-power "startup" rows to the feed, then signals ready (recording the feed length at that instant); the driver then appends the
# "smoke" rows and reads the window the way the job's finally block does. Arm A: no bench mask, so no affinity is set on the test process.
FAKE_HELPER = r"""
$f = $env:HEAVY_SLOT_FEED
Start-Sleep -Milliseconds 400
[IO.File]::AppendAllText($f, "26.10.2026,01:00:00,x,30.0,10.0,No,No`n26.10.2026,01:00:01,x,30.0,10.0,No,No`n")
Start-Sleep -Milliseconds 1200
[IO.File]::WriteAllText($env:MLV_CP_READY + '.len', [string](New-Object IO.FileInfo $f).Length)
# r8 A4: the marker the real helper writes, the HMAC of "ready:<its pid>" under the job's key
$u8 = [Text.Encoding]::UTF8
[IO.File]::WriteAllText($env:MLV_CP_READY, [Convert]::ToHexString([Security.Cryptography.HMACSHA256]::new($u8.GetBytes([string]$env:MLV_CP_NONCE)).ComputeHash($u8.GetBytes("ready:$PID"))))
Start-Sleep -Seconds 60
"""
READINESS_DRIVER = r"""
$ErrorActionPreference = 'Stop'
$job = [IO.File]::ReadAllText($env:CP_JOB)
$s = $job.IndexOf($env:CP_OPEN)
$e = $job.IndexOf($env:CP_CLOSE, $s)
$region = $job.Substring($s, $e - $s)
$fake = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($env:CP_FAKE_HELPER))
$region = [regex]::Replace($region, "(?m)^\`$CorePartitionHelperEncoded = '[^']*'", { "`$CorePartitionHelperEncoded = '$fake'" })
$region = [regex]::Replace($region, '(?m)^\$CorePartitionHelperAffinity = \[int64\]\d+', '$CorePartitionHelperAffinity = [int64]1')
function Write-JobTrace([string]$Message) { }
function Publish-AttrCudaText { param([string]$Path, [string]$Value) [IO.File]::WriteAllText($Path, $Value) }
$Work = $env:CP_WORK
$exePath = 'C:\no\such\MLVApp.exe'
$SmokeProcessTimeoutMs = 60000
. ([scriptblock]::Create($region))
try {
    $ready = $null
    for ($i = 0; $i -lt 40 -and -not $ready; $i++) { $ready = (Get-Content -LiteralPath ($corePartitionReadyFile + '.len') -Raw -ErrorAction SilentlyContinue); if (-not $ready) { Start-Sleep -Milliseconds 100 } }
    [IO.File]::AppendAllText($corePartitionFeedPath, "26.10.2026,01:00:02,x,70.0,45.0,No,No`n26.10.2026,01:00:03,x,80.0,55.0,No,No`n26.10.2026,01:00:04,x,75.0,50.0,No,No`n")
    $end = Read-CorePartitionFeedSince $corePartitionFeedPath ([int64]$corePartitionFeedStart.length)
    $fb = @{}; if ((Get-Command Get-CorePartitionFeedSummary).Parameters.ContainsKey('Base')) { $fb.Base = $corePartitionFeedPreHelper }
    # r10 B2: the window ends as this end read starts (the job reads the feed right after the smoke run ends)
    if ((Get-Command Get-CorePartitionFeedSummary).Parameters.ContainsKey('WindowEndMs')) { $fb.WindowEndMs = $end.monoMs }
    # r11 B1: and the app's last observed-alive poll at it too (the window end lags no exit)
    if ((Get-Command Get-CorePartitionFeedSummary).Parameters.ContainsKey('AppAliveMs')) { $fb.AppAliveMs = $end.monoMs }
    $sum = Get-CorePartitionFeedSummary $corePartitionFeedStart $end 120 @fb
    [ordered]@{
        helperReady = $corePartitionHelperLaunch.ready; readyLength = [int64]([string]$ready).Trim(); startLength = $corePartitionFeedStart.length
        rows = $sum.rows; wattsMean = $sum.pkgWattsMean; tempAtStart = $sum.pkgTempCAtStart
        launchFileCarriesTheMeasuredLaunch = ([IO.File]::ReadAllText($corePartitionLaunchFile) -eq [string]$corePartitionMeasuredLaunchUtc.Ticks)
        launchUtcAfterReady = ($null -ne $corePartitionMeasuredLaunchUtc -and $corePartitionMeasuredLaunchUtc -gt $corePartitionPreHelperUtc.AddMilliseconds(1000))
    } | ConvertTo-Json -Compress
} finally {
    if ($null -ne $corePartitionHelper -and -not $corePartitionHelper.HasExited) { $corePartitionHelper.Kill() }
}
"""

# r8 A3 / A4 (adversary r7 6fac125a A3, A4): the job's pre-launch region, cleanup block and scalar line run for real (job "a", no bench mask), with a
# stand-in helper whose ready marker is per CP_MARKER: a directory, a file carrying another key's HMAC, the pre-r8 'ready' text, an empty file, or the
# right HMAC (control). 'start-throws' points ProgramFiles at a missing folder, so the helper's Process.Start throws. A fresh complete feed row is
# appended inside the window each time; a helper that was not ready (or never started) must publish no package-feed value in either output.
MARKER_HELPER = r"""
$m = $env:CP_MARKER; $r = $env:MLV_CP_READY; $u8 = [Text.Encoding]::UTF8
function Get-Mac([string]$Key) { [Convert]::ToHexString([Security.Cryptography.HMACSHA256]::new($u8.GetBytes($Key)).ComputeHash($u8.GetBytes("ready:$PID"))) }
if ($m -eq 'directory') { [void](New-Item -ItemType Directory -Path $r) }
elseif ($m -eq 'foreign-key') { [IO.File]::WriteAllText($r, (Get-Mac 'a-key-the-job-never-handed-out')) }
elseif ($m -eq 'pre-r8-text') { [IO.File]::WriteAllText($r, 'ready') }
elseif ($m -eq 'empty') { [IO.File]::WriteAllText($r, '') }
elseif ($m -like 'good*') { [IO.File]::WriteAllText($r, (Get-Mac ([string]$env:MLV_CP_NONCE))) }
Start-Sleep -Seconds 2
"""
# fixture-clock-DST (sol r1 B1 on b8d9522a, PR 783): a feed row's HWiNFO stamp is local time with no offset, so a fixture that wrote it in the HOST's
# zone from the run's real launch instant (ToLocalTime) wrote an ambiguous stamp whenever the test ran in a repeated hour (Central: 1:00-2:00 on the
# first Sunday of November) and the real selector, correctly, refused the row. The fixture instead stamps in a fixed-offset zone with no DST rules (UTC-5,
# so the selector's local-to-UTC conversion is still exercised) and pins the selector's -Zone to it for the whole child, whatever the host zone or date.
# The pin is a same-signature wrapper that defaults -Zone and calls the job's real selector (PSDefaultParameterValues is ignored by a simple function);
# an explicit -Zone still wins, and the real definition is captured once, so running the snippet again (a driver loops over modes) never wraps the wrapper.
# The selector's own ambiguous/invalid-stamp refusals keep their explicit-zone tests (selA1d*).
FIXTURE_ZONE_PS = r"""
$cpFixtureZone = [TimeZoneInfo]::CreateCustomTimeZone('cp-fixture-m0500', [TimeSpan]::FromHours(-5), 'cp fixture UTC-5', 'cp fixture UTC-5')
if ($null -eq $global:cpRealFeedSelector) { $global:cpRealFeedSelector = ${function:Select-CorePartitionFeedRowsFromStart} }
function Select-CorePartitionFeedRowsFromStart([string[]]$Lines, $Anchor, $ReadDoneMs, [double]$StampResolutionMs = 1000, $Zone = $null) { & $global:cpRealFeedSelector $Lines $Anchor $ReadDoneMs $StampResolutionMs $(if ($Zone -is [TimeZoneInfo]) { $Zone } else { $cpFixtureZone }) }
function Format-CpFixtureStamp([DateTime]$UtcInstant) { [TimeZoneInfo]::ConvertTimeFromUtc($UtcInstant, $cpFixtureZone).ToString('d.M.yyyy,H:mm:ss.fff', [Globalization.CultureInfo]::InvariantCulture) }
"""

MARKER_DRIVER = r"""
$ErrorActionPreference = 'Stop'
$job = [IO.File]::ReadAllText($env:CP_JOB) -replace "`r`n", "`n"
$regions = @(); $at = 0
while (($s = $job.IndexOf($env:CP_OPEN, $at)) -ge 0) { $e = $job.IndexOf($env:CP_CLOSE, $s); $regions += $job.Substring($s, $e - $s); $at = $e + 1 }
$fake = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($env:CP_FAKE_HELPER))
$pre = [regex]::Replace($regions[0], "(?m)^\`$CorePartitionHelperEncoded = '[^']*'", { "`$CorePartitionHelperEncoded = '$fake'" })
$pre = [regex]::Replace($pre, '(?m)^\$CorePartitionHelperAffinity = \[int64\]\d+', '$CorePartitionHelperAffinity = [int64]1')
function Write-JobTrace([string]$Message) { }
function Publish-AttrCudaText { param([string]$Path, [string]$Value) [IO.File]::WriteAllText($Path, $Value) }
function New-AttrCudaDirectory { param([string]$Path) }
# r13c (Dot 6456731376): each publication is captured BY VALUE (serialized as the real Save-Json does, at call time), so a later change to the
# record object cannot make an earlier publication look republished; from call $global:cpSaveThrowOn (1-based) on, every call throws instead of
# publishing. adversary r13c (a8c04609) A3: each publication is written to its path too, so the file left on disk is observable
function Save-Json { param($Object, $Path)
    # r13d (Dot 6458932346): a write to any other name (the typed core-partition-unpublished.json status) is not a publication of the record: it is
    # written to its path and never counted; the throw models a reader holding core-partition.json, so only that name refuses
    if ((Split-Path -Leaf $Path) -ne 'core-partition.json') { [IO.File]::WriteAllText($Path, ($Object | ConvertTo-Json -Depth 30)); return }
    $global:cpSaveCalls++; if ($global:cpSaveThrowOn -gt 0 -and $global:cpSaveCalls -ge $global:cpSaveThrowOn) { throw 'save-json-refused-by-test' }
    $j = $Object | ConvertTo-Json -Depth 30; [IO.File]::WriteAllText($Path, $j); $global:cpSaved = $j | ConvertFrom-Json -AsHashtable; $global:cpSaves.Add($global:cpSaved) }
function Resolve-AttrCudaSmokeRunLog { param($ResultJsonPath, $ContainingRoot) $p = Join-Path $ContainingRoot 'run.log'; if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { throw 'run log unresolvable' }; [pscustomobject]@{ path = $p; sha256 = (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLowerInvariant() } }
$exePath = 'C:\no\such\MLVApp.exe'
$SmokeProcessTimeoutMs = 60000
$out = [ordered]@{}
foreach ($mode in ($env:CP_MODES -split ',')) {
  try {
    $Work = Join-Path $env:CP_WORK $mode; [void](New-Item -ItemType Directory -Path $Work); $Pub = $Work
    $env:HEAVY_SLOT_FEED = Join-Path $Work 'feed.csv'
    [IO.File]::WriteAllText($env:HEAVY_SLOT_FEED, "26.10.2026,00:59:59,x,20.0,5.0,No,No`n")
    $env:CP_MARKER = $mode
    $pf = $env:ProgramFiles
    if ($mode -eq 'start-throws') { $env:ProgramFiles = Join-Path $Work 'no-such-program-files' }
    try { . ([scriptblock]::Create($pre)) } finally { $env:ProgramFiles = $pf }
    # r13c (rule (a)): the window row carries its HWiNFO stamp (local time), 400 ms after the measured launch, after the playback start (100 ms)
    __FIXTURE_ZONE_PS__
    [IO.File]::AppendAllText($env:HEAVY_SLOT_FEED, (Format-CpFixtureStamp $corePartitionMeasuredLaunchUtc.AddMilliseconds(400)) + ",x,70.0,45.0,No,No`n")
    $resultPath = Join-Path $Work 'result.json'
    if ($mode -like 'good*') {
        # r11 B1: the stand-in helper writes no record, so the driver writes the genuine helper's (signed under the job's key, the runner's pid,
        # the app's last alive poll 110 ms ago and its observed exit on the job's monotonic base); without it the window end is unverified
        $now = [DateTime]::UtcNow
        [IO.File]::WriteAllText($resultPath, ([ordered]@{ process = [ordered]@{ id = 5000; startedAtUtc = $now.AddSeconds(-5).ToString('o'); endedAtUtc = $now.ToString('o') } } | ConvertTo-Json -Depth 3))
        $mb = ((Get-CorePartitionMonoMs) - 150).ToString([Globalization.CultureInfo]::InvariantCulture)
        $inst = '{"pid":5000,"startUtcTicks":' + $now.AddSeconds(-5).Ticks + ',"firstSeenUtcTicks":' + $now.AddSeconds(-4.9).Ticks + ',"firstMs":10,"aliveMs":40,"goneUtcTicks":' + $now.Ticks + ',"goneMs":50}'
        $rb = [Text.Encoding]::UTF8.GetBytes('{"schema":"mlv-app/core-partition-helper/v1","pid":' + $corePartitionHelperLaunch.pid + ',"monoBaseMs":' + $mb + ',"app":' + $inst + ',"instances":[' + $inst + '],"others":[],"clockSkewMaxMs":0}')
        [IO.File]::WriteAllBytes($corePartitionHelperOut, $rb)
        [IO.File]::WriteAllText("$corePartitionHelperOut.mac", [Convert]::ToHexString([Security.Cryptography.HMACSHA256]::new([Text.Encoding]::UTF8.GetBytes($corePartitionHelperNonce)).ComputeHash($rb)))
        # r13 (CP-FEED-START-ANCHOR): the run log the result names; the measured session's playback starts 100 ms after the measured launch
        # r13b (A1): and its summary, whose stamp less the start's equals its monotonic elapsed_ms
        [IO.File]::WriteAllText((Join-Path $Work 'run.log'), '[' + $corePartitionMeasuredLaunchUtc.AddMilliseconds(100).ToString('yyyy-MM-ddTHH:mm:ss.fffZ') + "] [info] [0x1] playback_smoke.start session=1 worker_threads=16`n[" + $corePartitionMeasuredLaunchUtc.AddMilliseconds(110).ToString('yyyy-MM-ddTHH:mm:ss.fffZ') + "] [info] [0x1] playback_smoke.measured_session id=1`n[" + $corePartitionMeasuredLaunchUtc.AddMilliseconds(150).ToString('yyyy-MM-ddTHH:mm:ss.fffZ') + "] [info] [0x1] playback_smoke.summary session=1 reason=play-stop elapsed_ms=50.000 presented_frames=1`n")
    }
    $global:cpSaved = $null; $global:cpSaves = [Collections.Generic.List[object]]::new(); $global:cpSaveCalls = 0
    # r14 (sol r13d B1): the one publication comes after the snapshot comparison, so 'publish-throws' refuses it from its first try
    $global:cpSaveThrowOn = $(if ($mode -eq 'good-rebound-publish-throws') { 1 } else { 0 })
    . ([scriptblock]::Create($regions[1]))
    # r13b (A2 binding): the metrics read the same run log the start verdict read
    $rawLog = $(if (Test-Path -LiteralPath (Join-Path $Work 'run.log')) { [IO.File]::ReadAllText((Join-Path $Work 'run.log')) } else { "playback_smoke.start session=1 worker_threads=16`n" })
    # r13b (adversary r13b e02b23e3 A1): good-rebound's metrics read a different snapshot than the start verdict did
    if ($mode -like 'good-rebound*') { $rawLog = $rawLog.Replace('worker_threads=16', 'worker_threads=8') }
    . ([scriptblock]::Create($regions[2]))
    $ps = $global:cpSaved.feed.summary; $sc = $corePartitionScalars
    $saves = @(foreach ($sv in $global:cpSaves) { $ss = $sv.feed.summary
        , @($ss.rows, $ss.pkgWattsMean, $ss.pkgTempCMean, [string]$sv.feed.startWhy, @(foreach ($fw in @('rows', 'pkgWattsMean', 'pkgWattsMax', 'pkgTempCMean', 'pkgTempCMax', 'pkgThrottledRows')) { [string]$ss.reasons[$fw] })) })
    $cpOnDisk = Join-Path $Work 'core-partition.json'
    $cpStatusOnDisk = Join-Path $Work 'core-partition-unpublished.json'
    $cpStatus = $(if (Test-Path -LiteralPath $cpStatusOnDisk -PathType Leaf) { [IO.File]::ReadAllText($cpStatusOnDisk) | ConvertFrom-Json -AsHashtable })
    $out[$mode] = [ordered]@{
        status = $(if ($null -ne $cpStatus) { [ordered]@{ schema = $cpStatus.schema; why = $cpStatus.why; stage = $cpStatus.stage; staleRecordOnDisk = $cpStatus.staleRecordOnDisk; startWhy = $cpStatus.startWhy; errors = @($cpStatus.errors) } })
        saveCalls = $global:cpSaveCalls; saves = $saves; publishWhy = [string]$corePartitionPublishWhy
        onDisk = @((Test-Path -LiteralPath $cpOnDisk -PathType Leaf), $(if (Test-Path -LiteralPath $cpOnDisk -PathType Leaf) { [string](([IO.File]::ReadAllText($cpOnDisk) | ConvertFrom-Json -AsHashtable).feed.startWhy) } else { $null }))
        started = ($null -ne $corePartitionHelper); ready = [bool]$corePartitionHelperLaunch.ready; readyWhy = [string]$corePartitionHelperLaunch['readyWhy']
        notReady = [bool]$corePartitionHelperNotReady; helperWhy = [string]$corePartitionHelperWhy; publishedNotReady = [bool]$global:cpSaved.helperNotReady
        published = @($ps.rows, $ps.pkgWattsMean, $ps.pkgTempCMean, $(if ($null -ne $ps) { [string]$ps.reasons['pkgWattsMean'] })); startWhy = [string]$global:cpSaved.feed.startWhy; pkg = @($sc.pkgWattsMean, $sc.pkgWattsMax, $sc.pkgTempCMean, $sc.pkgTempCMax)
        topo = $sc.corePartitionTopologyOk; why = [string]$sc.corePartitionNullReasons; errors = @($corePartitionErrors)
    }
    if ($null -ne $corePartitionHelper -and -not $corePartitionHelper.HasExited) { $corePartitionHelper.Kill() }
  } catch { $out[$mode] = [ordered]@{ threw = [string]$_.Exception.Message + ' @ ' + [string]$_.InvocationInfo.PositionMessage } }
}
$out | ConvertTo-Json -Compress -Depth 8
"""
MARKER_DRIVER = MARKER_DRIVER.replace("__FIXTURE_ZONE_PS__", FIXTURE_ZONE_PS)


# r14 (sol r13d B1 = r13d OPEN A1, CORE-PARTITION-SINGLE-PUBLICATION-AFTER-SNAPSHOT-1): the job's own regions run for real inside a child pwsh
# shaped like the job (its outer try, a terminal in it, its outer finally carrying region 4 when the job has one), one child per terminal class.
# The run log the start verdict reads is log A; a terminal after the job's later read reads log B (worker_threads changed), as sol reproduced.
# CP_SAVE: ok, record-throws (every core-partition.json write throws), all-throws (its typed status write throws too). Each publication is
# kept by value (cp-save-<n>.json), so a publication before the snapshot comparison is visible even when a later one replaced it.
TERMINAL_CHILD_HEAD = r"""
$ErrorActionPreference = 'Stop'
$Work = $env:CP_TWORK; $Pub = $Work
function Write-JobTrace([string]$Message) { }
function Publish-AttrCudaText { param([string]$Path, [string]$Value) [IO.File]::WriteAllText($Path, $Value) }
function New-AttrCudaDirectory { param([string]$Path) }
function Save-Json { param($Object, $Path)
    $leaf = Split-Path -Leaf $Path
    if ($leaf -eq 'core-partition.json' -and $env:CP_SAVE -ne 'ok') { throw 'save-json-refused-by-test' }
    if ($leaf -eq 'core-partition-unpublished.json' -and $env:CP_SAVE -eq 'all-throws') { throw 'status-refused-by-test' }
    $j = $Object | ConvertTo-Json -Depth 30
    [IO.File]::WriteAllText($Path, $j)
    if ($leaf -eq 'core-partition.json') { $n = @(Get-ChildItem -LiteralPath $Work -Filter 'cp-save-*.json').Count; [IO.File]::WriteAllText((Join-Path $Work "cp-save-$n.json"), $j) }
}
function Resolve-AttrCudaSmokeRunLog { param($ResultJsonPath, $ContainingRoot) $p = Join-Path $ContainingRoot 'run.log'; if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { throw 'run log unresolvable' }; [pscustomobject]@{ path = $p; sha256 = (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLowerInvariant() } }
$exePath = 'C:\no\such\MLVApp.exe'; $SmokeProcessTimeoutMs = 60000; $FixtureRehearsal = $false; $SourceCommit = '0' * 40; $ClipId = 'terminal-driver'
$env:HEAVY_SLOT_FEED = Join-Path $Work 'feed.csv'
[IO.File]::WriteAllText($env:HEAVY_SLOT_FEED, "26.10.2026,00:59:59,x,20.0,5.0,No,No`n")
$env:CP_MARKER = 'good'
$runLogPath = Join-Path $Work 'run.log'
$resultPath = Join-Path $Work 'result.json'
function Set-LogB { [IO.File]::WriteAllText($runLogPath, [IO.File]::ReadAllText($runLogPath).Replace('worker_threads=16', 'worker_threads=8')) }
try {
"""
# the MARKER_DRIVER 'good' setup: a window row 400 ms after the measured launch, the runner's result.json, the helper's signed record and log A
TERMINAL_CHILD_SETUP = r"""
__FIXTURE_ZONE_PS__
[IO.File]::AppendAllText($env:HEAVY_SLOT_FEED, (Format-CpFixtureStamp $corePartitionMeasuredLaunchUtc.AddMilliseconds(400)) + ",x,70.0,45.0,No,No`n")
$now = [DateTime]::UtcNow
[IO.File]::WriteAllText($resultPath, ([ordered]@{ process = [ordered]@{ id = 5000; startedAtUtc = $now.AddSeconds(-5).ToString('o'); endedAtUtc = $now.ToString('o') } } | ConvertTo-Json -Depth 3))
$mb = ((Get-CorePartitionMonoMs) - 150).ToString([Globalization.CultureInfo]::InvariantCulture)
$inst = '{"pid":5000,"startUtcTicks":' + $now.AddSeconds(-5).Ticks + ',"firstSeenUtcTicks":' + $now.AddSeconds(-4.9).Ticks + ',"firstMs":10,"aliveMs":40,"goneUtcTicks":' + $now.Ticks + ',"goneMs":50}'
$rb = [Text.Encoding]::UTF8.GetBytes('{"schema":"mlv-app/core-partition-helper/v1","pid":' + $corePartitionHelperLaunch.pid + ',"monoBaseMs":' + $mb + ',"app":' + $inst + ',"instances":[' + $inst + '],"others":[],"clockSkewMaxMs":0}')
[IO.File]::WriteAllBytes($corePartitionHelperOut, $rb)
[IO.File]::WriteAllText("$corePartitionHelperOut.mac", [Convert]::ToHexString([Security.Cryptography.HMACSHA256]::new([Text.Encoding]::UTF8.GetBytes($corePartitionHelperNonce)).ComputeHash($rb)))
[IO.File]::WriteAllText($runLogPath, '[' + $corePartitionMeasuredLaunchUtc.AddMilliseconds(100).ToString('yyyy-MM-ddTHH:mm:ss.fffZ') + "] [info] [0x1] playback_smoke.start session=1 worker_threads=16`n[" + $corePartitionMeasuredLaunchUtc.AddMilliseconds(110).ToString('yyyy-MM-ddTHH:mm:ss.fffZ') + "] [info] [0x1] playback_smoke.measured_session id=1`n[" + $corePartitionMeasuredLaunchUtc.AddMilliseconds(150).ToString('yyyy-MM-ddTHH:mm:ss.fffZ') + "] [info] [0x1] playback_smoke.summary session=1 reason=play-stop elapsed_ms=50.000 presented_frames=1`n")
"""
TERMINAL_CHILD_SETUP = TERMINAL_CHILD_SETUP.replace("__FIXTURE_ZONE_PS__", FIXTURE_ZONE_PS)
TERMINAL_SUCCESS_TAIL = "__METRICS__\nWrite-Output \"PUBLISHWHY=$corePartitionPublishWhy\"\nexit 0\n"
# terminal class -> (CP_SAVE, the body that follows the smoke-launch finally)
TERMINALS = {
    # exit 23 after the later log read (G 3376): sol r13d B1's own reproduction
    "presentmon-unavailable": ("ok", "Set-LogB\n$rawLog = [IO.File]::ReadAllText($runLogPath)\nWrite-Output 'RESULT=PRESENTMON_UNAVAILABLE'\nexit 23\n"),
    # an early refusal before the later log read (G 3134 / 3190: SMOKE_RUN_FAILED, SMOKE_LOG_UNAVAILABLE)
    "smoke-log-unavailable": ("ok", "Write-Output 'RESULT=SMOKE_LOG_UNAVAILABLE'\nexit 16\n"),
    # a mid-run failure: an uncaught throw after the later log read (G 3223-3228, a smoke artifact publication)
    "mid-run-throw": ("ok", "Set-LogB\n$rawLog = [IO.File]::ReadAllText($runLogPath)\nthrow 'smoke artifact publish failed after the later log read'\n"),
    # success: the snapshot matches (control) / does not (nothing may be published before the comparison)
    "success-match": ("ok", "$rawLog = [IO.File]::ReadAllText($runLogPath)\n" + TERMINAL_SUCCESS_TAIL),
    "success-mismatch": ("ok", "Set-LogB\n$rawLog = [IO.File]::ReadAllText($runLogPath)\n" + TERMINAL_SUCCESS_TAIL),
    # r14 item 2: the status write fails too (success, and a failure terminal) / only the record write fails (control)
    "success-unrecorded": ("all-throws", "$rawLog = [IO.File]::ReadAllText($runLogPath)\n" + TERMINAL_SUCCESS_TAIL),
    "success-status-written": ("record-throws", "$rawLog = [IO.File]::ReadAllText($runLogPath)\n" + TERMINAL_SUCCESS_TAIL),
    "terminal-unrecorded": ("all-throws", "Set-LogB\n$rawLog = [IO.File]::ReadAllText($runLogPath)\nWrite-Output 'RESULT=PRESENTMON_UNAVAILABLE'\nexit 23\n"),
}
TERMINAL_DRIVER = r"""
$ErrorActionPreference = 'Stop'
$job = [IO.File]::ReadAllText($env:CP_JOB) -replace "`r`n", "`n"
$regions = @(); $at = 0
while (($s = $job.IndexOf($env:CP_OPEN, $at)) -ge 0) { $e = $job.IndexOf($env:CP_CLOSE, $s); $regions += $job.Substring($s, $e - $s); $at = $e + 1 }
$fake = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($env:CP_FAKE_HELPER))
$pre = [regex]::Replace($regions[0], "(?m)^\`$CorePartitionHelperEncoded = '[^']*'", { "`$CorePartitionHelperEncoded = '$fake'" })
$pre = [regex]::Replace($pre, '(?m)^\$CorePartitionHelperAffinity = \[int64\]\d+', '$CorePartitionHelperAffinity = [int64]1')
# region 4 (the outer finally's) is every region after the summary lines; a job without one (29375694) runs its terminal with an empty finally
$fin = $(if ($regions.Count -gt 4) { $regions[4..($regions.Count - 1)] -join "`n" } else { '' })
$terminals = $env:CP_TERMINALS | ConvertFrom-Json -AsHashtable
$out = [ordered]@{}
foreach ($name in @($terminals.Keys | Sort-Object)) {
    $dir = Join-Path $env:CP_WORK $name; [void](New-Item -ItemType Directory -Path $dir)
    $body = ([string]$terminals[$name][1]).Replace('__METRICS__', $regions[2])
    $kill = '    if ((Test-Path -LiteralPath ''variable:corePartitionHelper'') -and $null -ne $corePartitionHelper -and -not $corePartitionHelper.HasExited) { $corePartitionHelper.Kill() }'
    $child = $env:CP_HEAD + "`n" + $pre + "`n" + $env:CP_SETUP + "`n" + $regions[1] + "`n" + $body + "`n} finally {`n" + $fin + "`n" + $kill + "`n}`n"
    $childPath = Join-Path $dir 'child.ps1'; [IO.File]::WriteAllText($childPath, $child)
    $env:CP_TWORK = $dir; $env:CP_SAVE = [string]$terminals[$name][0]
    $stdout = @(& "$env:ProgramFiles\PowerShell\7\pwsh.exe" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $childPath 2>&1 | ForEach-Object { [string]$_ })
    $rc = $LASTEXITCODE
    $cpPath = Join-Path $dir 'core-partition.json'
    $cp = $(if (Test-Path -LiteralPath $cpPath -PathType Leaf) { [IO.File]::ReadAllText($cpPath) | ConvertFrom-Json -AsHashtable })
    $saves = @(Get-ChildItem -LiteralPath $dir -Filter 'cp-save-*.json' | Sort-Object Name | ForEach-Object { $sv = [IO.File]::ReadAllText($_.FullName) | ConvertFrom-Json -AsHashtable; , @($sv.feed.summary.rows, [string]$sv.feed.startWhy) })
    $stPath = Join-Path $dir 'core-partition-unpublished.json'
    $st = $(if (Test-Path -LiteralPath $stPath -PathType Leaf) { [IO.File]::ReadAllText($stPath) | ConvertFrom-Json -AsHashtable })
    $smPath = Join-Path $dir 'summary.json'
    $sm = $(if (Test-Path -LiteralPath $smPath -PathType Leaf) { [IO.File]::ReadAllText($smPath) | ConvertFrom-Json -AsHashtable })
    $out[$name] = [ordered]@{
        rc = $rc; stdout = $stdout
        onDisk = $(if ($null -ne $cp) { [ordered]@{ rows = $cp.feed.summary.rows; watts = $cp.feed.summary.pkgWattsMean; startWhy = [string]$cp.feed.startWhy; wattsWhy = [string]$cp.feed.summary.reasons['pkgWattsMean']; helper = ($null -ne $cp.helper) } })
        saves = $saves
        status = $(if ($null -ne $st) { [ordered]@{ stage = $st.stage; why = $st.why; startWhy = $st.startWhy; staleRecordOnDisk = $st.staleRecordOnDisk; errors = @($st.errors) } })
        summary = $(if ($null -ne $sm) { [ordered]@{ result = $sm.result; reason = $sm.reason } })
    }
}
$out | ConvertTo-Json -Compress -Depth 8
"""


# CORE-PARTITION-TERMINAL-TEST-REAL-PUBLISHER-1 (ledger 2026-10-28T14:47:12Z, #696 key3 r14b H3, fable r13d CORE-PARTITION-STATUS-REAL-PUBLISHER-TEST-1):
# TERMINAL_CHILD_HEAD above stubs Save-Json (it throws on a switch, it never publishes) and Publish-AttrCudaText (a bare WriteAllText), so the REAL
# Save-Json -> Publish-AttrCudaText slot path that writes core-partition.json and core-partition-unpublished.json was never run by any test. These
# children are the same terminals with neither stub: the driver lifts the job's own Save-Json and Publish-AttrCudaText, and everything they call
# (Assert-AttrCudaWritableFileSlot, Get-AttrCudaFileId, ...), out of the GENERATED job text by AST, and a name in the work directory is occupied
# before the child starts (a directory: the slot refuses it; a second hard link: the slot refuses to remove one of two names).
_STUB_PUBLISH = "function Publish-AttrCudaText { param([string]$Path, [string]$Value) [IO.File]::WriteAllText($Path, $Value) }\n"
_STUB_SAVE_FROM = "function Save-Json { param($Object, $Path)\n"
_STUB_SAVE_TO = "function Resolve-AttrCudaSmokeRunLog"


def _real_publisher_head(stubbed: str) -> str:
    """TERMINAL_CHILD_HEAD with its Publish-AttrCudaText stub line and its Save-Json stub block replaced by one placeholder the driver fills."""
    if stubbed.count(_STUB_PUBLISH) != 1 or stubbed.count(_STUB_SAVE_FROM) != 1 or stubbed.count(_STUB_SAVE_TO) != 1:
        raise RuntimeError("TERMINAL_CHILD_HEAD no longer has the Publish-AttrCudaText / Save-Json stubs this head is derived from")
    head = stubbed.replace(_STUB_PUBLISH, "")
    start, end = head.index(_STUB_SAVE_FROM), head.index(_STUB_SAVE_TO)
    return head[:start] + "__REAL_FUNCTIONS__\n" + head[end:]


REAL_PUBLISHER_CHILD_HEAD = _real_publisher_head(TERMINAL_CHILD_HEAD)
# the stand-ins the real head still carries (Write-JobTrace, New-AttrCudaDirectory, Resolve-AttrCudaSmokeRunLog): never lifted over them
REAL_PUBLISHER_KEPT_STUBS = ("Write-JobTrace", "Resolve-AttrCudaSmokeRunLog", "New-AttrCudaDirectory")
REAL_PUBLISHER_REQUIRED = ("Save-Json", "Publish-AttrCudaText", "Assert-AttrCudaWritableFileSlot")
OCCUPY_STALE_RECORD = '{"schema":"stale-record","feed":{"summary":{"rows":99},"startWhy":""}}'
_PRESENTMON_TERMINAL = "Set-LogB\n$rawLog = [IO.File]::ReadAllText($runLogPath)\nWrite-Output 'RESULT=PRESENTMON_UNAVAILABLE'\nexit 23\n"
_SUCCESS_BODY = "$rawLog = [IO.File]::ReadAllText($runLogPath)\n" + TERMINAL_SUCCESS_TAIL
# case -> (CP_SAVE (unused by the real head), the body after the smoke-launch finally, {name occupied before the run: 'dir' | 'hardlink'})
REAL_TERMINALS = {
    # control: nothing occupied, success whose later read is the same snapshot -> the real path writes core-partition.json once, no status
    "real-success": ("ok", _SUCCESS_BODY, {}),
    # only the status name occupied: the record publishes, the status is never needed -> the job is undisturbed
    "real-status-occupied": ("ok", _SUCCESS_BODY, {"core-partition-unpublished.json": "dir"}),
    # only the record name occupied (a directory): the real slot refuses it three times, the real status write succeeds -> published as unpublished
    "real-record-occupied": ("ok", _SUCCESS_BODY, {"core-partition.json": "dir"}),
    # both occupied: the record refuses and the typed status refuses too -> CORE_PARTITION_UNRECORDED, exit 32, and a failure terminal keeps its own exit
    "real-both-occupied": ("ok", _SUCCESS_BODY, {"core-partition.json": "dir", "core-partition-unpublished.json": "dir"}),
    "real-both-occupied-terminal": ("ok", _PRESENTMON_TERMINAL, {"core-partition.json": "dir", "core-partition-unpublished.json": "dir"}),
    # a stale record of an earlier run holds a second hard link: the slot will not remove one of two names, the stale record stays, the status says so
    "real-stale-multi-link": ("ok", _SUCCESS_BODY, {"core-partition.json": "hardlink"}),
}
REAL_PUBLISHER_DRIVER = r"""
$ErrorActionPreference = 'Stop'
$job = [IO.File]::ReadAllText($env:CP_JOB) -replace "`r`n", "`n"
$regions = @(); $at = 0
while (($s = $job.IndexOf($env:CP_OPEN, $at)) -ge 0) { $e = $job.IndexOf($env:CP_CLOSE, $s); $regions += $job.Substring($s, $e - $s); $at = $e + 1 }
$fake = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($env:CP_FAKE_HELPER))
$pre = [regex]::Replace($regions[0], "(?m)^\`$CorePartitionHelperEncoded = '[^']*'", { "`$CorePartitionHelperEncoded = '$fake'" })
$pre = [regex]::Replace($pre, '(?m)^\$CorePartitionHelperAffinity = \[int64\]\d+', '$CorePartitionHelperAffinity = [int64]1')
$fin = $(if ($regions.Count -gt 4) { $regions[4..($regions.Count - 1)] -join "`n" } else { '' })
# the REAL publisher: Save-Json, Publish-AttrCudaText and everything they call, lifted from the generated job's own text (never rewritten)
$parsed = [System.Management.Automation.Language.Parser]::ParseInput($job, [ref]$null, [ref]$null)
$defs = @{}
foreach ($d in $parsed.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $false)) { $defs[$d.Name] = $d }
$kept = @($env:CP_KEPT_STUBS -split ',')
$take = [Collections.Generic.List[string]]::new(); $queue = [Collections.Generic.Queue[string]]::new()
foreach ($n in @($env:CP_REQUIRED -split ',')) { $queue.Enqueue($n) }
while ($queue.Count -gt 0) {
    $n = $queue.Dequeue()
    if (-not $defs.ContainsKey($n) -or $take -contains $n -or $kept -contains $n) { continue }
    $take.Add($n)
    foreach ($c in $defs[$n].FindAll({ param($x) $x -is [System.Management.Automation.Language.CommandAst] }, $true)) { $cn = $c.GetCommandName(); if ($cn) { $queue.Enqueue($cn) } }
}
$real = (@($take | ForEach-Object { $defs[$_].Extent.Text }) -join "`n")
$terminals = $env:CP_TERMINALS | ConvertFrom-Json -AsHashtable
$out = [ordered]@{ '__lifted__' = @($take) }
foreach ($name in @($terminals.Keys | Sort-Object)) {
    $dir = Join-Path $env:CP_WORK $name; [void](New-Item -ItemType Directory -Path $dir)
    $plants = $terminals[$name][2]
    foreach ($pn in @($plants.Keys)) {
        $pp = Join-Path $dir $pn
        if ($plants[$pn] -eq 'dir') { [void](New-Item -ItemType Directory -Path $pp) }
        elseif ($plants[$pn] -eq 'hardlink') { [IO.File]::WriteAllText($pp, $env:CP_STALE); [void](New-Item -ItemType HardLink -Path "$pp.other-name" -Target $pp) }
    }
    $body = ([string]$terminals[$name][1]).Replace('__METRICS__', $regions[2])
    $kill = '    if ((Test-Path -LiteralPath ''variable:corePartitionHelper'') -and $null -ne $corePartitionHelper -and -not $corePartitionHelper.HasExited) { $corePartitionHelper.Kill() }'
    $child = $env:CP_HEAD.Replace('__REAL_FUNCTIONS__', $real) + "`n" + $pre + "`n" + $env:CP_SETUP + "`n" + $regions[1] + "`n" + $body + "`n} finally {`n" + $fin + "`n" + $kill + "`n}`n"
    $childPath = Join-Path $dir 'child.ps1'; [IO.File]::WriteAllText($childPath, $child)
    $env:CP_TWORK = $dir; $env:CP_SAVE = [string]$terminals[$name][0]
    $stdout = @(& "$env:ProgramFiles\PowerShell\7\pwsh.exe" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $childPath 2>&1 | ForEach-Object { [string]$_ })
    $rc = $LASTEXITCODE
    $cpPath = Join-Path $dir 'core-partition.json'
    $cp = $(if (Test-Path -LiteralPath $cpPath -PathType Leaf) { [IO.File]::ReadAllText($cpPath) | ConvertFrom-Json -AsHashtable })
    $stPath = Join-Path $dir 'core-partition-unpublished.json'
    $st = $(if (Test-Path -LiteralPath $stPath -PathType Leaf) { [IO.File]::ReadAllText($stPath) | ConvertFrom-Json -AsHashtable })
    $smPath = Join-Path $dir 'summary.json'
    $sm = $(if (Test-Path -LiteralPath $smPath -PathType Leaf) { [IO.File]::ReadAllText($smPath) | ConvertFrom-Json -AsHashtable })
    $occupied = [ordered]@{}
    foreach ($pn in @($plants.Keys | Sort-Object)) {
        $pp = Join-Path $dir $pn; $it = Get-Item -LiteralPath $pp -Force -ErrorAction SilentlyContinue
        $occupied[$pn] = [ordered]@{ exists = ($null -ne $it); isDir = ($null -ne $it -and $it.PSIsContainer); entries = $(if ($null -ne $it -and $it.PSIsContainer) { @(Get-ChildItem -LiteralPath $pp -Force).Count }); text = $(if ($null -ne $it -and -not $it.PSIsContainer) { [IO.File]::ReadAllText($pp) }) }
    }
    $out[$name] = [ordered]@{
        rc = $rc; stdout = $stdout
        onDisk = $(if ($null -ne $cp) { [ordered]@{ rows = $cp.feed.summary.rows; watts = $cp.feed.summary.pkgWattsMean; startWhy = [string]$cp.feed.startWhy; wattsWhy = $(if ($null -ne $cp.feed.summary.reasons) { [string]$cp.feed.summary.reasons['pkgWattsMean'] }); helper = ($null -ne $cp.helper); schema = [string]$cp.schema } })
        status = $(if ($null -ne $st) { [ordered]@{ schema = $st.schema; stage = $st.stage; why = $st.why; startWhy = $st.startWhy; staleRecordOnDisk = $st.staleRecordOnDisk; errors = @($st.errors) } })
        summary = $(if ($null -ne $sm) { [ordered]@{ result = $sm.result; reason = $sm.reason } })
        occupied = $occupied
        names = @(Get-ChildItem -LiteralPath $dir -Force | ForEach-Object { $_.Name } | Sort-Object)
    }
}
$out | ConvertTo-Json -Compress -Depth 8
"""


# r2 (Dot improvement): the decoded helper run for real against a stand-in "app" (a copy of PING.EXE named mlvfake.exe; never MLVApp). One instance
# of that exe already runs when the helper starts, a second starts after it is ready: only the second may be bound as the measured app.
IDENTITY_DRIVER = r"""
$ErrorActionPreference = 'Stop'
$dir = $env:CP_DIR
$exe = Join-Path $dir 'mlvfake.exe'
Copy-Item -LiteralPath 'C:\Windows\System32\PING.EXE' -Destination $exe
$pre = Start-Process -FilePath $exe -ArgumentList @('-n', '40', '127.0.0.1') -PassThru -WindowStyle Hidden
try {
    Start-Sleep -Milliseconds 1500
    $psi = [Diagnostics.ProcessStartInfo]::new("$env:ProgramFiles\PowerShell\7\pwsh.exe", "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $($env:CP_ENCODED)")
    $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
    $psi.Environment['MLV_CP_EXE'] = $exe
    $psi.Environment['MLV_CP_STOP'] = Join-Path $dir 'stop'
    $psi.Environment['MLV_CP_READY'] = Join-Path $dir 'ready'
    $psi.Environment['MLV_CP_OUT'] = Join-Path $dir 'helper.json'
    $psi.Environment['MLV_CP_LAUNCH'] = Join-Path $dir 'launch'
    $psi.Environment['MLV_CP_MEASURED'] = Join-Path $dir 'measured'
    $psi.Environment['MLV_CP_BENCH'] = '0'; $psi.Environment['MLV_CP_LOAD'] = '0'; $psi.Environment['MLV_CP_HELPER'] = '1'; $psi.Environment['MLV_CP_THREADS'] = '0'
    $psi.Environment['MLV_CP_DEADLINE_MS'] = '90000'
    $h = [Diagnostics.Process]::Start($psi)
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (-not (Test-Path (Join-Path $dir 'ready')) -and -not $h.HasExited -and $sw.ElapsedMilliseconds -lt 30000) { Start-Sleep -Milliseconds 100 }
    $mid = Start-Process -FilePath $exe -ArgumentList @('-n', '40', '127.0.0.1') -PassThru -WindowStyle Hidden
    Start-Sleep -Milliseconds 1500
    [IO.File]::WriteAllText((Join-Path $dir 'launch'), [string][DateTime]::UtcNow.Ticks)
    Start-Sleep -Milliseconds 700
    $post = Start-Process -FilePath $exe -ArgumentList @('-n', '6', '127.0.0.1') -PassThru -WindowStyle Hidden
    [void]$post.WaitForExit(20000)
    Start-Sleep -Seconds 1
    [IO.File]::WriteAllText((Join-Path $dir 'measured'), [string]$post.Id)
    Set-Content -LiteralPath (Join-Path $dir 'stop') -Value 'stop'
    if (-not $h.WaitForExit(20000)) { $h.Kill() }
    $r = Get-Content -LiteralPath (Join-Path $dir 'helper.json') -Raw | ConvertFrom-Json
    [ordered]@{ prePid = $pre.Id; midPid = $mid.Id; postPid = $post.Id; seen = $r.app.pid; instances = @($r.instances | ForEach-Object { $_.pid }) } | ConvertTo-Json -Compress
} finally {
    if (-not $pre.HasExited) { $pre.Kill() }
    if ($null -ne $mid -and -not $mid.HasExited) { $mid.Kill() }
}
"""


# sol r4 A2: the smoke runner starts a short same-exe probe (--help) after the measured-launch instant and before the measured app. The decoded helper,
# with its load on, runs against a stand-in probe (~5 s) and then the stand-in measured app (~8 s): only the measured instance's samples are app samples
# and the load totals are its own.
PROBE_DRIVER = r"""
$ErrorActionPreference = 'Stop'
$dir = $env:CP_DIR
$exe = Join-Path $dir 'mlvfake.exe'
Copy-Item -LiteralPath 'C:\Windows\System32\PING.EXE' -Destination $exe
$psi = [Diagnostics.ProcessStartInfo]::new("$env:ProgramFiles\PowerShell\7\pwsh.exe", "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $($env:CP_ENCODED)")
$psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
$psi.Environment['MLV_CP_EXE'] = $exe
$psi.Environment['MLV_CP_STOP'] = Join-Path $dir 'stop'
$psi.Environment['MLV_CP_READY'] = Join-Path $dir 'ready'
$psi.Environment['MLV_CP_OUT'] = Join-Path $dir 'helper.json'
$psi.Environment['MLV_CP_LAUNCH'] = Join-Path $dir 'launch'
$psi.Environment['MLV_CP_MEASURED'] = Join-Path $dir 'measured'
$psi.Environment['MLV_CP_BENCH'] = '0'; $psi.Environment['MLV_CP_LOAD'] = '1'; $psi.Environment['MLV_CP_HELPER'] = '1'; $psi.Environment['MLV_CP_THREADS'] = '1'
$psi.Environment['MLV_CP_DEADLINE_MS'] = '120000'
$h = [Diagnostics.Process]::Start($psi)
try {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (-not (Test-Path (Join-Path $dir 'ready')) -and -not $h.HasExited -and $sw.ElapsedMilliseconds -lt 60000) { Start-Sleep -Milliseconds 100 }
    [IO.File]::WriteAllText((Join-Path $dir 'launch'), [string][DateTime]::UtcNow.Ticks)
    Start-Sleep -Milliseconds 300
    $probe = Start-Process -FilePath $exe -ArgumentList @('-n', '6', '127.0.0.1') -PassThru -WindowStyle Hidden
    [void]$probe.WaitForExit(30000)
    Start-Sleep -Milliseconds 800
    $measured = Start-Process -FilePath $exe -ArgumentList @('-n', '9', '127.0.0.1') -PassThru -WindowStyle Hidden
    [void]$measured.WaitForExit(30000)
    Start-Sleep -Seconds 1
    [IO.File]::WriteAllText((Join-Path $dir 'measured'), [string]$measured.Id)
    Set-Content -LiteralPath (Join-Path $dir 'stop') -Value 'stop'
    if (-not $h.WaitForExit(30000)) { $h.Kill() }
    $r = Get-Content -LiteralPath (Join-Path $dir 'helper.json') -Raw | ConvertFrom-Json
    $life = @{}; foreach ($i in @($r.instances)) { $life[[string]$i.pid] = ([int64]$i.lastSeenUtcTicks - [int64]$i.firstSeenUtcTicks) / 1e7 }
    [ordered]@{ probePid = $probe.Id; measuredPid = $measured.Id; app = $r.app.pid; instances = @($r.instances | ForEach-Object { $_.pid }); measuredLifeSec = $life[[string]$measured.Id]
        loadSec = $r.load.seconds; loadBytes = $r.load.bytes; sessions = $r.load.sessions; appSamples = @($r.samples | Where-Object { $_.app }).Count; errors = @($r.errors) } | ConvertTo-Json -Compress
} finally {
    if (-not $h.HasExited) { $h.Kill() }
}
"""


# sol r4 CP-02: an unrelated same-path process starts right after the measured-launch instant and lives throughout; the measured app starts later.
# The r4 helper bound the first one and never looked again. The decoded helper is run for real (stand-in exe, never MLVApp), handed the measured
# pid the way the job hands it over (before the stop file), and its record goes through the generator's own Get-CorePartitionScalars (lifted).
SAME_PATH_DRIVER = r"""
$ErrorActionPreference = 'Stop'
$dir = $env:CP_DIR
$exe = Join-Path $dir 'mlvfake.exe'
Copy-Item -LiteralPath 'C:\Windows\System32\PING.EXE' -Destination $exe
$psi = [Diagnostics.ProcessStartInfo]::new("$env:ProgramFiles\PowerShell\7\pwsh.exe", "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $($env:CP_ENCODED)")
$psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
$psi.Environment['MLV_CP_EXE'] = $exe
$psi.Environment['MLV_CP_STOP'] = Join-Path $dir 'stop'
$psi.Environment['MLV_CP_READY'] = Join-Path $dir 'ready'
$psi.Environment['MLV_CP_OUT'] = Join-Path $dir 'helper.json'
$psi.Environment['MLV_CP_LAUNCH'] = Join-Path $dir 'launch'
$psi.Environment['MLV_CP_MEASURED'] = Join-Path $dir 'measured'
$psi.Environment['MLV_CP_BENCH'] = '0'; $psi.Environment['MLV_CP_LOAD'] = '1'; $psi.Environment['MLV_CP_HELPER'] = '1'; $psi.Environment['MLV_CP_THREADS'] = '1'
$psi.Environment['MLV_CP_DEADLINE_MS'] = '120000'
$h = [Diagnostics.Process]::Start($psi)
$other = $null; $pre = $null
try {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (-not (Test-Path (Join-Path $dir 'ready')) -and -not $h.HasExited -and $sw.ElapsedMilliseconds -lt 60000) { Start-Sleep -Milliseconds 100 }
    # adversary r5 A1: a same-path process started BEFORE the launch instant and still alive through the measurement
    $pre = Start-Process -FilePath $exe -ArgumentList @('-n', '30', '127.0.0.1') -PassThru -WindowStyle Hidden
    Start-Sleep -Milliseconds 700
    [IO.File]::WriteAllText((Join-Path $dir 'launch'), [string][DateTime]::UtcNow.Ticks)
    Start-Sleep -Milliseconds 50
    $other = Start-Process -FilePath $exe -ArgumentList @('-n', '30', '127.0.0.1') -PassThru -WindowStyle Hidden
    Start-Sleep -Milliseconds 1500
    $measured = Start-Process -FilePath $exe -ArgumentList @('-n', '5', '127.0.0.1') -PassThru -WindowStyle Hidden
    $measuredStart = $measured.StartTime.ToUniversalTime().Ticks - 5000000
    [void]$measured.WaitForExit(30000)
    $measuredEnd = [DateTime]::UtcNow.Ticks
    Start-Sleep -Seconds 1
    [IO.File]::WriteAllText((Join-Path $dir 'measured'), [string]$measured.Id)
    Set-Content -LiteralPath (Join-Path $dir 'stop') -Value 'stop'
    if (-not $h.WaitForExit(30000)) { $h.Kill() }
    $r = Get-Content -LiteralPath (Join-Path $dir 'helper.json') -Raw | ConvertFrom-Json
    $bench = [int64]@($r.instances)[0].affinityFirst
    $mp = @{}; if ((Get-Command Get-CorePartitionScalars).Parameters.ContainsKey('MeasuredPid')) { $mp.MeasuredPid = [int64]$measured.Id; $mp.MeasuredStartTicks = $measuredStart; $mp.MeasuredEndTicks = $measuredEnd }
    $s = Get-CorePartitionScalars $r ([ordered]@{ reasons = [ordered]@{} }) $bench 0 0 @{ value = 1; why = $null } $null $false @mp
    [ordered]@{ prePid = $pre.Id; otherPid = $other.Id; measuredPid = $measured.Id; app = $r.app.pid; instances = @($r.instances | ForEach-Object { $_.pid }); others = @($r.others | ForEach-Object { $_.pid }); recordedMeasuredPid = $r.measuredPid
        appSamples = @($r.samples | Where-Object { $_.app -and $_.appPid -ne $measured.Id }).Count; bench = $s.benchAffinityApplied; observed = $s.appAffinityObserved; why = [string]$s.corePartitionNullReasons } | ConvertTo-Json -Compress
} finally {
    if (-not $h.HasExited) { $h.Kill() }
    if ($null -ne $other -and -not $other.HasExited) { $other.Kill() }
    if ($null -ne $pre -and -not $pre.HasExited) { $pre.Kill() }
}
"""


# sol r6 CP-06: the decoded helper run for real, told to stop at once. Clean: it exits 0 and its record's HMAC under the job's key verifies (the
# generator's own Test-CorePartitionHelperMac, lifted). Planted: a file already sits at its record name, so its CreateNew refuses and it exits non-zero.
EXIT_DRIVER = r"""
$ErrorActionPreference = 'Stop'
function Start-CpHelper([string]$Sub, [bool]$Plant) {
    $d = Join-Path $env:CP_DIR $Sub
    [void](New-Item -ItemType Directory -Path $d)
    [IO.File]::WriteAllText((Join-Path $d 'stop'), 'stop')
    if ($Plant) { [IO.File]::WriteAllText((Join-Path $d 'helper.json'), '{"schema":"mlv-app/core-partition-helper/v1","pid":1}') }
    $psi = [Diagnostics.ProcessStartInfo]::new("$env:ProgramFiles\PowerShell\7\pwsh.exe", "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $($env:CP_ENCODED)")
    $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
    $psi.Environment['MLV_CP_EXE'] = Join-Path $d 'no-such-app.exe'
    $psi.Environment['MLV_CP_STOP'] = Join-Path $d 'stop'
    $psi.Environment['MLV_CP_READY'] = Join-Path $d 'ready'
    $psi.Environment['MLV_CP_OUT'] = Join-Path $d 'helper.json'
    $psi.Environment['MLV_CP_LAUNCH'] = Join-Path $d 'launch'
    $psi.Environment['MLV_CP_MEASURED'] = Join-Path $d 'measured'
    $psi.Environment['MLV_CP_BENCH'] = '0'; $psi.Environment['MLV_CP_LOAD'] = '0'; $psi.Environment['MLV_CP_HELPER'] = '1'; $psi.Environment['MLV_CP_THREADS'] = '0'
    $psi.Environment['MLV_CP_DEADLINE_MS'] = '60000'
    $psi.Environment['MLV_CP_NONCE'] = 'exit-driver-key-0123456789abcdef'
    $h = [Diagnostics.Process]::Start($psi)
    if (-not $h.WaitForExit(60000)) { $h.Kill(); [void]$h.WaitForExit(5000) }
    $mac = Join-Path $d 'helper.json.mac'
    $bytes = [IO.File]::ReadAllBytes((Join-Path $d 'helper.json'))
    $macText = $(if (Test-Path -LiteralPath $mac) { [IO.File]::ReadAllText($mac) })
    $ok = $(if (Get-Command Test-CorePartitionHelperMac -ErrorAction SilentlyContinue) { @((Test-CorePartitionHelperMac $bytes $macText 'exit-driver-key-0123456789abcdef'), (Test-CorePartitionHelperMac $bytes $macText 'another-key')) } else { @('absent') })
    # r8 A4: its ready marker verifies for this key and its own pid only; r8 A1: its record carries its largest wall/monotonic clock gap
    $rf = Join-Path $d 'ready'
    $readyOk = $(if (Get-Command Test-CorePartitionReadyMarker -ErrorAction SilentlyContinue) { @((Test-CorePartitionReadyMarker $rf (Get-CorePartitionReadyToken 'exit-driver-key-0123456789abcdef' $h.Id)),
        (Test-CorePartitionReadyMarker $rf (Get-CorePartitionReadyToken 'another-key' $h.Id)), (Test-CorePartitionReadyMarker $rf (Get-CorePartitionReadyToken 'exit-driver-key-0123456789abcdef' ($h.Id + 1)))) } else { @('absent') })
    $skew = $(try { ([Text.Encoding]::UTF8.GetString($bytes) | ConvertFrom-Json).clockSkewMaxMs } catch { 'unparsed' })
    @{ exit = $h.ExitCode; macFile = (Test-Path -LiteralPath $mac); mac = $ok; nonceInRecord = ([Text.Encoding]::UTF8.GetString($bytes)).Contains('exit-driver-key'); ready = $readyOk; skew = $skew }
}
$clean = Start-CpHelper 'clean' $false
$planted = Start-CpHelper 'planted' $true
[ordered]@{ clean = $clean; planted = $planted } | ConvertTo-Json -Compress -Depth 4
"""


NEWFILE_DRIVER = r"""
$ErrorActionPreference = 'Stop'
$src = [Text.Encoding]::Unicode.GetString([Convert]::FromBase64String($env:CP_ENCODED))
$m = [regex]::Match($src, '(?ms)^function Write-CorePartitionNewFile.*?^\}$')
if (-not $m.Success) { throw 'Write-CorePartitionNewFile is not in the helper' }
. ([scriptblock]::Create($m.Value))
$owner = Join-Path $env:CP_DIR 'owner.bin'
[IO.File]::WriteAllText($owner, 'original-bytes')
$ready = Join-Path $env:CP_DIR 'core-partition.ready'
New-Item -ItemType HardLink -Path $ready -Target $owner | Out-Null
$threw = $false
try { Write-CorePartitionNewFile $ready 'ready' } catch { $threw = $true }
$fresh = Join-Path $env:CP_DIR 'fresh.txt'
Write-CorePartitionNewFile $fresh 'ok'
[ordered]@{ threw = $threw; original = [IO.File]::ReadAllText($owner); fresh = [IO.File]::ReadAllText($fresh) } | ConvertTo-Json -Compress
"""


# CORE-PARTITION-HELPER-STOPFILE-OBSERVE-FLAKE-1: the test-only hold spliced into the decoded helper just before its stop-file check. Each pass
# writes pass-N.polled (the count of processes it still tracks after its polls and enumeration) and waits, bounded at 60 s and named on timeout, for
# pass-N.go, so a driver decides what happens between a pass's polls and its stop check instead of racing the host's scheduler for it.
# CORE-PARTITION-HELPER-PID-REUSE-1: the encoded helper carries no space around an assignment '=' (the generator drops them to make room)
COVERAGE_HOLD_ANCHOR = "\nif (Test-Path -LiteralPath $stop) { $rec.endedBy='stop-file'; break }\n"
COVERAGE_HOLD_HOOK = r"""
$cpPass++; $cpHold = [string]$env:CP_HOLD_DIR; $cpHw = [Diagnostics.Stopwatch]::StartNew()
[IO.File]::WriteAllText("$cpHold\pass-$cpPass.polled", [string]$live.Count)
while (-not (Test-Path -LiteralPath "$cpHold\pass-$cpPass.go") -and $cpHw.ElapsedMilliseconds -lt 60000) { Start-Sleep -Milliseconds 20 }
if (-not (Test-Path -LiteralPath "$cpHold\pass-$cpPass.go")) { $errs.Add("hold-timeout: pass $cpPass") }
"""


# r9 Dot 1 (= adversary r8 aeacec83 A1), the real helper (stand-in exe, never MLVApp), CORE-PARTITION-HELPER-STOPFILE-OBSERVE-FLAKE-1: the helper
# is held after each pass's polls and before its stop-file check (COVERAGE_HOLD_HOOK), so the driver orders its steps by the helper's own passes and
# never by a sleep. stop-while-alive: the measured pid and the stop file are written while the measured app still runs (an early stop), so the
# helper's watch ends before the runner's exit. stop-in-a-pass-polled-before-the-exit: the app exits and the stop lands while a pass that polled it
# alive is held (the hosted-runner shape: a slow pass straddles the exit). stop-after-a-pass-polled-the-exit (control): the stop is written once a
# pass that began after the exit has polled it, which is the order the job's stop has when the helper is not mid-pass; the helper must have observed it.
COVERAGE_DRIVER = r"""
$ErrorActionPreference = 'Stop'
$out = [ordered]@{}
function Wait-HelperPass($Helper, $Dir, $N) {
    $w = [Diagnostics.Stopwatch]::StartNew(); $f = Join-Path $Dir "pass-$N.polled"
    while ($true) {
        $t = try { [IO.File]::ReadAllText($f) } catch { '' }
        if ($t -match '^\d+$') { return [int]$t }
        if ($Helper.HasExited -or $w.ElapsedMilliseconds -gt 60000) { throw "helper pass $N never reached its hold (exited=$($Helper.HasExited))" }
        Start-Sleep -Milliseconds 20
    }
}
function Release-HelperPass($Dir, $N) { [IO.File]::WriteAllText((Join-Path $Dir "pass-$N.go"), 'go') }
foreach ($mode in @('stop-while-alive', 'stop-in-a-pass-polled-before-the-exit', 'stop-after-a-pass-polled-the-exit')) {
    $dir = Join-Path $env:CP_DIR $mode
    [void](New-Item -ItemType Directory -Path $dir)
    $exe = Join-Path $dir 'mlvfake.exe'
    Copy-Item -LiteralPath 'C:\Windows\System32\PING.EXE' -Destination $exe
    $psi = [Diagnostics.ProcessStartInfo]::new("$env:ProgramFiles\PowerShell\7\pwsh.exe", "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File `"$($env:CP_HELPER_FILE)`"")
    $psi.Environment['CP_HOLD_DIR'] = $dir
    $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
    $psi.Environment['MLV_CP_EXE'] = $exe
    $psi.Environment['MLV_CP_STOP'] = Join-Path $dir 'stop'
    $psi.Environment['MLV_CP_READY'] = Join-Path $dir 'ready'
    $psi.Environment['MLV_CP_OUT'] = Join-Path $dir 'helper.json'
    $psi.Environment['MLV_CP_LAUNCH'] = Join-Path $dir 'launch'
    $psi.Environment['MLV_CP_MEASURED'] = Join-Path $dir 'measured'
    $psi.Environment['MLV_CP_BENCH'] = '0'; $psi.Environment['MLV_CP_LOAD'] = '0'; $psi.Environment['MLV_CP_HELPER'] = '1'; $psi.Environment['MLV_CP_THREADS'] = '0'
    $psi.Environment['MLV_CP_DEADLINE_TICKS'] = [string]([DateTime]::UtcNow.AddSeconds(120).Ticks); $psi.Environment['MLV_CP_DEADLINE_MS'] = '120000'
    $h = [Diagnostics.Process]::Start($psi)
    $measured = $null
    try {
        $sw = [Diagnostics.Stopwatch]::StartNew()
        while (-not (Test-Path (Join-Path $dir 'ready')) -and -not $h.HasExited -and $sw.ElapsedMilliseconds -lt 60000) { Start-Sleep -Milliseconds 100 }
        [IO.File]::WriteAllText((Join-Path $dir 'launch'), [string][DateTime]::UtcNow.Ticks)
        Start-Sleep -Milliseconds 300
        $measured = Start-Process -FilePath $exe -ArgumentList @('-n', '120', '127.0.0.1') -PassThru -WindowStyle Hidden
        $measuredStart = $measured.StartTime.ToUniversalTime().Ticks - 5000000
        # hold on the first pass whose polls track the measured app (live count 1); every earlier pass is let go
        $n = 1; while ((Wait-HelperPass $h $dir $n) -lt 1) { Release-HelperPass $dir $n; $n++ }
        $exitTicks = $null
        if ($mode -ne 'stop-while-alive') { $measured.Kill(); [void]$measured.WaitForExit(30000); $exitTicks = [DateTime]::UtcNow.Ticks }
        [IO.File]::WriteAllText((Join-Path $dir 'measured'), [string]$measured.Id)
        if ($mode -eq 'stop-after-a-pass-polled-the-exit') {
            Release-HelperPass $dir $n; $n++
            if ((Wait-HelperPass $h $dir $n) -ne 0) { throw 'the pass after the exit still tracked the measured app' }
        }
        [IO.File]::WriteAllText((Join-Path $dir 'stop'), 'stop')
        Release-HelperPass $dir $n
        if (-not $h.WaitForExit(30000)) { $h.Kill(); throw "the $mode helper did not end on the stop file" }
        if (-not $measured.HasExited) { $measured.Kill() }
        [void]$measured.WaitForExit(30000)
        # CORE-PARTITION-R14B-A1A-TIMING-1: the host time between the stop and this read (helper teardown, a descheduled driver), injected by the
        # knob (CP_TEARDOWN_DELAY_MS, default none) so the fixture is proven independent of it.
        $injected = @(if ($env:CP_TEARDOWN_DELAY_MS) { $w = [Diagnostics.Stopwatch]::StartNew(); Start-Sleep -Milliseconds ([int]$env:CP_TEARDOWN_DELAY_MS); "CP_TEARDOWN_DELAY_MS $($w.ElapsedMilliseconds)" })
        $measuredEnd = [DateTime]::UtcNow.Ticks
        # CORE-PARTITION-R14B-A1A-TIMING-1: the runner's end is the measured app's own exit (stamped when its wait returned, before the helper could
        # poll it gone); the stop-while-alive app has no exit before the helper ends, and nothing here reads its end against a gone stamp.
        if ($null -ne $exitTicks) { $measuredEnd = $exitTicks }
        $r = Get-Content -LiteralPath (Join-Path $dir 'helper.json') -Raw | ConvertFrom-Json
        $inst = @($r.instances | Where-Object { $_.pid -eq $measured.Id })
        $bench = [int64]@($inst)[0].affinityFirst
        $s = Get-CorePartitionScalars $r ([ordered]@{ reasons = [ordered]@{} }) $bench 0 0 @{ value = 1; why = $null } $null $false -MeasuredPid ([int64]$measured.Id) -MeasuredStartTicks $measuredStart -MeasuredEndTicks $measuredEnd
        $out[$mode] = [ordered]@{ endedBy = $r.endedBy; app = $r.app.pid; measuredPid = $measured.Id; gone = @($inst)[0].goneUtcTicks; goneMs = @($inst)[0].goneMs; aliveMs = @($inst)[0].aliveMs
            bench = $s.benchAffinityApplied; observed = $s.appAffinityObserved; why = [string]$s.corePartitionNullReasons; injected = $injected }
    } finally {
        if (-not $h.HasExited) { $h.Kill() }
        if ($null -ne $measured -and -not $measured.HasExited) { $measured.Kill() }
    }
}
$out | ConvertTo-Json -Compress -Depth 4
"""


# r9 Dot 3 (= adversary r8 aeacec83 A3), the real helper with no stop file and a lost parent. A backward wall-clock step makes a wall-clock deadline
# lie far in the future: the seam hands the helper a wall deadline an hour away (MLV_CP_DEADLINE_TICKS, what an aeacec83 helper reads) and a 4 s
# monotonic budget (MLV_CP_DEADLINE_MS). The helper must end itself at the monotonic budget (endedBy=deadline), not run on for the hour.
DEADLINE_DRIVER = r"""
$ErrorActionPreference = 'Stop'
$dir = $env:CP_DIR
$psi = [Diagnostics.ProcessStartInfo]::new("$env:ProgramFiles\PowerShell\7\pwsh.exe", "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $($env:CP_ENCODED)")
$psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
$psi.Environment['MLV_CP_EXE'] = Join-Path $dir 'no-such-app.exe'
$psi.Environment['MLV_CP_STOP'] = Join-Path $dir 'stop'
$psi.Environment['MLV_CP_READY'] = Join-Path $dir 'ready'
$psi.Environment['MLV_CP_OUT'] = Join-Path $dir 'helper.json'
$psi.Environment['MLV_CP_LAUNCH'] = Join-Path $dir 'launch'
$psi.Environment['MLV_CP_MEASURED'] = Join-Path $dir 'measured'
$psi.Environment['MLV_CP_BENCH'] = '0'; $psi.Environment['MLV_CP_LOAD'] = '0'; $psi.Environment['MLV_CP_HELPER'] = '1'; $psi.Environment['MLV_CP_THREADS'] = '0'
$psi.Environment['MLV_CP_DEADLINE_TICKS'] = [string]([DateTime]::UtcNow.AddSeconds(3600).Ticks)
$psi.Environment['MLV_CP_DEADLINE_MS'] = '4000'
$sw = [Diagnostics.Stopwatch]::StartNew()
$h = [Diagnostics.Process]::Start($psi)
$ended = $h.WaitForExit(45000)
$sec = $sw.Elapsed.TotalSeconds
if (-not $ended) { $h.Kill(); [void]$h.WaitForExit(5000) }
$p = Join-Path $dir 'helper.json'
$endedBy = $(if (Test-Path -LiteralPath $p) { ([IO.File]::ReadAllText($p) | ConvertFrom-Json).endedBy } else { 'no-record' })
[ordered]@{ endedItself = $ended; seconds = [math]::Round($sec, 1); endedBy = $endedBy } | ConvertTo-Json -Compress
"""


@requires_windows_pwsh
class CorePartitionGeneratorTests(unittest.TestCase):
    """Runs the generator for real against a sparse clone with header-only ~30 s fixtures (the device test_dual_venue_evidence uses)."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="core-partition-")
        cls.tmp = Path(cls._tmp.name)
        cls.head = git("rev-parse", "HEAD")
        cls.repo = cls.tmp / "repo"
        subprocess.run(["git", "clone", "-q", "--shared", "--no-checkout", str(ROOT), str(cls.repo)], check=True)
        subprocess.run(["git", "-C", str(cls.repo), "sparse-checkout", "set", "--cone", "tools", "tests/fixtures/clips"], check=True)
        subprocess.run(["git", "-C", str(cls.repo), "checkout", "-q", cls.head], check=True)
        for stem in FIXTURE_IDS:
            write_synthetic_mlv(cls.repo / "tests" / "fixtures" / "clips" / (stem + MLV_EXT), FRAMES_30S_AT_23976)
        # The seam-off generator: this tree's tools/profiling and tools/gates (everything the generator reads through $PSScriptRoot), with the
        # one seam line turned off. Nothing else in the copy differs from the generator under test.
        off_root = cls.tmp / "seam-off"
        for part in ("profiling", "gates"):
            shutil.copytree(ROOT / "tools" / part, off_root / "tools" / part, ignore=shutil.ignore_patterns("__pycache__"))
        cls.off_generator = off_root / GENERATOR.relative_to(ROOT)
        source = GENERATOR.read_bytes().decode("utf-8")
        cls.seam_sites = len(SEAM_ON.findall(source))
        cls.off_generator.write_bytes(SEAM_ON.sub(lambda _m: SEAM_OFF, source).encode("utf-8"))
        requests: list[tuple[str, Path, list[str]]] = [("default", GENERATOR, []), ("shape", GENERATOR, SHAPE), ("a", GENERATOR, ARM_A), ("b1", GENERATOR, ARM_B1),
                                                       ("b2", GENERATOR, ARM_B2), ("cuda-b2", GENERATOR, CUDA_B2), ("cuda-shape", GENERATOR, CUDA_SHAPE)]
        requests += [("off-default", cls.off_generator, []), ("off-b2", cls.off_generator, ARM_B2), ("off-cuda-b2", cls.off_generator, CUDA_B2)]
        requests += [(f"refuse-{n}", GENERATOR, extra) for n, extra in enumerate(REFUSALS.values())]
        requests += [(f"eol-{field}-{eol}", GENERATOR, build(suffix)) for field, build in EOL_FIELDS.items() for eol, suffix in EOL_SUFFIXES.items()]
        commands = []
        cls.out = {}
        for key, script, extra in requests:
            out = cls.tmp / f"{key}.job.ps1"
            cls.out[key] = out
            commands.append(["-File", str(script), "-SourceCommit", cls.head, "-BuildManifestSha256", "ab" * 32, "-ClipId", FIXTURE_IDS[0],
                             "-FixtureSha256", "cd" * 32, "-RepoRoot", str(cls.repo), "-OutFile", str(out), *extra])
        cls.proc = dict(zip([k for k, _s, _e in requests], run_pwsh_many(commands)))

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def job(self, key: str) -> str:
        proc = self.proc[key]
        self.assertEqual(proc.returncode, 0, f"{key}: {proc.stdout[-2000:]}{proc.stderr[-2000:]}")
        return self.out[key].read_text(encoding="utf-8")

    def test_the_helper_the_job_runs_is_the_one_b1_lifts_and_pins(self) -> None:
        """CORE-PARTITION-R10-B1-ENDPOINT-GAP-1 r3 (adversary 28934e80 A1): B1 lifts the helper from the generator's source by its first assignment and
        each function's definition, so a later rewrite of either (before or inside the splice) would reach the job and not B1 or its digest pin. The
        helper the generated job runs must tokenize as the lifted text does, through the generator's own line filter. The mutant, first: the lifted text
        with its poll rewritten, or a culture-ignorable character inside a string, must not match, so the comparison can fail. Every partition arm carries the
        same payload and launches it as emitted (adversary 03aa2d05 A1, A2): a job that rebinds it before the launch is refused."""
        jobs = {key: self.job(key) for key in ("a", "b1", "b2", "cuda-b2")}
        blobs = {key: re.findall(r"(?m)^\$CorePartitionHelperEncoded = '([A-Za-z0-9+/=]+)'$", text) for key, text in jobs.items()}
        self.assertEqual([len(found) for found in blobs.values()], [1] * len(jobs), "a job does not carry exactly one encoded helper")
        self.assertEqual(len({found[0] for found in blobs.values()}), 1, "the arms carry different helpers")
        for key, text in jobs.items():
            with self.subTest(job=key):
                self.assertEqual(helper_launch_faults(text), [])
                for planted in ("$CorePartitionHelperEncoded = 'x'", "$corepartitionhelperencoded += 'x'", "$cpPsi.Arguments = 'x'", "$cpPsi = $other",
                                # sol r3 (81a1c34c): a braced, a scoped and an aliased receiver, another letter case, a backtick inside the name
                                "${cpPsi}.Arguments = $other", "$script:cpPsi.Arguments = $other", "$launchInfo = $cpPsi",
                                "${CPPSI}.ARGUMENTS = $other", "${cp`Psi}.Arguments = $other"):
                    self.assertNotEqual(helper_launch_faults(text.replace(HELPER_LAUNCH, planted + "\n" + HELPER_LAUNCH)), [], planted)
        emitted = self.tmp / "emitted-helper.ps1"
        emitted.write_bytes(base64.b64decode(blobs["a"][0]).decode("utf-16-le").encode("utf-8"))
        script = self.tmp / "emitted-helper-check.ps1"
        script.write_text(EMITTED_HELPER_CHECK, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_EMITTED": str(emitted)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertGreater(got["tokens"], 1000, got)
        self.assertEqual([got["mutants"], got["accepted"], got["emitted"]], [5, 0, True], f"the job's helper is not the text B1 pins: {got}")

    def test_unset_arguments_emit_the_job_the_generator_emits_with_its_core_partition_seam_off(self) -> None:
        """r6 (BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1): the no-feature job comes from this tree's own generator, so an edit elsewhere in the
        generator or in a module it embeds moves both sides; only core-partition text that escapes the seam makes them differ."""
        self.assertEqual(self.seam_sites, 1, "the generator must carry exactly one $corePartitionEmit seam line")
        # Control: the copy differs from the generator under test by nothing a job without the arguments can see.
        for key in ("off-default", "default"):
            self.job(key)
        self.assertEqual(self.out["off-default"].read_bytes(), self.out["default"].read_bytes(), "the seam-off copy of the generator emitted a different default job")
        for off, plain in (("off-b2", "shape"), ("off-cuda-b2", "cuda-shape")):
            with self.subTest(job=off):
                for key in (off, plain):
                    self.job(key)
                self.assertEqual(self.out[off].read_bytes(), self.out[plain].read_bytes(),
                                 f"{off}: with the seam off, the core-partition arguments still changed the job (they reach it outside the seam)")
                self.assertNotEqual(self.job(off.removeprefix("off-")), self.job(plain), f"{off}: the seam is on in the generator under test")
        blob = re.search(r"(?m)^\$CorePartitionHelperEncoded = '([^']+)'", self.job("b2"))
        self.assertIsNotNone(blob, "the b2 job carries no encoded helper")
        for key in ("default", "shape", "cuda-shape"):
            with self.subTest(job=key):
                text = self.job(key)
                low = text.lower()
                self.assertEqual([t for t in CORE_PARTITION_TOKENS if t in low], [], f"{key}: a job without the core-partition arguments carries core-partition text")
                self.assertNotIn(blob.group(1)[:64], text, f"{key}: a job without the core-partition arguments carries the encoded helper")

    def test_every_refusal_is_typed(self) -> None:
        for n, code in enumerate(REFUSALS):
            with self.subTest(code=code.strip(), args=REFUSALS[code]):
                proc = self.proc[f"refuse-{n}"]
                self.assertNotEqual(proc.returncode, 0, "the generator accepted a bad core-partition combination")
                self.assertIn(code.strip() + " ", proc.stdout + proc.stderr)
                self.assertFalse(self.out[f"refuse-{n}"].exists(), "a refused generation wrote a job")

    def test_a_trailing_line_ending_on_any_mask_is_the_typed_format_refusal_not_a_converter_throw(self) -> None:
        for field in EOL_FIELDS:
            for eol in EOL_SUFFIXES:
                with self.subTest(field=field, eol=eol):
                    proc = self.proc[f"eol-{field}-{eol}"]
                    text = proc.stdout + proc.stderr
                    self.assertNotEqual(proc.returncode, 0, "the generator accepted a mask with a trailing line ending")
                    self.assertIn("CORE_PARTITION_MASK_FORMAT ", text)
                    self.assertIn(f"-{field} ", text)
                    self.assertFalse(self.out[f"eol-{field}-{eol}"].exists(), "a refused generation wrote a job")

    def test_the_regions_exist_only_with_telemetry_and_strip_back_to_the_plain_job(self) -> None:
        for key in ("default", "shape"):
            self.assertNotIn("BACHELOR-CORE-PARTITION-AB-1", self.job(key), key)
        plain = lf(self.job("shape"))
        for key in ("a", "b1", "b2"):
            with self.subTest(job=key):
                text = lf(self.job(key))
                # r14 (sol r13d B1): the fifth is the publication at the job's outer finally
                self.assertEqual((text.count(OPEN), text.count(CLOSE)), (5, 5), "five bracketed regions: before, finally, scalars, summary lines, outer finally")
                self.assertEqual(strip_regions(text), plain, "outside its regions (and the try/finally wrapper) the job must be the job without telemetry")

    def test_only_the_measured_launch_is_wrapped_and_the_masks_are_literal(self) -> None:
        text = lf(self.job("b2"))
        launch = text.index("Write-JobTrace 'step smoke-launch start (app launch + load + playback)'\ntry {\ntry {\n")
        before = text.rfind(CLOSE + "\n", 0, launch)
        self.assertEqual(before + len(CLOSE) + 1, launch, "the start region ends right before the measured launch")
        self.assertIn("} finally {\n" + OPEN + "\n", text[launch:launch + 1200])
        self.assertEqual(text.count("-EncodedCommand $CorePartitionHelperEncoded"), 1)
        for line in ("$CorePartitionBenchMask = [int64]4095\n", "$CorePartitionLoadMask = [int64]1044480\n", "$CorePartitionLoadThreads = 8\n",
                     "$CorePartitionHelperMask = [int64]1044480\n", "$CorePartitionHelperAffinity = [int64]1044480\n"):
            self.assertIn(line, text)
        a = lf(self.job("a"))
        for line in ("$CorePartitionBenchMask = [int64]0\n", "$CorePartitionLoadMask = [int64]0\n", "$CorePartitionLoadThreads = 0\n", "$CorePartitionHelperAffinity = [int64]1044480\n"):
            self.assertIn(line, a)
        # The success summary carries every scalar, right after its cpuFrames line.
        block = "    cpuFrames = $gpuSummary.cpuFrames\n    " + OPEN + "\n" + "".join(f"    {n} = $corePartitionScalars['{n}']\n" for n in SCALAR_NAMES) + "    " + CLOSE + "\n"
        self.assertIn(block, text)
        self.assertIn("Get-CorePartitionScalars $corePartitionHelperRecord $corePartitionFeedSummary", text)

    def test_the_feed_window_opens_after_the_helper_is_ready_not_before_it_starts(self) -> None:
        """Dot B1: a helper that takes seconds to become ready must not leak its startup rows (here 10 W) into the measured window (50 W)."""
        job = self.out["a"]
        self.job("a")
        feed = self.tmp / "ready-delay-feed.csv"
        feed.write_text("26.10.2026,00:59:59,x,20.0,5.0,No,No\n", encoding="utf-8")
        work = self.tmp / "ready-delay-work"
        work.mkdir()
        driver = self.tmp / "ready-delay-driver.ps1"
        driver.write_text(READINESS_DRIVER, encoding="ascii")
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_JOB": str(job), "CP_OPEN": OPEN, "CP_CLOSE": CLOSE, "CP_FAKE_HELPER": FAKE_HELPER,
                                                           "CP_WORK": str(work), "HEAVY_SLOT_FEED": str(feed)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(got["helperReady"], got)
        self.assertGreaterEqual(got["startLength"], got["readyLength"], "the feed window opened before the helper was ready")
        self.assertEqual(got["rows"], 3, got)
        self.assertEqual(got["wattsMean"], 50.0, "the window mean includes the helper's startup rows")
        self.assertEqual(got["tempAtStart"], 30.0, "the start temperature is the newest row before the measured launch")
        self.assertTrue(got["launchUtcAfterReady"], "the measured-launch timestamp must be taken after the ready wait")
        self.assertTrue(got["launchFileCarriesTheMeasuredLaunch"], "the helper is handed the measured-launch instant it binds the app by")

    def test_the_helper_binds_only_an_app_started_after_it_not_a_same_path_process_already_running(self) -> None:
        """Dot improvement: affinity and load evidence must come from the measured app, not from any process at the same exe path."""
        m = re.search(r"(?m)^\$CorePartitionHelperEncoded = '([A-Za-z0-9+/=]+)'$", self.job("a"))
        self.assertIsNotNone(m)
        work = self.tmp / "identity-work"
        work.mkdir()
        driver = self.tmp / "identity-driver.ps1"
        driver.write_text(IDENTITY_DRIVER, encoding="ascii")
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_DIR": str(work), "CP_ENCODED": m.group(1)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(len({got["prePid"], got["midPid"], got["postPid"]}), 3)
        why = "the helper never classed the measured launch as an instance" if got["seen"] is None else "the helper bound a same-path process that started before the measured launch"
        self.assertEqual(got["seen"], got["postPid"], f"{why}: {got}")
        self.assertEqual(got["instances"], [got["postPid"]], got)

    def test_a_short_same_exe_probe_after_the_launch_is_not_the_measured_apps_evidence(self) -> None:
        """sol r4 A2: the probe is bound first (it starts after the launch instant), but its samples and load seconds must not be the app's."""
        m = re.search(r"(?m)^\$CorePartitionHelperEncoded = '([A-Za-z0-9+/=]+)'$", self.job("a"))
        self.assertIsNotNone(m)
        work = self.tmp / "probe-work"
        work.mkdir()
        driver = self.tmp / "probe-driver.ps1"
        driver.write_text(PROBE_DRIVER, encoding="ascii")
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_DIR": str(work), "CP_ENCODED": m.group(1)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(got["instances"], [got["probePid"], got["measuredPid"]], f"the driver did not reproduce the probe-then-app shape: {got}")
        self.assertEqual(got["app"], got["measuredPid"], got)
        self.assertEqual(got["sessions"], 2, got)
        life = got["measuredLifeSec"]
        self.assertGreater(got["loadSec"], 0, got)
        self.assertGreater(got["loadBytes"], 0, got)
        self.assertLessEqual(got["loadSec"], life + 1.5, f"the probe's load seconds were counted as the measured app's: {got}")
        self.assertLessEqual(got["appSamples"], life + 1.5, f"the probe's samples were counted as app samples: {got}")

    def test_an_unrelated_same_path_process_started_after_the_launch_never_supplies_the_measured_apps_evidence(self) -> None:
        """sol r4 CP-02 (= adversary A1): the helper binds the pid the job hands over, records the other instance beside it, and the scalars refuse."""
        m = re.search(r"(?m)^\$CorePartitionHelperEncoded = '([A-Za-z0-9+/=]+)'$", self.job("a"))
        self.assertIsNotNone(m)
        work = self.tmp / "same-path-work"
        work.mkdir()
        driver = self.tmp / "same-path-driver.ps1"
        driver.write_text(LIFT + SAME_PATH_DRIVER, encoding="ascii")
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_DIR": str(work), "CP_ENCODED": m.group(1), "CP_GEN": str(GENERATOR)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        why = "the helper never classed the measured launch as an instance" if got["app"] is None else "the helper bound another same-path instance as the measured app"
        self.assertEqual(got["app"], got["measuredPid"], f"{why}: {got}")
        self.assertEqual(got["recordedMeasuredPid"], got["measuredPid"], got)
        self.assertEqual(sorted(got["instances"]), sorted([got["otherPid"], got["measuredPid"]]), f"the concurrent instance is not on the record: {got}")
        self.assertEqual(got["others"], [got["prePid"]], f"adversary r5 A1: a same-path process alive from before the launch is not on the record: {got}")
        self.assertEqual(got["appSamples"], 0, f"a sample of another instance was tagged as the app's: {got}")
        self.assertFalse(got["bench"], f"a concurrent same-path instance's affinity was accepted: {got}")
        self.assertIsNone(got["observed"], got)
        self.assertIn("appAffinityObserved=same-path-instance-overlap", got["why"])

    def test_the_job_hands_the_measured_pid_to_the_helper_before_the_stop_file(self) -> None:
        """sol r4 CP-02 / CP-05 wiring: the runner's pid reaches the helper first, and the scalar line carries the pid and the publish reason."""
        for key in ("a", "b1", "b2", "cuda-b2"):
            with self.subTest(job=key):
                text = lf(self.job(key))
                self.assertIn("$cpPsi.Environment['MLV_CP_MEASURED'] = $corePartitionMeasuredFile\n", text)
                self.assertIn("([IO.File]::ReadAllText($resultPath) | ConvertFrom-Json).process", text)
                measured = text.index("Publish-AttrCudaText -Path $corePartitionMeasuredFile")
                self.assertLess(measured, text.index("Publish-AttrCudaText -Path $corePartitionStopFile"), "the measured pid must reach the helper before it stops")
                # r8 A1: and the job's own wall/monotonic clock gap; r3 (adversary f5182886 A1): and the runner's monotonic launch..end
                self.assertIn("$corePartitionHelperWhy $corePartitionHelperNotReady $corePartitionMeasuredPid $corePartitionPublishWhy $corePartitionMeasuredStartTicks $corePartitionMeasuredEndTicks $corePartitionJobClockSkewMs $corePartitionMeasuredExitTicks $corePartitionMeasuredRunnerElapsedMonoMs\n", text)
                self.assertIn("ConvertTo-CorePartitionUtcTicks $cpRunnerProcess.startedAtUtc", text)
                for fn in ("function Test-CorePartitionMeasuredApp", "function Get-CorePartitionFeedHandleInfo", "function ConvertTo-CorePartitionUtcTicks", "function Get-CorePartitionClockSkewMs",
                           "function Test-CorePartitionReadyMarker", "function Get-CorePartitionReadyToken", "function Get-CorePartitionMonoMs"):
                    self.assertIn(fn, text)

    def test_the_helpers_output_files_are_created_never_truncated(self) -> None:
        """Adversary A5: a planted hard link at the helper's ready / record name must be refused, not truncated through."""
        m = re.search(r"(?m)^\$CorePartitionHelperEncoded = '([A-Za-z0-9+/=]+)'$", self.job("a"))
        self.assertIsNotNone(m)
        src = base64.b64decode(m.group(1)).decode("utf-16-le")
        self.assertNotIn("WriteAllText(", src, "the helper still truncating-writes a file by name")
        work = self.tmp / "newfile-work"
        work.mkdir()
        driver = self.tmp / "newfile-driver.ps1"
        driver.write_text(NEWFILE_DRIVER, encoding="ascii")
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_DIR": str(work), "CP_ENCODED": m.group(1)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(got["threw"], "CreateNew must refuse a name that already exists (a hard link to something else)")
        self.assertEqual(got["original"], "original-bytes", "the file behind the planted link was changed")
        self.assertEqual(got["fresh"], "ok")

    def test_the_helper_vouches_for_its_record_by_exit_code_and_an_hmac_under_the_jobs_key(self) -> None:
        """sol r6 CP-06, the real helper: a clean run exits 0 with a record whose HMAC verifies under the key it was handed (and no other), and
        the key itself is never in the record; a planted record name makes its CreateNew refuse and it exits non-zero."""
        m = re.search(r"(?m)^\$CorePartitionHelperEncoded = '([A-Za-z0-9+/=]+)'$", self.job("a"))
        self.assertIsNotNone(m)
        work = self.tmp / "exit-work"
        work.mkdir()
        driver = self.tmp / "exit-driver.ps1"
        driver.write_text(LIFT + EXIT_DRIVER, encoding="ascii")
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_DIR": str(work), "CP_ENCODED": m.group(1), "CP_GEN": str(GENERATOR)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(got["clean"]["exit"], 0, got)
        self.assertTrue(got["clean"]["macFile"], got)
        self.assertEqual(got["clean"]["mac"], [True, False], got)
        self.assertFalse(got["clean"]["nonceInRecord"], "the job's key must never be written into the record")
        self.assertNotEqual(got["planted"]["exit"], 0, f"a helper whose record write was refused exited 0: {got}")
        self.assertFalse(got["planted"]["macFile"], got)

    def test_the_real_helpers_ready_marker_is_bound_to_the_jobs_key_and_its_pid_and_its_record_carries_its_clock_gap(self) -> None:
        """r8 A4: the marker verifies under the key the helper was handed and its own pid, and not under another key or pid. r8 A1: the record
        carries clockSkewMaxMs, its largest gap between wall-clock and monotonic elapsed time (a steady clock here: well under the 1000 ms tolerance)."""
        m = re.search(r"(?m)^\$CorePartitionHelperEncoded = '([A-Za-z0-9+/=]+)'$", self.job("a"))
        self.assertIsNotNone(m)
        work = self.tmp / "ready-token-work"
        work.mkdir()
        driver = self.tmp / "ready-token-driver.ps1"
        driver.write_text(LIFT + EXIT_DRIVER, encoding="ascii")
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_DIR": str(work), "CP_ENCODED": m.group(1), "CP_GEN": str(GENERATOR)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        clean = json.loads(proc.stdout.strip().splitlines()[-1])["clean"]
        self.assertEqual(clean["exit"], 0, clean)
        self.assertEqual(clean["ready"], [None, "ready-marker-foreign", "ready-marker-foreign"], clean)
        self.assertIsInstance(clean["skew"], (int, float), f"the helper's record carries no clock gap: {clean}")
        self.assertGreaterEqual(clean["skew"], 0)
        self.assertLess(clean["skew"], 1000, clean)

    def test_a_helper_that_never_started_or_whose_ready_marker_is_not_its_own_publishes_no_package_feed_value(self) -> None:
        """r8 A3 (adversary r7 6fac125a A3): Process.Start throws, so there is no helper: before r8 the not-ready guard needed a helper object and
        a fresh feed row was published beside helper-not-started. r8 A4 (6fac125a A4): a directory at the ready path passed Test-Path; a file with
        another key's HMAC, the pre-r8 'ready' text or no text is not this helper's marker either. Each is not-ready with a typed reason, and
        neither core-partition.json nor the summary carries a package-feed value. The right marker (control) still publishes the window."""
        self.job("a")
        work = self.tmp / "marker-work"
        work.mkdir()
        driver = self.tmp / "marker-driver.ps1"
        driver.write_text(LIFT + MARKER_DRIVER, encoding="ascii")
        modes = ["start-throws", "directory", "foreign-key", "pre-r8-text", "empty", "good", "good-rebound", "good-rebound-publish-throws"]
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_JOB": str(self.out["a"]), "CP_OPEN": OPEN, "CP_CLOSE": CLOSE, "CP_FAKE_HELPER": MARKER_HELPER,
                                                           "CP_WORK": str(work), "CP_MODES": ",".join(modes), "CP_GEN": str(GENERATOR)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        expect = {
            "start-throws": ("helper-start-failed", None),
            "directory": ("helper-not-ready-at-launch+ready-marker-not-a-file", "ready-marker-not-a-file"),
            "foreign-key": ("helper-not-ready-at-launch+ready-marker-foreign", "ready-marker-foreign"),
            "pre-r8-text": ("helper-not-ready-at-launch+ready-marker-foreign", "ready-marker-foreign"),
            "empty": ("helper-not-ready-at-launch+ready-marker-empty", "ready-marker-empty"),
        }
        for mode, (why, ready_why) in expect.items():
            with self.subTest(mode=mode):
                c = got[mode]
                self.assertNotIn("threw", c, c)
                self.assertFalse(c["ready"], c)
                self.assertTrue(c["notReady"], f"a helper that was not ready at the measured launch kept the feed open: {c}")
                self.assertTrue(c["publishedNotReady"], c)
                self.assertTrue(c["helperWhy"].startswith(why), c)
                if ready_why:
                    self.assertEqual(c["readyWhy"], ready_why, c)
                self.assertEqual(c["published"][:3], [None, None, None], f"core-partition.json published package-feed values: {c}")
                self.assertTrue(c["published"][3].startswith("helper-not-ready-at-launch"), c)
                self.assertEqual(c["pkg"], [None] * 4, f"the summary published package-feed values: {c}")
                self.assertIn("pkgWattsMean=helper-not-ready-at-launch", c["why"])
                self.assertIs(c["topo"], False, c)
        self.assertFalse(got["start-throws"]["started"], got["start-throws"])
        self.assertTrue(any(e.startswith("helper-start: ") for e in got["start-throws"]["errors"]), got["start-throws"])
        good = got["good"]
        self.assertNotIn("threw", good, good)
        self.assertEqual([good["ready"], good["notReady"], good["readyWhy"]], [True, False, ""], good)
        self.assertEqual(good["published"][:3], [1, 45.0, 70.0], f"the right marker no longer opens the feed: {good}")
        # r13c (Dot 6456731376 d): the good control publishes core-partition.json exactly once
        self.assertEqual([good["saveCalls"], len(good["saves"])], [1, 1], good)
        self.assertEqual(good["saves"][0][:4], [1, 45.0, 70.0, ""], good)
        # r13b (adversary r13b e02b23e3 A1): the same good run whose metrics read a different run-log text than the start verdict: on e02b23e3
        # core-partition.json kept rows 1 / 45 W / 70 C with startWhy null; now it is published again refused, as the summary is
        rebound = got["good-rebound"]
        self.assertNotIn("threw", rebound, rebound)
        self.assertEqual(rebound["published"], [None, None, None, "run-log-snapshot-mismatch"], rebound)
        self.assertEqual(rebound["startWhy"], "run-log-snapshot-mismatch", rebound)
        self.assertEqual(rebound["pkg"], [None] * 4, rebound)
        # r13c (Dot 6456731376 a/b): each publication captured by value. r14 (sol r13d B1): the snapshot comparison comes before the one
        # publication, so the good window is never on disk first: one publication, run-log-snapshot-mismatch on every window field and as startWhy
        # (on 29375694 there were two, the first the unrefused window).
        self.assertEqual([rebound["saveCalls"], len(rebound["saves"])], [1, 1], f"core-partition.json was published before the snapshot comparison: {rebound}")
        self.assertEqual(rebound["saves"][0][:4], [None, None, None, "run-log-snapshot-mismatch"], rebound)
        self.assertEqual(rebound["saves"][0][4], ["run-log-snapshot-mismatch"] * 6, rebound)
        self.assertEqual(rebound["publishWhy"], "", rebound)
        self.assertEqual(rebound["onDisk"], [True, "run-log-snapshot-mismatch"], rebound)
        self.assertEqual(good["onDisk"], [True, ""], good)
        # r13d (Dot 6458932346): a published run writes no unpublished status
        self.assertIsNone(good["status"], good)
        self.assertIsNone(rebound["status"], rebound)
        # r13c (Dot 6456731376 c) / adversary r13c (a8c04609) A3: the publication fails on all three tries (250 ms apart): the summary is refused
        # core-partition-json-unpublished, the three errors are recorded, and no package-feed value stands.
        failed = got["good-rebound-publish-throws"]
        self.assertNotIn("threw", failed, failed)
        self.assertEqual([failed["saveCalls"], len(failed["saves"])], [3, 0], failed)
        self.assertEqual(failed["publishWhy"], "core-partition-json-unpublished", failed)
        self.assertEqual(failed["errors"].count("publish: save-json-refused-by-test"), 3, failed)
        self.assertEqual(failed["pkg"], [None] * 4, failed)
        self.assertIn("pkgWattsMean=run-log-snapshot-mismatch", failed["why"], failed)
        self.assertIn("core-partition-json-unpublished", failed["why"], failed)
        # r13d (Dot 6459551437): nothing is removed by pathname; r14: nothing was published, so nothing stands on disk, and the typed status
        # (Dot 6458932346, the durable late-error channel) refuses it core-partition-json-unpublished and carries the three errors
        self.assertEqual(failed["onDisk"], [False, None], failed)
        st = failed["status"]
        self.assertIsNotNone(st, f"the publication failure left no durable status: {failed}")
        self.assertEqual([st["schema"], st["why"], st["stage"], st["staleRecordOnDisk"], st["startWhy"]],
                         ["mlv-app/core-partition-unpublished/v1", "core-partition-json-unpublished", "publish", False, "run-log-snapshot-mismatch"], st)
        self.assertEqual(st["errors"].count("publish: save-json-refused-by-test"), 3, st)

    def terminal_cases(self) -> dict:
        """TERMINAL_DRIVER's per-terminal results for job "a", run once per class."""
        cls = type(self)
        if getattr(cls, "_terminals", None) is None:
            self.job("a")
            work = self.tmp / "terminal-work"
            work.mkdir()
            driver = self.tmp / "terminal-driver.ps1"
            driver.write_text(TERMINAL_DRIVER, encoding="ascii")
            proc = run_pwsh(["-File", str(driver)], env_extra={"CP_JOB": str(self.out["a"]), "CP_OPEN": OPEN, "CP_CLOSE": CLOSE, "CP_FAKE_HELPER": MARKER_HELPER,
                                                               "CP_WORK": str(work), "CP_HEAD": TERMINAL_CHILD_HEAD, "CP_SETUP": TERMINAL_CHILD_SETUP,
                                                               "CP_TERMINALS": json.dumps(TERMINALS)})
            self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
            cls._terminals = json.loads(proc.stdout.strip().splitlines()[-1])
        return cls._terminals

    def test_r14_b1_every_terminal_publishes_core_partition_json_once_after_the_snapshot_comparison(self) -> None:
        """sol r13d B1 (= r13d OPEN A1, CORE-PARTITION-SINGLE-PUBLICATION-AFTER-SNAPSHOT-1): on 29375694 core-partition.json was published in the
        smoke launch's finally, before the job's later read of the run log, and only the success path compared the two. A failure terminal after
        that read (PRESENTMON_UNAVAILABLE exit 23, sol's reproduction), an early refusal before it (SMOKE_LOG_UNAVAILABLE exit 16) and an uncaught
        throw after it each left log A's unrefused window on disk (rows 1, startWhy null); a mismatched success published it unrefused first, then
        again refused. Now each publishes once, after the comparison, refused: run-log-snapshot-mismatch, or run-log-snapshot-unconfirmed when the
        job never made the later read. The terminal's own exit code is kept."""
        got = self.terminal_cases()
        expect = {"presentmon-unavailable": (23, "run-log-snapshot-mismatch"), "smoke-log-unavailable": (16, "run-log-snapshot-unconfirmed"),
                  "mid-run-throw": (1, "run-log-snapshot-mismatch"), "success-mismatch": (0, "run-log-snapshot-mismatch")}
        for name, (rc, why) in expect.items():
            with self.subTest(terminal=name):
                c = got[name]
                self.assertEqual(c["rc"], rc, c)
                self.assertIsNotNone(c["onDisk"], f"the terminal published no core-partition.json: {c}")
                self.assertEqual([c["onDisk"]["rows"], c["onDisk"]["watts"], c["onDisk"]["startWhy"], c["onDisk"]["wattsWhy"]], [None, None, why, why],
                                 f"core-partition.json kept a window measured on another run-log snapshot: {c}")
                self.assertTrue(c["onDisk"]["helper"], c)
                self.assertEqual(c["saves"], [[None, why]], f"core-partition.json was published before the snapshot comparison, or more than once: {c}")
                self.assertIsNone(c["status"], c)
        # control: a success whose later read is the same snapshot publishes the window as before, once, and the outer finally adds nothing
        ok = got["success-match"]
        self.assertEqual(ok["rc"], 0, ok)
        self.assertEqual([ok["onDisk"]["rows"], ok["onDisk"]["watts"], ok["onDisk"]["startWhy"]], [1, 45.0, ""], ok)
        self.assertEqual(ok["saves"], [[1, ""]], ok)
        self.assertIn("PUBLISHWHY=", ok["stdout"], ok)
        self.assertIsNone(ok["status"], ok)

    def test_r14_item2_a_failed_status_write_refuses_the_summary(self) -> None:
        """Dot pr-696 df08bde: when the core-partition-unpublished.json write itself failed (G 6133 / 6165 on 29375694) the only record of the
        refusal was in memory and the success summary still exited 0. Now the success path ends CORE_PARTITION_UNRECORDED (exit 32, a refusal
        summary.json); a failure terminal keeps its own non-zero exit and names CORE_PARTITION_UNRECORDED on the result stream. Control: a
        writable status slot leaves the success standing, refused in its flags, with the three publication errors durable beside it."""
        got = self.terminal_cases()
        red = got["success-unrecorded"]
        self.assertEqual(red["rc"], 32, f"a run with no durable core-partition record was not refused: {red}")
        self.assertTrue(any(ln.startswith("RESULT=CORE_PARTITION_UNRECORDED REASON=core-partition-json-unpublished+unpublished-status-unwritten ARTIFACTS=") for ln in red["stdout"]), red)
        self.assertEqual(red["summary"], {"result": "CORE_PARTITION_UNRECORDED", "reason": "core-partition-json-unpublished+unpublished-status-unwritten"}, red)
        self.assertEqual([red["onDisk"], red["status"], red["saves"]], [None, None, []], red)
        term = got["terminal-unrecorded"]
        self.assertEqual(term["rc"], 23, term)
        self.assertTrue(any(ln.startswith("CORE_PARTITION_UNRECORDED REASON=core-partition-json-unpublished+unpublished-status-unwritten") for ln in term["stdout"]), term)
        control = got["success-status-written"]
        self.assertEqual(control["rc"], 0, control)
        self.assertIn("PUBLISHWHY=core-partition-json-unpublished", control["stdout"], control)
        self.assertIsNone(control["onDisk"], control)
        st = control["status"]
        self.assertIsNotNone(st, control)
        self.assertEqual([st["stage"], st["why"], st["staleRecordOnDisk"]], ["publish", "core-partition-json-unpublished", False], st)
        self.assertEqual(st["errors"].count("publish: save-json-refused-by-test"), 3, st)

    def real_publisher_cases(self) -> dict:
        """REAL_PUBLISHER_DRIVER's per-case results for job "a": the job's own Save-Json and Publish-AttrCudaText, not the stubs, run once per class."""
        cls = type(self)
        if getattr(cls, "_real_publisher", None) is None:
            self.job("a")
            work = Path(tempfile.mkdtemp(prefix="real-publisher-work-", dir=self.tmp))
            driver = self.tmp / "real-publisher-driver.ps1"
            driver.write_text(REAL_PUBLISHER_DRIVER, encoding="ascii")
            proc = run_pwsh(["-File", str(driver)], env_extra={"CP_JOB": str(self.out["a"]), "CP_OPEN": OPEN, "CP_CLOSE": CLOSE, "CP_FAKE_HELPER": MARKER_HELPER,
                                                               "CP_WORK": str(work), "CP_HEAD": REAL_PUBLISHER_CHILD_HEAD, "CP_SETUP": TERMINAL_CHILD_SETUP,
                                                               "CP_TERMINALS": json.dumps(REAL_TERMINALS), "CP_STALE": OCCUPY_STALE_RECORD,
                                                               "CP_KEPT_STUBS": ",".join(REAL_PUBLISHER_KEPT_STUBS), "CP_REQUIRED": ",".join(REAL_PUBLISHER_REQUIRED)})
            self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
            cls._real_publisher = json.loads(proc.stdout.strip().splitlines()[-1])
        return cls._real_publisher

    def test_real_publisher_is_the_jobs_own_code_not_a_stub(self) -> None:
        """The stubbed terminal children replace Save-Json and Publish-AttrCudaText; this one's functions are lifted from the generated job by AST.
        Guard the lift itself: the real slot check must be among them (a stub-free child that silently lost it would pass every case below)."""
        got = self.real_publisher_cases()
        for name in REAL_PUBLISHER_REQUIRED:
            self.assertIn(name, got["__lifted__"], got["__lifted__"])
        self.assertNotIn("function Publish-AttrCudaText { param([string]$Path, [string]$Value) [IO.File]::WriteAllText", REAL_PUBLISHER_CHILD_HEAD)
        self.assertNotIn("function Save-Json", REAL_PUBLISHER_CHILD_HEAD)
        job = lf(self.job("a"))
        self.assertIn("function Save-Json($Object, [string]$Path) {\n    # Artifact writes go through the slot-checked helper", job)
        self.assertIn("function Publish-AttrCudaText {", job)

    def test_real_publisher_success_writes_core_partition_json_through_the_real_slot(self) -> None:
        """Control: nothing occupied -> the real Save-Json -> Publish-AttrCudaText writes core-partition.json (a plain file) with the window the stubbed
        control publishes, writes no unpublished status, and the job exits as the success terminal does (0). The status name occupied by a directory
        changes nothing, because a published record never touches it."""
        got = self.real_publisher_cases()
        for name in ("real-success", "real-status-occupied"):
            with self.subTest(case=name):
                c = got[name]
                self.assertEqual(c["rc"], 0, c)
                self.assertIsNotNone(c["onDisk"], f"the real publisher left no core-partition.json: {c}")
                self.assertEqual([c["onDisk"]["rows"], c["onDisk"]["watts"], c["onDisk"]["startWhy"]], [1, 45.0, ""], c)
                self.assertTrue(c["onDisk"]["helper"], c)
                self.assertIn("PUBLISHWHY=", c["stdout"], c)
                self.assertIsNone(c["status"], c)
                self.assertIsNone(c["summary"], c)
                self.assertFalse([n for n in c["names"] if re.search(r"(?i)tmp|partial|\.new$|\.part$", n)], c["names"])
        occupied = got["real-status-occupied"]["occupied"]["core-partition-unpublished.json"]
        self.assertEqual([occupied["exists"], occupied["isDir"], occupied["entries"]], [True, True, 0], "the real publisher wrote into the occupied status name")

    def test_real_publisher_refuses_an_occupied_record_slot_and_records_why(self) -> None:
        """Only the record name occupied by a directory: the real slot check throws ATTRCUDA_SLOT_OCCUPIED on each of the three tries, writes nothing
        into the directory, and the real status write (the second real publish) lands core-partition-unpublished.json with the three real errors. The
        directory is not a record claiming success: no core-partition.json file exists, so the status says staleRecordOnDisk false."""
        c = self.real_publisher_cases()["real-record-occupied"]
        self.assertEqual(c["rc"], 0, c)
        self.assertIsNone(c["onDisk"], f"a core-partition.json file claims success although its slot was refused: {c}")
        self.assertIn("PUBLISHWHY=core-partition-json-unpublished", c["stdout"], c)
        st = c["status"]
        self.assertIsNotNone(st, f"the refused record left no status through the real publisher: {c}")
        self.assertEqual([st["schema"], st["stage"], st["why"], st["staleRecordOnDisk"]],
                         ["mlv-app/core-partition-unpublished/v1", "publish", "core-partition-json-unpublished", False], st)
        slot = [e for e in st["errors"] if e.startswith("publish: ATTRCUDA_SLOT_OCCUPIED ")]
        self.assertEqual(len(slot), 3, st)
        self.assertFalse([e for e in st["errors"] if "save-json-refused-by-test" in e], st)
        record = c["occupied"]["core-partition.json"]
        self.assertEqual([record["exists"], record["isDir"], record["entries"]], [True, True, 0], "the real publisher wrote into the occupied record slot")
        self.assertFalse([n for n in c["names"] if re.search(r"(?i)tmp|partial|\.new$|\.part$", n)], c["names"])

    def test_real_publisher_unrecorded_run_exits_32_and_leaves_no_record_claiming_success(self) -> None:
        """Both names occupied by directories: the real record write and the real status write both refuse -> the success terminal ends
        CORE_PARTITION_UNRECORDED (exit 32, a refusal summary.json written through the real publisher), and a failure terminal keeps its own exit (23)
        and names CORE_PARTITION_UNRECORDED on the result stream. Neither core-partition.json nor core-partition-unpublished.json exists as a file."""
        got = self.real_publisher_cases()
        red = got["real-both-occupied"]
        self.assertEqual(red["rc"], 32, f"a run whose real record and status writes both refused was not refused: {red}")
        self.assertTrue(any(ln.startswith("RESULT=CORE_PARTITION_UNRECORDED REASON=core-partition-json-unpublished+unpublished-status-unwritten ARTIFACTS=") for ln in red["stdout"]), red)
        self.assertEqual(red["summary"], {"result": "CORE_PARTITION_UNRECORDED", "reason": "core-partition-json-unpublished+unpublished-status-unwritten"}, red)
        self.assertNotIn("PUBLISHWHY=", "\n".join(red["stdout"]), red)
        term = got["real-both-occupied-terminal"]
        self.assertEqual(term["rc"], 23, term)
        self.assertTrue(any(ln.startswith("CORE_PARTITION_UNRECORDED REASON=core-partition-json-unpublished+unpublished-status-unwritten") for ln in term["stdout"]), term)
        self.assertIsNone(term["summary"], term)
        for name, c in (("success", red), ("failure-terminal", term)):
            with self.subTest(terminal=name):
                self.assertEqual([c["onDisk"], c["status"]], [None, None], c)
                for slot in ("core-partition.json", "core-partition-unpublished.json"):
                    occ = c["occupied"][slot]
                    self.assertEqual([occ["exists"], occ["isDir"], occ["entries"]], [True, True, 0], f"{slot}: the real publisher wrote into the occupied slot: {c}")
                self.assertFalse([n for n in c["names"] if re.search(r"(?i)tmp|partial|\.new$|\.part$", n)], c["names"])

    def test_real_publisher_will_not_replace_a_stale_record_held_by_a_second_name(self) -> None:
        """A stale core-partition.json of an earlier run has a second hard link: the real slot check refuses to remove one of two names
        (ATTRCUDA_SLOT_OCCUPIED_MULTI_LINK, through Get-AttrCudaFileId), so the stale record stays byte for byte, and the real status says so:
        staleRecordOnDisk true, never a silent success over it."""
        c = self.real_publisher_cases()["real-stale-multi-link"]
        self.assertEqual(c["rc"], 0, c)
        st = c["status"]
        self.assertIsNotNone(st, c)
        self.assertEqual([st["why"], st["stage"], st["staleRecordOnDisk"]], ["core-partition-json-unpublished", "publish", True], st)
        self.assertEqual(len([e for e in st["errors"] if e.startswith("publish: ATTRCUDA_SLOT_OCCUPIED_MULTI_LINK ")]), 3, st)
        self.assertEqual(c["occupied"]["core-partition.json"]["text"], OCCUPY_STALE_RECORD, "the real publisher wrote through, or replaced, the stale record")

    def test_the_jobs_key_reaches_only_the_helper(self) -> None:
        """sol r6 CP-06: the per-job key is drawn at run time, handed to the helper by environment (never the command line), never traced or
        published, and the job checks the record with it, the helper's exit code and the launch pid."""
        for key in ("a", "b1", "b2", "cuda-b2"):
            with self.subTest(job=key):
                text = lf(self.job(key))
                uses = [ln.strip() for ln in text.splitlines() if "$corePartitionHelperNonce" in ln]
                self.assertEqual(len(uses), 4, uses)
                self.assertTrue(uses[0].startswith("$corePartitionHelperNonce = "), uses)
                self.assertIn("$cpKeyBytes", uses[0])
                self.assertIn("RandomNumberGenerator]::Create()", text)
                self.assertEqual(uses[1], "$cpPsi.Environment['MLV_CP_NONCE'] = $corePartitionHelperNonce")
                # r8 A4: the ready marker the job accepts is derived from the key (an HMAC), never the key itself
                self.assertEqual(uses[2], "$cpReadyToken = Get-CorePartitionReadyToken $corePartitionHelperNonce $corePartitionHelper.Id")
                self.assertIn("Test-CorePartitionHelperRecord ", uses[3])
                self.assertIn("$corePartitionHelperExit", uses[3])
                self.assertFalse([ln for ln in uses if "Write-JobTrace" in ln or "Save-Json" in ln], uses)
                self.assertIn("$corePartitionHelperExit = $corePartitionHelper.ExitCode", text)

    def test_the_jobs_and_the_encoded_helper_parse(self) -> None:
        files = [self.out[k] for k in ("a", "b1", "b2", "cuda-b2") if self.job(k)]
        helpers = []
        for f in files:
            m = re.search(r"(?m)^\$CorePartitionHelperEncoded = '([A-Za-z0-9+/=]+)'$", f.read_text(encoding="utf-8"))
            self.assertIsNotNone(m, f.name)
            src = base64.b64decode(m.group(1)).decode("utf-16-le")
            for name in ("function Get-CorePartitionTopology", "function Test-CorePartitionMaskClass", "function Format-CorePartitionMask", "MlvCorePartitionLoad",
                         "ReadCategory()", "'Parking Status'", "MLV_CP_DEADLINE_MS", "$cw.ElapsedMilliseconds -ge $deadline"):
                self.assertIn(name, src, f.name)
            self.assertLess(len(m.group(1)), 32000)
            h = self.tmp / (f.stem + ".helper.ps1")
            h.write_text(src, encoding="utf-8")
            helpers.append(h)
        script = ("foreach ($f in ($env:CP_PARSE -split '\\|')) { $t=$null;$e=$null;"
                  "[void][System.Management.Automation.Language.Parser]::ParseFile($f,[ref]$t,[ref]$e);Write-Output ((Split-Path $f -Leaf) + '|' + $e.Count) }")
        proc = run_pwsh(["-Command", script], env_extra={"CP_PARSE": "|".join(str(p) for p in [*files, *helpers])})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        counts = dict(line.rsplit("|", 1) for line in proc.stdout.splitlines() if "|" in line)
        self.assertEqual(len(counts), len(files) + len(helpers))
        for name, count in counts.items():
            self.assertEqual(count.strip(), "0", f"{name} has parse errors")

    def test_a_stop_before_the_helper_observed_the_measured_apps_exit_refuses_its_coverage(self) -> None:
        """r9 Dot 1 (= adversary r8 aeacec83 A1), the real helper: a stop file written while the measured app still runs ends the helper's watch
        before the runner's exit, so its genuinely authenticated record does not cover the window: refused with coverage-stop-before-runner-exit
        and bench acceptance is false. Control: the stop written after a pass that began after the app's exit still finds the exit observed.
        CORE-PARTITION-HELPER-STOPFILE-OBSERVE-FLAKE-1 (hosted sightings: PR 705 5c638a98 run 40861273862 shard 4/8; PR 722): the steps are ordered
        by the helper's own passes (COVERAGE_HOLD_HOOK), never by sleeps. A stop that lands in a pass which polled the app alive before it exited
        (a slow hosted pass straddling the exit) is the same refusal as an early stop, pinned as its own negative case, never an accepted record."""
        self.check_coverage(self.run_coverage("coverage"))

    def run_coverage(self, name: str, env_more: dict | None = None) -> dict:
        m = re.search(r"(?m)^\$CorePartitionHelperEncoded = '([A-Za-z0-9+/=]+)'$", self.job("a"))
        self.assertIsNotNone(m)
        work = self.tmp / f"{name}-work"
        work.mkdir()
        # CORE-PARTITION-HELPER-STOPFILE-OBSERVE-FLAKE-1: the real helper with the hold spliced in before its stop-file check
        src = lf(base64.b64decode(m.group(1)).decode("utf-16-le"))
        self.assertEqual(src.count(COVERAGE_HOLD_ANCHOR), 1, "the helper's stop-file check moved: the coverage hold has no anchor")
        helper = self.tmp / f"{name}-helper.ps1"
        helper.write_text(src.replace(COVERAGE_HOLD_ANCHOR, COVERAGE_HOLD_HOOK + COVERAGE_HOLD_ANCHOR), encoding="utf-8")
        driver = self.tmp / f"{name}-driver.ps1"
        driver.write_text(LIFT + COVERAGE_DRIVER, encoding="ascii")
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_DIR": str(work), "CP_HELPER_FILE": str(helper), "CP_GEN": str(GENERATOR), **(env_more or {})})
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        for mode, case in got.items():  # sol r2 on 18762e90 (B2, the sibling): a declared teardown delay has its witness in every mode
            self.assertEqual(injection_faults(env_more or {}, case["injected"]), [], f"{name}/{mode} did not perform the delay it declares")
        return got

    def test_a_slow_helper_teardown_does_not_read_as_the_measured_app_gone_before_the_runners_exit(self) -> None:
        """CORE-PARTITION-R14B-A1A-TIMING-1 (merge_group run 47604600930, the same shape): the driver stamped the runner's end after the helper's
        process had ended, so a host that took over 2 s to tear the helper down made the app read as gone more than 2 s before the runner's exit
        (measured-app-gone-before-runner-exit) and refused a record the helper had written correctly. 3000 ms injected between the stop and the
        driver's end read must change nothing: the end is the measured app's own exit, which precedes the helper's sighting of it."""
        self.check_coverage(self.run_coverage("coverage-slow-teardown", {"CP_TEARDOWN_DELAY_MS": "3000"}))

    def check_coverage(self, got: dict) -> None:
        # a stop that lands while the app runs, and one that lands in a pass that polled the app alive before it exited (the hosted-runner flake:
        # endedBy stop-file, observed None), both leave the exit unobserved and are refused, never accepted
        for case in ("stop-while-alive", "stop-in-a-pass-polled-before-the-exit"):
            with self.subTest(case=case):
                early = got[case]
                self.assertEqual(early["app"], early["measuredPid"], early)
                self.assertEqual(early["endedBy"], "stop-file", early)
                self.assertIsNone(early["gone"], f"the helper observed an exit its stop pre-empted: {early}")
                self.assertFalse(early["bench"], f"a record whose watch ended before the runner's exit was accepted: {early}")
                self.assertIsNone(early["observed"], early)
                self.assertIn("appAffinityObserved=coverage-stop-before-runner-exit", early["why"])
        control = got["stop-after-a-pass-polled-the-exit"]
        self.assertEqual(control["app"], control["measuredPid"], control)
        self.assertIsNotNone(control["gone"], f"the helper ended on the stop file without polling the exited app first: {control}")
        self.assertIsNotNone(control["goneMs"], control)
        self.assertLessEqual(control["aliveMs"], control["goneMs"], control)
        # r10 B1: aliveMs is now stamped before the liveness query, so the alive-to-gone gap is the real one, a poll cycle (about 250 ms here) plus
        # whatever a loaded host adds (one counter read can take most of a second); over the 1000 ms bound the record is refused typed, never accepted
        if control["goneMs"] - control["aliveMs"] > 1000:
            self.assertFalse(control["bench"], control)
            self.assertIn("appAffinityObserved=coverage-endpoint-gap", control["why"])
        else:
            self.assertTrue(control["bench"], f"a full-window record was refused: {control}")

    def test_r13c_every_core_partition_function_the_job_calls_is_emitted_into_it(self) -> None:
        """adversary r13c (a8c04609) A1: the job is self-contained text run on the venue; a8c04609 called Select-CorePartitionFeedRowsFromStart
        from Get-CorePartitionFeedSummary without emitting it ($cpJobFunctions), so a healthy run with a trusted start threw
        CommandNotFoundException before core-partition.json was published. The class: every *-CorePartition* command the emitted job names is
        defined in it."""
        for key in ("a", "b1", "b2", "cuda-b2"):
            with self.subTest(job=key):
                text = lf(self.job(key))
                defined = set(re.findall(r"(?m)^\s*function\s+([A-Za-z]+-CorePartition\w*)", text))
                called = set(re.findall(r"\b([A-Z][a-z]+-CorePartition\w*)\b", text))
                self.assertIn("Select-CorePartitionFeedRowsFromStart", called)
                self.assertEqual(sorted(called - defined), [], f"called but not emitted: {sorted(called - defined)}")

    def test_the_helpers_self_deadline_is_monotonic_not_the_wall_clock(self) -> None:
        """r9 Dot 3 (= adversary r8 aeacec83 A3): with its parent lost and a wall-clock deadline an hour away (what a backward step makes of it), the
        real helper still ends itself at its 4 s monotonic budget with endedBy=deadline."""
        m = re.search(r"(?m)^\$CorePartitionHelperEncoded = '([A-Za-z0-9+/=]+)'$", self.job("a"))
        self.assertIsNotNone(m)
        work = self.tmp / "deadline-work"
        work.mkdir()
        driver = self.tmp / "deadline-driver.ps1"
        driver.write_text(DEADLINE_DRIVER, encoding="ascii")
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_DIR": str(work), "CP_ENCODED": m.group(1)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(got["endedItself"], f"the helper ran on past its monotonic deadline: {got}")
        self.assertEqual(got["endedBy"], "deadline", got)
        self.assertLess(got["seconds"], 30, got)
        for key in ("a", "b1", "b2", "cuda-b2"):
            with self.subTest(job=key):
                text = lf(self.job(key))
                self.assertIn("$cpPsi.Environment['MLV_CP_DEADLINE_MS'] = [string][int64](30000 + [double]$SmokeProcessTimeoutMs + 60000)\n", text)
                self.assertNotIn("MLV_CP_DEADLINE_TICKS", text)
                # r9 Dot 4 + adversary r9 (5592421d) A2: core-partition.json names the residual endpoint error bound, the measured app's observed
                # alive-to-gone gap (the measured-app verdict's endpointMs), never a constant
                self.assertIn("endpointErrorBoundMs = $cpAppVerdict.endpointMs }", text)
                self.assertIn("measuredApp = $cpAppVerdict.why\n", text)
                # r10 B2: the feed window ends at the smoke run's monotonic end, with the declared 2000 ms slack for the end read; r11 B1: that end is
                # stamped before the affinity restore and cross-checked against the app's last observed-alive poll, with the declared 10000 ms slack
                self.assertIn("$corePartitionSmokeEndMonoMs = Get-CorePartitionMonoMs\n", text)
                # r13c (rule (a)): and its window opens at the verified playback start ($cpStartAnchor)
                self.assertIn("$cpFeedWindow = Get-CorePartitionFeedSummary $corePartitionFeedStart $corePartitionFeedEnd 120 $corePartitionFeedPreHelper $corePartitionSmokeEndMonoMs 2000 $corePartitionAppAliveMonoMs 10000 $cpStartAnchor\n", text)
                self.assertLess(text.index("$corePartitionSmokeEndMonoMs = Get-CorePartitionMonoMs\n"), text.index("$corePartitionJobProc.ProcessorAffinity = [IntPtr][Convert]::ToInt64("))
                self.assertLess(text.index("$corePartitionSmokeEndMonoMs = Get-CorePartitionMonoMs\n"), text.index("$corePartitionFeedEnd = Read-CorePartitionFeedSince"))
        # adversary r9 (5592421d) A1: the final pass enumerates same-path processes before it looks for the stop file
        src = base64.b64decode(re.search(r"(?m)^\$CorePartitionHelperEncoded = '([A-Za-z0-9+/=]+)'$", self.job("a")).group(1)).decode("utf-16-le")
        loop = src[src.index("while ($true) {"):]
        self.assertLess(loop.index("$q.r.goneMs="), loop.index("Test-Path -LiteralPath $stop"), "the stop file is looked for before the pass polls the tracked processes")
        self.assertLess(loop.index("Get-Process -Name $appName"), loop.index("Test-Path -LiteralPath $stop"), "the stop file is looked for before the pass enumerates same-path processes")


# --- the pure helpers, lifted from the generator by AST -------------------------------------------------------------------------------------
LIFT = r"""
$ErrorActionPreference = 'Stop'
$tokens = $null; $errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($env:CP_GEN, [ref]$tokens, [ref]$errors)
foreach ($f in $ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -like '*CorePartition*' }, $false)) {
    . ([scriptblock]::Create($f.Extent.Text))
}
"""

FIXTURES = r"""
$r = [ordered]@{}
# sol r4 CP-02: the measured app's pid (Get-CorePartitionScalars -MeasuredPid). A pre-r5 generator has no such parameter; the splat is then empty so
# a RED run reaches the assertions and reports the defect instead of a binding error.
$hasMp = (Get-Command Get-CorePartitionScalars).Parameters.ContainsKey('MeasuredPid')
$mp = @{}; if ($hasMp) { $mp.MeasuredPid = [int64]5000; $mp.MeasuredStartTicks = [int64]639286128030000000; $mp.MeasuredEndTicks = [int64]639286128230000000 }
$r.mask = @((ConvertFrom-CorePartitionMask '0x00FFF' 'X'), (ConvertFrom-CorePartitionMask '0xfffff' 'X'), (Format-CorePartitionMask 4095), (Format-CorePartitionMask 1048575))
$r.eol = @(foreach ($m in @("0x00FFF`n", "0x00FFF`r`n", "0x00FFF`n`n", "0x0`n")) { try { [void](ConvertFrom-CorePartitionMask $m 'X'); 'accepted' } catch { ([string]$_.Exception.Message -split '\s+')[0] } })
$map = @{}; for ($i = 0; $i -lt 20; $i++) { $map["0,$i"] = $(if ($i -lt 12) { 1 } else { 0 }) }
$ok = Test-CorePartitionMaskClass $map 4095 @(1044480, 1044480)
$badBench = Test-CorePartitionMaskClass $map 8191 @(1044480)
$badLow = Test-CorePartitionMaskClass $map 4095 @(522240)
$noBench = Test-CorePartitionMaskClass $map 0 @(0, 1044480)
$uni = @{}; for ($i = 0; $i -lt 8; $i++) { $uni["0,$i"] = 0 }
$uniform = Test-CorePartitionMaskClass $uni 15 @(240)
$r.topo = @($ok.ok, $ok.pMask, $ok.eMask, $badBench.ok, $badBench.reason, $badLow.ok, $badLow.reason, $noBench.ok, $uniform.ok, $uniform.reason)
$r.mhz = @((Get-CorePartitionEffectiveMHz 2500 160), (Get-CorePartitionEffectiveMHz $null 100), (Get-CorePartitionEffectiveMHz 0 100), (Get-CorePartitionEffectiveMHz 2500 -1))
# sol r6 CP-09: every mark carries its read's monotonic time (monoMs), wall time (readUtcTicks) and the feed's last-write stamp. The pre-helper
# mark ($base) is the start mark's baseline (Get-CorePartitionFeedSummary -Base), the default of the wrapper below; a pre-r7 generator ignores the 4th argument.
$T0 = [int64]639286128000000000
$hasBase = (Get-Command Get-CorePartitionFeedSummary).Parameters.ContainsKey('Base')
$base = @{ exists = $true; length = 400; ageSec = 1.0; monoMs = [int64]5000000; readUtcTicks = $T0 - 50000000; lastWriteUtcTicks = $T0 - 60000000 }
$cpFeedSummaryImpl = ${function:Get-CorePartitionFeedSummary}
# r10 B2: a reader's mark carries the time its read completed (doneMs) and the job passes the window's monotonic end. A hand-built mark below
# without doneMs is a read that completed at its stamp (a copy gets doneMs = monoMs), and its end read completed at the window's end; the r10
# cases (CorePartitionR10Tests) exercise a delayed read and a missing doneMs directly.
function Get-CorePartitionFeedSummary($Start, $End, [double]$StaleSec, $Base = $base) {
    $s0 = $Start; $e0 = $End
    if ($s0 -is [hashtable] -and $s0.ContainsKey('monoMs') -and -not $s0.ContainsKey('doneMs')) { $s0 = $s0.Clone(); $s0.doneMs = $s0.monoMs }
    if ($e0 -is [hashtable] -and $e0.ContainsKey('monoMs') -and -not $e0.ContainsKey('doneMs')) { $e0 = $e0.Clone(); $e0.doneMs = $e0.monoMs }
    # r11 B1: the app's last observed-alive poll is at the window end (a pre-r11 generator ignores the extra arguments)
    $we = $(if ($null -ne $e0 -and $e0.doneMs -is [ValueType]) { $e0.doneMs } else { 0 })
    & $cpFeedSummaryImpl $s0 $e0 $StaleSec $Base $we 2000 $we
}
$start = @{ exists = $true; length = 500; ageSec = 1.0; before = "26.10.2026,01:00:00,x,61.0,20.5,No,No`n26.10.2026,01:00:01,x,62.5,21.0,No,No`n"; window = ''; windowStartsMidRow = $false; monoMs = [int64]5005000; readUtcTicks = $T0; lastWriteUtcTicks = $T0 - 10000000 }
# r9 (Dot 2): a start mark's text is the bytes its read returned, from beforeOffset to length (Read-CorePartitionFeedMark); each hand-built start mark
# below says where its text starts
function Set-CpOffset($Mark) { $Mark.beforeOffset = [int64]$Mark.length - [Text.Encoding]::UTF8.GetByteCount([string]$Mark.before) }
Set-CpOffset $start
$end = @{ exists = $true; length = 900; ageSec = 0.5; before = ''; window = "5,00,x,99.0,99.0,Yes,Yes`n26.10.2026,01:00:02,x,70,45,No,No`r`n26.10.2026,01:00:03,x,80,55,Yes,No`nDate,Time,a,b,c,d,e`n26.10.2026,01:00:04,x,75,50,No,No`n"; windowStartsMidRow = $true; monoMs = [int64]5035000; readUtcTicks = $T0 + 300000000; lastWriteUtcTicks = $T0 + 295000000 }
$feed = Get-CorePartitionFeedSummary $start $end 120
$r.feed = @($feed.rows, $feed.pkgWattsMean, $feed.pkgWattsMax, $feed.pkgTempCMean, $feed.pkgTempCMax, $feed.pkgThrottledRows, $feed.pkgTempCAtStart, $feed.reasons.Count)
$whole = $end.Clone(); $whole.windowStartsMidRow = $false
$r.feedWhole = (Get-CorePartitionFeedSummary $start $whole 120).rows
$rot = $end.Clone(); $rot.length = 100
$r.rotated = @((Get-CorePartitionFeedSummary $start $rot 120).reasons['pkgWattsMean'], (Get-CorePartitionFeedSummary $start $rot 120).pkgTempCAtStart)
# a 200 s window (monotonic and wall agree) whose feed last wrote 150 s before the end read
$stale = $end.Clone(); $stale.ageSec = 500; $stale.monoMs = $start.monoMs + 200000; $stale.readUtcTicks = $T0 + 2000000000; $stale.lastWriteUtcTicks = $T0 + 500000000
$r.stale = (Get-CorePartitionFeedSummary $start $stale 120).reasons['pkgTempCMax']
$bad = $end.Clone(); $bad.window = "26.10.2026,01:00:02,x,abc,45,No,No`n"; $bad.windowStartsMidRow = $false
$r.unparseable = (Get-CorePartitionFeedSummary $start $bad 120).reasons['rows']
$empty = $end.Clone(); $empty.window = ''; $empty.windowStartsMidRow = $false
$r.empty = (Get-CorePartitionFeedSummary $start $empty 120).reasons['rows']
$missing = @{ exists = $false; length = 0; ageSec = $null; before = ''; window = ''; windowStartsMidRow = $false }
$mf = Get-CorePartitionFeedSummary $missing $missing 120
$r.missing = @($mf.reasons['pkgWattsMean'], $mf.reasons['pkgTempCAtStart'])
$samples = @(
    @{ app = $true; inst = @('0,0', '0,12'); freq = @(2500, 2500); perf = @(160, 80); park = @(0, 0) },
    @{ app = $true; inst = @('0,0', '0,12'); freq = @(2500, 2500); perf = @(120, 100); park = @(1, 0) },
    @{ app = $false; inst = @('0,0', '0,12'); freq = @(2500, 2500); perf = @(10, 10); park = @(1, 1) })
$cs = Get-CorePartitionCounterSummary $samples 1 4096
$r.counters = @($cs.appSamples, $cs.pcoreMHzMean, $cs.ecoreMHzMean, $cs.pcoreParkedSampleFraction)
$r.workers = @((Get-CorePartitionWorkerThreads "playback_smoke.start session=1 worker_threads=16 x=1`nplayback_smoke.start session=3 scale_request=1 worker_threads=12 start_serial=2`n").value,
    (Get-CorePartitionWorkerThreads "nothing here").why, (Get-CorePartitionWorkerThreads '').why)
# the runner's 5000 (launch +3 s, exit +23 s): seen +4.1 s, last alive +22.0 s, seen gone +22.2 s (CORE-PARTITION-PREDECESSOR-CLOCK-STEP-1: its observed
# life covers the runner's interval within the 2 s tolerances)
$one = '"instances":[{"pid":5000,"startUtcTicks":639286128040000000,"firstSeenUtcTicks":639286128041000000,"firstMs":4100,"lastSeenUtcTicks":639286128220000000,"goneUtcTicks":639286128222000000,"aliveMs":16000,"goneMs":16200}],"clockSkewMaxMs":0'
$helper = ('{"topologyCheck":{"ok":true,"reason":null,"pMask":4095,"eMask":1044480},"helperAffinityObserved":1044480,"app":{"pid":5000,"startUtcTicks":639286128040000000,"affinityFirst":4095,"affinityLast":4095},"load":{"seconds":10.0,"bytes":20000000000,"joined":true},"samples":[{"app":true,"m":1000,"inst":["0,0","0,12"],"freq":[2500,2500],"perf":[160,80],"park":[0,0]}],' + $one + '}') | ConvertFrom-Json
$w = @{ value = 16; why = $null }
$b2 = Get-CorePartitionScalars $helper $feed 4095 1044480 8 $w $null @mp
$r.b2 = @($b2.corePartitionTopologyOk, $b2.appAffinityObserved, $b2.benchAffinityRequested, $b2.benchAffinityApplied, $b2.partitionLoadMask, $b2.partitionLoadApplied, $b2.partitionLoadGBps,
    $b2.pcoreMHzMean, $b2.ecoreMHzMean, $b2.pcoreParkedSampleFraction, $b2.playbackWorkerThreads, $b2.pkgWattsMean, $b2.corePartitionNullReasons, @($b2.Keys).Count)
$helperA = ('{"topologyCheck":{"ok":true,"reason":null,"pMask":4095,"eMask":1044480},"helperAffinityObserved":1044480,"app":{"pid":5000,"startUtcTicks":639286128040000000,"affinityFirst":1048575,"affinityLast":1048575},"load":{"seconds":0.0,"bytes":0,"joined":true},"samples":[],' + $one + '}') | ConvertFrom-Json
$a = Get-CorePartitionScalars $helperA $feed 0 0 0 $w $null @mp
$r.a = @($a.appAffinityObserved, $a.benchAffinityApplied, $a.benchAffinityRequested, $a.partitionLoadApplied, $a.partitionLoadGBps, $a.pcoreMHzMean, $a.corePartitionNullReasons)
$helperMoved = ('{"topologyCheck":{"ok":true,"reason":null,"pMask":4095,"eMask":1044480},"helperAffinityObserved":1044480,"app":{"pid":5000,"startUtcTicks":639286128040000000,"affinityFirst":4095,"affinityLast":1048575},"load":{"seconds":0.5,"bytes":10,"joined":true},"samples":[],' + $one + '}') | ConvertFrom-Json
$m = Get-CorePartitionScalars $helperMoved $feed 4095 1044480 8 $w $null @mp
$r.moved = @($m.appAffinityObserved, $m.benchAffinityApplied, $m.partitionLoadApplied)
$wrongHelper = ('{"topologyCheck":{"ok":true,"reason":null,"pMask":4095,"eMask":1044480},"helperAffinityObserved":1048575,"app":{"pid":5000,"startUtcTicks":639286128040000000,"affinityFirst":4095,"affinityLast":4095},"load":{"seconds":10,"bytes":10,"joined":true},"samples":[],' + $one + '}') | ConvertFrom-Json
$r.wrongHelper = (Get-CorePartitionScalars $wrongHelper $feed 4095 1044480 8 $w $null @mp).partitionLoadApplied
$none = Get-CorePartitionScalars $null $mf 4095 0 0 @{ value = $null; why = 'run-log-missing' } 'helper-not-started'
$r.none = @($none.corePartitionTopologyOk, $none.appAffinityObserved, $none.benchAffinityApplied, $none.corePartitionNullReasons)
$badTopo = '{"topologyCheck":{"ok":false,"reason":"topology-uniform (1 efficiency class(es))","pMask":null,"eMask":null},"app":{"affinityFirst":4095,"affinityLast":4095},"samples":[]}' | ConvertFrom-Json
$r.badTopo = @((Get-CorePartitionScalars $badTopo $feed 4095 0 0 $w $null).corePartitionTopologyOk, (Get-CorePartitionScalars $badTopo $feed 4095 0 0 $w $null).corePartitionNullReasons)
# adversary r2 A3 / A4: a replaced or over-cap feed is no evidence (real files, the I/O readers)
$fa = Join-Path $env:CP_TMP 'feed-a.csv'
[IO.File]::WriteAllText($fa, "26.10.2026,00:59:59,x,30,10,No,No`n")
$pa = Read-CorePartitionFeedMark $fa
[IO.File]::AppendAllText($fa, "26.10.2026,01:00:00,x,30,10,No,No`n")
$ma = Read-CorePartitionFeedMark $fa
[IO.File]::AppendAllText($fa, "26.10.2026,01:00:01,x,90,99,Yes,No`n")
$ea = Read-CorePartitionFeedSince $fa ([int64]$ma.length) ([string]$ma.before)
$fbase = @{}; if ($hasBase) { $fbase.Base = $pa }
$sa = Get-CorePartitionFeedSummary $ma $ea 120 @fbase
$r.integrityAppend = @($ea.replaced, $ea.truncated, $sa.rows, $sa.pkgWattsMean, $sa.reasons.Count)
$mc = $ma.Clone(); $mc.created = [int64]$ma.created - 10000000
$r.integrityCreated = (Get-CorePartitionFeedSummary $mc $ea 120).reasons['rows']
[IO.File]::WriteAllText($fa, "26.10.2026,00:00:09,x,55,55,No,No`n26.10.2026,01:00:01,x,90,99,Yes,No`n")
$eb = Read-CorePartitionFeedSince $fa ([int64]$ma.length) ([string]$ma.before)
$r.integrityReplaced = @($eb.replaced, (Get-CorePartitionFeedSummary $ma $eb 120).reasons['rows'])
$fb = Join-Path $env:CP_TMP 'feed-b.csv'
[IO.File]::WriteAllText($fb, '')
$mb = Read-CorePartitionFeedMark $fb
$cool = '26.10.2026,00:00:00,x,30,10,No,No'
$sb = [Text.StringBuilder]::new()
for ($i = 0; $i -lt 32768; $i++) { [void]$sb.Append($cool + ',' + ('x' * (62 - $cool.Length)) + "`n") }
[void]$sb.Append("26.10.2026,00:00:01,x,90,99,Yes,No`n")
[IO.File]::AppendAllText($fb, $sb.ToString())
$ec = Read-CorePartitionFeedSince $fb ([int64]$mb.length) ([string]$mb.before)
$r.integrityTruncated = @($ec.truncated, (Get-CorePartitionFeedSummary $mb $ec 120).reasons['rows'], (Get-CorePartitionFeedSummary $mb $ec 120).pkgWattsMax)
# adversary r2 A1: a helper that was not ready at the measured launch fails the topology, bench and load flags closed
$helperGood = ('{"topologyCheck":{"ok":true,"reason":null,"pMask":4095,"eMask":1044480},"helperAffinityObserved":1044480,"app":{"pid":5000,"startUtcTicks":639286128040000000,"affinityFirst":4095,"affinityLast":4095},"load":{"seconds":15,"bytes":30000000000,"joined":true},"samples":[],' + $one + '}') | ConvertFrom-Json
$nr = Get-CorePartitionScalars $helperGood $feed 4095 1044480 8 $w 'helper-not-ready-at-launch' $true @mp
$okc = Get-CorePartitionScalars $helperGood $feed 4095 1044480 8 $w $null $false @mp
$r.notReady = @($nr.corePartitionTopologyOk, $nr.benchAffinityApplied, $nr.partitionLoadApplied, $nr.corePartitionNullReasons, $okc.corePartitionTopologyOk, $okc.benchAffinityApplied, $okc.partitionLoadApplied)
# sol r3 CP-01: the guard is the dedicated flag, so a reason text that no longer says "not ready" cannot re-open the criteria
$nrText = Get-CorePartitionScalars $helperGood $feed 4095 1044480 8 $w 'helper-killed-after-stop-timeout' $true @mp
$r.notReadyFlag = @($nrText.corePartitionTopologyOk, $nrText.benchAffinityApplied, $nrText.partitionLoadApplied)
# opus H2 (CORE-PARTITION-FEED-NOT-READY-REASON-1): with a not-ready helper every package-feed field is null and names the not-ready reason
$r.notReadyFeed = @($nr.pkgWattsMean, $nr.pkgWattsMax, $nr.pkgTempCMean, $nr.pkgTempCMax, $nr.pkgThrottledRows, $nr.pkgTempCAtStart, $okc.pkgWattsMean, $okc.pkgTempCAtStart)
# sol r4 A3: a row the writer has not finished (no newline yet) is not a row, at the window's end or at the start mark
$part = $end.Clone(); $part.window = "26.10.2026,01:00:02,x,70,45,No,Y"; $part.windowStartsMidRow = $false
$partTwo = $end.Clone(); $partTwo.window = "26.10.2026,01:00:01,x,60,40,No,No`n26.10.2026,01:00:02,x,70,45,No,Y"; $partTwo.windowStartsMidRow = $false
$startPart = $start.Clone(); $startPart.before = "26.10.2026,01:00:00,x,61.0,20.5,No,No`n26.10.2026,01:00:01,x,6,20,No,N"; Set-CpOffset $startPart
$r.partialRow = @((Get-CorePartitionFeedSummary $start $part 120).reasons['rows'], (Get-CorePartitionFeedSummary $start $partTwo 120).rows, (Get-CorePartitionFeedSummary $start $partTwo 120).pkgWattsMax,
    (Get-CorePartitionFeedSummary $startPart $whole 120).pkgTempCAtStart)
# sol r4 A4: NaN, Infinity and an overflowing exponent are not measured values
$r.nonFinite = @(foreach ($row in @("26.10.2026,01:00:02,x,NaN,45,No,No`n", "26.10.2026,01:00:02,x,70,1e309,No,No`n", "26.10.2026,01:00:02,x,Infinity,45,No,No`n", "26.10.2026,01:00:02,x,70,-Infinity,No,No`n")) {
    $nf = $end.Clone(); $nf.window = $row; $nf.windowStartsMidRow = $false; (Get-CorePartitionFeedSummary $start $nf 120).reasons['pkgWattsMean'] })
$nfs = $start.Clone(); $nfs.before = "26.10.2026,01:00:00,x,NaN,20.5,No,No`n"; Set-CpOffset $nfs
$r.nonFiniteStart = (Get-CorePartitionFeedSummary $nfs $whole 120).reasons['pkgTempCAtStart']
# sol r4 CP-02 (literal): launch mark 2026-10-26T12:00:00Z; unrelated same-path pid 4242 starts at +50 ms with affinity 4095 and lives throughout;
# the measured pid 5000 starts later. One record as the r4 helper wrote it (4242 bound), one as an r5 helper binds it (5000, 4242 still alive).
$L = 639286128000000000
function New-CpInst([int]$ProcId, [double]$Start, [double]$First, [double]$Last, $Gone) {
    $g = if ($null -eq $Gone) { 'null' } else { [string]($L + [int64]($Gone * 1e7)) }
    '{"pid":' + $ProcId + ',"startUtcTicks":' + ($L + [int64]($Start * 1e7)) + ',"firstSeenUtcTicks":' + ($L + [int64]($First * 1e7)) + ',"firstMs":' + [int64]($First * 1000) + ',"lastSeenUtcTicks":' + ($L + [int64]($Last * 1e7)) + ',"goneUtcTicks":' + $g + ',"aliveMs":' + [int64]($Last * 1000) + ',"goneMs":' + $(if ($null -eq $Gone) { 'null' } else { [int64]($Gone * 1000) }) + ',"affinityFirst":4095,"affinityLast":4095,"loadSec":15.0,"loadBytes":30000000000}'
}
# seconds after the launch mark: start, first seen, last seen, seen gone ($null = still alive when the helper ended)
$i4242 = New-CpInst 4242 0.05 0.06 20 $null
$i5000 = New-CpInst 5000 3 3.1 19 19.05
$i4100 = New-CpInst 4100 0.1 0.2 2 2.05
$i5000early = New-CpInst 5000 0.1 0.2 2 2.05
$i5000a = New-CpInst 5000 3 3.1 6 6.05
$i5000b = New-CpInst 5000 10 10.1 19 19.05
# adversary r5 A1 (literal): 4242 alive 11:59:55Z..12:00:30Z, started BEFORE the launch; measured 5000 alive 12:00:03Z..12:00:23Z
$i4242pre = New-CpInst 4242 -5 0.06 30 30.05
$i5000A1 = New-CpInst 5000 3 3.1 23 23.05
# adversary r5 A2 (literal): measured 5000 start +3 s, first +3.1 s, last +10 s; other 4242 start +9.9 s, first +10.2 s, last +20 s
$i5000A2 = New-CpInst 5000 3 3.1 10 10.2
$i4242A2 = New-CpInst 4242 9.9 10.2 20 20.2
# adversary r5 A3 (literal): the runner's 5000 ran 12:00:03Z..12:00:23Z unseen; the helper saw only a replacement 5000 at 12:00:24Z..12:00:28Z
$i5000A3 = New-CpInst 5000 24 24.1 28 28.1
$hb = '"topologyCheck":{"ok":true,"reason":null,"pMask":4095,"eMask":1044480},"helperAffinityObserved":1044480,"samples":[{"app":true,"appPid":5000,"m":1000,"inst":["0,0","0,12"],"freq":[2500,2500],"perf":[160,80],"park":[0,0]}],"clockSkewMaxMs":0'
function New-CpRecord([string]$App, [string[]]$Inst, [string[]]$Others = @()) { ('{' + $hb + ',"app":' + $App + ',"load":{"seconds":15.0,"bytes":30000000000,"joined":true},"instances":[' + ($Inst -join ',') + '],"others":[' + ($Others -join ',') + ']}') | ConvertFrom-Json }
# record, measured pid, the runner's launch / exit (seconds after the launch mark)
$cases = [ordered]@{
    'r4-bound-4242' = @((New-CpRecord $i4242 @($i4242, $i5000)), 5000, 2.9, 19.1)
    'bound-5000-beside-4242' = @((New-CpRecord $i5000 @($i4242, $i5000)), 5000, 2.9, 19.1)
    'pid-unknown' = @((New-CpRecord $i5000 @($i4100, $i5000)), 0, 2.9, 19.1)
    'window-unknown' = @((New-CpRecord $i5000 @($i4100, $i5000)), 5000, $null, 19.1)
    'pid-not-observed' = @((New-CpRecord $i5000 @($i4100, $i5000)), 6000, 2.9, 19.1)
    'pid-reused' = @((New-CpRecord $i5000b @($i5000a, $i5000b)), 5000, 2.9, 19.1)
    'helper-bound-another' = @((New-CpRecord $i4100 @($i4100, $i5000)), 5000, 2.9, 19.1)
    'pre-launch-alive' = @((New-CpRecord $i5000A1 @($i5000A1) @($i4242pre)), 5000, 3, 23)
    'start-time-overlap' = @((New-CpRecord $i5000A2 @($i5000A2, $i4242A2)), 5000, 2.9, 10.5)
    'replacement-after-exit' = @((New-CpRecord $i5000A3 @($i5000A3)), 5000, 3, 23)
    # adversary r5 (40038f92) A3 (literal): only a predecessor 5000 (start +2.1 s, gone +3.9 s) is recorded; the runner launched its 5000 at +4 s
    'predecessor-gone-before-launch' = @((New-CpRecord (New-CpInst 5000 2.1 2.2 3.8 3.9) @((New-CpInst 5000 2.1 2.2 3.8 3.9))), 5000, 4, 24)
    'probe-then-app-control' = @((New-CpRecord $i5000 @($i4100, $i5000)), 5000, 2.9, 19.1)
    'pid-reused-before-window-control' = @((New-CpRecord $i5000 @($i5000early, $i5000)), 5000, 2.9, 19.1)
}
$r.measured = [ordered]@{}
foreach ($k in $cases.Keys) {
    $mpk = @{}
    if ($hasMp) { $mpk.MeasuredPid = [int64]$cases[$k][1]; $mpk.MeasuredStartTicks = $(if ($null -eq $cases[$k][2]) { [int64]0 } else { $L + [int64]($cases[$k][2] * 1e7) }); $mpk.MeasuredEndTicks = $L + [int64]($cases[$k][3] * 1e7) }
    $sc = Get-CorePartitionScalars $cases[$k][0] $feed 4095 1044480 8 $w $null $false @mpk
    $r.measured[$k] = @($sc.corePartitionTopologyOk, $sc.benchAffinityApplied, $sc.partitionLoadApplied, $sc.appAffinityObserved, $sc.partitionLoadGBps, $sc.pcoreMHzMean, [string]$sc.corePartitionNullReasons)
}
# r8 A1 (adversary r7 6fac125a A1 and the r8 brief): the wall clock stepped while the helper watched. Another same-path pid 4242 starts at real -5 s
# and is seen gone at real +5 s; the measured 5000 runs +3..+23 s. A 100 s backward step stamps that gone time L-95 s (6fac125a's -6 s step, restored at
# +6 s, stamps it L-1 s), so the wall-clock overlap test passes. The helper's record carries its largest wall/monotonic gap (clockSkewMaxMs) and the job
# passes its own (ClockSkewMs); over the 1000 ms tolerance, or unrecorded, the overlap verdict is refused. Control: 999 ms, 4242 truly gone at +2 s.
$hasClock = (Get-Command Get-CorePartitionScalars).Parameters.ContainsKey('ClockSkewMs')
$i5000r8 = New-CpInst 5000 3 3.1 23 23.05
function New-CpClockRecord($Skew, [string[]]$Others) {
    $o = New-CpRecord $i5000r8 @($i5000r8) $Others
    if ($null -eq $Skew) { $o.PSObject.Properties.Remove('clockSkewMaxMs') } else { $o.clockSkewMaxMs = $Skew }
    $o
}
$clockCases = [ordered]@{
    'step-100s-back' = @((New-CpClockRecord 100000.0 @((New-CpInst 4242 -5 0.06 4 (-95)))), 0)
    'step-6s-restored' = @((New-CpClockRecord 6000.0 @((New-CpInst 4242 -5 0.06 4 (-1)))), 0)
    'unrecorded' = @((New-CpClockRecord $null @((New-CpInst 4242 -5 0.06 4 (-95)))), 0)
    'job-step' = @((New-CpClockRecord 0 @((New-CpInst 4242 -5 0.06 4 (-95)))), 100000.0)
    'job-unverified' = @((New-CpClockRecord 0 @((New-CpInst 4242 -5 0.06 4 (-95)))), $null)
    # adversary r8 (e1ce216c) A1 (literal): an 800 ms backward step at real +3.3 s stamps 4242's gone time L+2.6 s (it lived to +3.35 s); the app
    # started at +3.0 s. Under the tolerance, but the overlap test must widen 4242's interval by twice the gap, so the overlap is still found.
    'sub-tolerance-step-overlap' = @((New-CpClockRecord 800.0 @((New-CpInst 4242 -5 0.06 2.5 2.6))), 0)
    # control: a 999 ms gap and 4242 truly gone at +0.9 s, more than twice the gap before the app's start
    'under-tolerance-control' = @((New-CpClockRecord 999.0 @((New-CpInst 4242 -5 0.06 0.8 0.9))), 0)
}
$r.clock = [ordered]@{}
foreach ($k in $clockCases.Keys) {
    $mpk = @{}
    if ($hasMp) { $mpk.MeasuredPid = [int64]5000; $mpk.MeasuredStartTicks = $L + 30000000; $mpk.MeasuredEndTicks = $L + 230000000 }
    if ($hasClock) { $mpk.ClockSkewMs = $clockCases[$k][1] }
    $sc = Get-CorePartitionScalars $clockCases[$k][0] $feed 4095 1044480 8 $w $null $false @mpk
    $r.clock[$k] = @($sc.corePartitionTopologyOk, $sc.benchAffinityApplied, $sc.partitionLoadApplied, $sc.appAffinityObserved, $sc.partitionLoadGBps, $sc.pcoreMHzMean, [string]$sc.corePartitionNullReasons)
}
# CORE-PARTITION-PREDECESSOR-CLOCK-STEP-1: the runner launched its 5000 at +4 s and saw it exit at +24 s. Each record holds ONE recorded 5000 and
# the helper bound it, so only the measured instance's own interval can tell it is not the runner's process.
# (1) adversary OPEN A1@40d2259d (#696 r14b): a predecessor 5000 started +2.1 s, last alive +3.8 s, seen gone at real +3.9 s (goneMs 3900), but an
# 800 ms forward step (under the 1000 ms tolerance; the helper's gap sample at that stamp says 800) stamps its gone time +4.7 s, past the launch.
# (2) adversary A1@92715958 (#777 restatement): the runner's 5000 ran +4.05..+23.9 s unseen; a successor on the released pid with the same path and,
# through an unsampled clock step, the same birth stamp (+4.05 s) is first seen at +24.2 s, after the app exited, and seen gone at +25.1 s.
function New-CpStepRecord([string]$Inst, $Skew) { $o = New-CpRecord $Inst @($Inst); $o.clockSkewMaxMs = $Skew; $o }
$stepCases = [ordered]@{
    'predecessor-clock-step' = (New-CpStepRecord (New-CpInst 5000 2.1 2.2 3.8 4.7).Replace('"goneMs":4700', '"goneMs":3900') 800.0)
    'successor-first-seen-after-exit' = (New-CpStepRecord (New-CpInst 5000 4.05 24.2 25.0 25.1).Replace('}', ',"pinned":true}') 0)
    # the same refusals at zero gap, just past each 2 s tolerance: first seen +6.1 s; seen gone +21.9 s
    'first-seen-past-tolerance' = (New-CpStepRecord (New-CpInst 5000 4.05 6.1 23.9 24.0) 0)
    'gone-before-tolerance' = (New-CpStepRecord (New-CpInst 5000 4.05 4.2 21.8 21.9) 0)
    # controls (accepted before and after): the runner's own 5000 observed across its whole interval under the same 800 ms gap; seen gone after the
    # runner's exit stamp; and just inside each tolerance (first seen +5.9 s; seen gone +22.1 s)
    'complete-interval-control' = (New-CpStepRecord (New-CpInst 5000 4.05 4.2 23.9 24.0) 800.0)
    'gone-after-runner-exit-control' = (New-CpStepRecord (New-CpInst 5000 4.05 4.2 24.1 24.15) 0)
    'first-seen-in-tolerance-control' = (New-CpStepRecord (New-CpInst 5000 4.05 5.9 23.9 24.0) 0)
    'gone-in-tolerance-control' = (New-CpStepRecord (New-CpInst 5000 4.05 4.2 22.0 22.1) 0)
}
$r.step = [ordered]@{}
foreach ($k in $stepCases.Keys) {
    $sc = Get-CorePartitionScalars $stepCases[$k] $feed 4095 1044480 8 $w $null $false -MeasuredPid 5000 -MeasuredStartTicks ($L + 40000000) -MeasuredEndTicks ($L + 240000000) -ClockSkewMs 0
    $v = Test-CorePartitionMeasuredApp $stepCases[$k] 5000 ($L + 40000000) ($L + 240000000) 0
    $r.step[$k] = @($sc.corePartitionTopologyOk, $sc.benchAffinityApplied, $sc.partitionLoadApplied, $sc.appAffinityObserved, $sc.partitionLoadGBps, $sc.pcoreMHzMean, [string]$sc.corePartitionNullReasons, [string]$v.why)
}
# r2 (Dot pr-780 S1): the runner's termination stamp (process.exitObservedAtUtc) replaces endedAtUtc in the exit-side check only. Launch +4 s, endedAtUtc
# +24 s (after a drain); exit stamp in seconds after L, or $null for an older receipt. The r1 refusals hold with an exit stamp at the end; a drained
# app (true exit +20.0 s, seen gone +20.1 s) is bound on its exit stamp and refused on endedAtUtc; a stamp outside launch..end proves nothing.
$r.stepExit = 'absent'
if ((Get-Command Test-CorePartitionMeasuredApp).Parameters.ContainsKey('MeasuredExitTicks')) {
    $drained = New-CpStepRecord (New-CpInst 5000 4.05 4.2 20.0 20.1) 0
    $exitCases = [ordered]@{
        'predecessor-clock-step-with-exit-stamp' = @($stepCases['predecessor-clock-step'], 23.95)
        'successor-with-exit-stamp' = @($stepCases['successor-first-seen-after-exit'], 23.95)
        'gone-before-tolerance-with-exit-stamp' = @($stepCases['gone-before-tolerance'], 23.95)
        'gone-before-exit-stamp-tolerance' = @($drained, 22.2)
        'drained-bound-on-exit-stamp' = @($drained, 20.05)
        'drained-older-receipt' = @($drained, $null)
        'exit-stamp-after-end' = @($drained, 25.0)
        'exit-stamp-before-launch' = @($drained, 3.0)
        'complete-interval-control-with-exit-stamp' = @($stepCases['complete-interval-control'], 23.95)
        # adversary r2 (6c16f4de) advisory A1 (literal): another same-path 6000 started +21 s, after the app's confirmed exit (+20.05 s) but inside
        # the drain before endedAtUtc (+24 s); it was never alive with the app. Control: one started +20.0 s, before that exit, still overlaps.
        'drain-only-instance' = @($null, 20.05)
        'started-before-exit-stamp-control' = @($null, 20.05)
    }
    $i5000d = New-CpInst 5000 4.05 4.2 19.9 20.1
    $exitCases['drain-only-instance'][0] = New-CpStepRecord $i5000d 0
    $exitCases['drain-only-instance'][0].instances = @(($i5000d | ConvertFrom-Json), ((New-CpInst 6000 21 21.1 22.9 23.1) | ConvertFrom-Json))
    $exitCases['started-before-exit-stamp-control'][0] = New-CpStepRecord $i5000d 0
    $exitCases['started-before-exit-stamp-control'][0].instances = @(($i5000d | ConvertFrom-Json), ((New-CpInst 6000 20.0 20.15 22.9 23.1) | ConvertFrom-Json))
    $exitCases['adversary-9a2372b7-A1-early-exit'] = @((New-CpStepRecord $i5000d 0), 19.21)
    $exitCases['adversary-9a2372b7-A1-early-exit'][0].instances = @(($i5000d | ConvertFrom-Json), ((New-CpInst 6000 19.95 20.15 23.9 24.1) | ConvertFrom-Json))
    # r3: the runner's monotonic launch..end (20 s), in agreement with its wall launch..end, so its drain is a checked exit
    $re = $(if ((Get-Command Test-CorePartitionMeasuredApp).Parameters.ContainsKey('RunnerElapsedMonoMs')) { @{ RunnerElapsedMonoMs = 20000.0 } } else { @{} })
    foreach ($k in $exitCases.Keys) {
        $x = $(if ($null -eq $exitCases[$k][1]) { [int64]0 } else { $L + [int64]($exitCases[$k][1] * 1e7) })
        $sc = Get-CorePartitionScalars $exitCases[$k][0] $feed 4095 1044480 8 $w $null $false -MeasuredPid 5000 -MeasuredStartTicks ($L + 40000000) -MeasuredEndTicks ($L + 240000000) -ClockSkewMs 0 -MeasuredExitTicks $x @re
        $v = Test-CorePartitionMeasuredApp $exitCases[$k][0] 5000 ($L + 40000000) ($L + 240000000) 0 $x @re
        if ($r.stepExit -is [string]) { $r.stepExit = [ordered]@{} }
        $r.stepExit[$k] = @($sc.appAffinityObserved, $sc.partitionLoadGBps, [string]$sc.corePartitionNullReasons, [string]$v.why, [string]$v.exitStamp)
    }
}
# r8 A1: the job's own gap over its (wall ticks, monotonic ms) pairs: steady; a 100 s backward step; one pair; a non-numeric or missing reading
$r.clockSkew = 'absent'
if (Get-Command Get-CorePartitionClockSkewMs -ErrorAction SilentlyContinue) {
    $r.clockSkew = @((Get-CorePartitionClockSkewMs @(@($T0, 1000.0), @(($T0 + 200000000), 21000.0))),
        (Get-CorePartitionClockSkewMs @(@($T0, 1000.0), @(($T0 + 50000000), 6000.0), @(($T0 - 800000000), 21000.0))),
        (Get-CorePartitionClockSkewMs @(, @($T0, 1000.0))), (Get-CorePartitionClockSkewMs @(@($T0, 1000.0), @('oops', 2000.0))), (Get-CorePartitionClockSkewMs @(@($T0, 1000.0), @($T0, $null))))
}
# adversary r5 (40038f92) A4 (literal): the end read after a 600 s backward clock step computes ageSec = -401 for a feed really 199 s old
# (start read at real 0, last write at real +1 s, end read at real +200 s: monotonic span 200 s, wall span -400 s)
$negEnd = $end.Clone(); $negEnd.ageSec = -401; $negEnd.window = "26.10.2026,12:00:01,x,70,45,No,No`n"; $negEnd.windowStartsMidRow = $false
$negEnd.monoMs = $start.monoMs + 200000; $negEnd.readUtcTicks = $T0 - 4000000000; $negEnd.lastWriteUtcTicks = $T0 + 10000000
# a feed whose last-write stamp is 401 s in the future, the wall clock steady over a 200 s window
$fwdEnd = $negEnd.Clone(); $fwdEnd.readUtcTicks = $T0 + 2000000000; $fwdEnd.lastWriteUtcTicks = $T0 + 6010000000
$smallNeg = $negEnd.Clone(); $smallNeg.ageSec = -0.5; $smallNeg.monoMs = $start.monoMs + 30000; $smallNeg.readUtcTicks = $T0 + 300000000; $smallNeg.lastWriteUtcTicks = $T0 + 305000000
$r.negativeAge = @([string](Get-CorePartitionFeedSummary $start $negEnd 120).reasons['rows'], (Get-CorePartitionFeedSummary $start $negEnd 120).pkgWattsMean,
    [string](Get-CorePartitionFeedSummary $start $fwdEnd 120).reasons['rows'], (Get-CorePartitionFeedSummary $start $smallNeg 120).rows)
# sol r6 CP-09 (literal): the feed last updated at real +1 s, read at real +200 s after a 100 s backward UTC step (computed age 99 s), limit 120 s
$cpS = @{ exists = $true; length = 32; ageSec = 0.0; created = 123; fileId = 'same'; before = "26.10.2026,12:00:00,x,30,10,No,No`n"; window = ''; windowStartsMidRow = $false; monoMs = [int64]9000000; readUtcTicks = $T0; lastWriteUtcTicks = $T0 }
$cpE = @{ exists = $true; length = 64; ageSec = 99.0; created = 123; fileId = 'same'; before = ''; window = "26.10.2026,12:00:01,x,70,45,No,No`n"; windowStartsMidRow = $false; replaced = $false; truncated = $false; monoMs = [int64]9200000; readUtcTicks = $T0 + 1000000000; lastWriteUtcTicks = $T0 + 10000000 }
$cp9 = Get-CorePartitionFeedSummary $cpS $cpE 120
# a 30 s monotonic window is fresh whatever the wall clock did (here it stepped back 100 s: computed age -71 s)
$cpShort = $cpE.Clone(); $cpShort.monoMs = [int64]9030000; $cpShort.readUtcTicks = $T0 - 700000000; $cpShort.ageSec = -71.0
$cpSh = Get-CorePartitionFeedSummary $cpS $cpShort 120
# no monotonic baseline (marks without monoMs), a monotonic time that runs backwards, a non-numeric one
$noMono = @(foreach ($k in @('none', 'backwards', 'oops')) {
    $s0 = $cpS.Clone(); $e0 = $cpE.Clone(); $e0.ageSec = 1.0
    if ($k -eq 'none') { $s0.Remove('monoMs'); $e0.Remove('monoMs') } elseif ($k -eq 'backwards') { $e0.monoMs = [int64]8000000 } else { $e0.monoMs = 'oops' }
    try { $x = Get-CorePartitionFeedSummary $s0 $e0 120; , @($x.rows, [string]$x.reasons['rows']) } catch { , @('threw', [string]$_.Exception.Message) } })
# the start temperature: the feed unchanged since the pre-helper mark 200 s (monotonic) earlier is stale; unchanged over 5 s proves nothing
$stBase = @{ exists = $true; length = 500; monoMs = [int64]4805000; readUtcTicks = $T0 - 2000000000; lastWriteUtcTicks = $T0 - 10000000 }
$stShort = $stBase.Clone(); $stShort.monoMs = [int64]5000000
$stc = @(foreach ($b in @($stBase, $stShort)) { $sb2 = @{}; if ($hasBase) { $sb2.Base = $b }; [string](Get-CorePartitionFeedSummary $start $end 120 @sb2).reasons['pkgTempCAtStart'] })
$r.monotonic = @($cp9.rows, $cp9.pkgWattsMean, [string]$cp9.reasons['rows'], $cpSh.rows, $cpSh.pkgWattsMean, [string]$cpSh.reasons['rows'], $noMono[0], $noMono[1], $noMono[2]) + @($stc)
# adversary r7 (15b3bbf7) A1 (literal): the clock steps +100 s before the write at real +1 s and -100 s before the end read at real +200 s, so the
# endpoint wall and monotonic spans agree (200 s) and the stamp says 99 s; only the 200 s monotonic span counts
$a1S = @{ exists = $true; length = 34; created = 639284400000000000; fileId = '0000ABCD-0000000000000001'; monoMs = [int64]9000000; readUtcTicks = $T0; lastWriteUtcTicks = $T0; ageSec = 0.0; before = "26.10.2026,12:00:00,x,30,10,No,No`n"; window = ''; windowStartsMidRow = $false }
$a1E = @{ exists = $true; length = 68; created = 639284400000000000; fileId = '0000ABCD-0000000000000001'; monoMs = [int64]9200000; readUtcTicks = $T0 + 2000000000; lastWriteUtcTicks = $T0 + 1010000000; ageSec = 99.0; before = ''; window = "26.10.2026,12:01:41,x,70,45,No,No`n"; windowStartsMidRow = $false; replaced = $false; truncated = $false }
$a1 = Get-CorePartitionFeedSummary $a1S $a1E 120 $a1S
# adversary r7 (15b3bbf7) A2 (literal): the feed replaced between the pre-helper and start reads by a file whose newest row is a day old
$a2B = @{ exists = $true; length = 34; created = $T0 - 1728000000000; fileId = '0000ABCD-0000000000000001'; monoMs = [int64]8995000; readUtcTicks = $T0 - 50000000; lastWriteUtcTicks = $T0 - 864000000000 }
$a2S = @{ exists = $true; length = 34; created = $T0 - 864000000000; fileId = '0000ABCD-0000000000000002'; monoMs = [int64]9000000; readUtcTicks = $T0; lastWriteUtcTicks = $T0 - 864000000000; before = "25.10.2026,12:00:00,x,20,10,No,No`n"; window = ''; windowStartsMidRow = $false }; Set-CpOffset $a2S
$a2E = @{ exists = $true; length = 68; created = $T0 - 864000000000; fileId = '0000ABCD-0000000000000002'; monoMs = [int64]9020000; readUtcTicks = $T0 + 200000000; lastWriteUtcTicks = $T0 + 200000000; before = ''; window = "26.10.2026,12:00:20,x,70,45,No,No`n"; windowStartsMidRow = $false; replaced = $false; truncated = $false }
$a2 = Get-CorePartitionFeedSummary $a2S $a2E 120 $a2B
# the same file grown after the pre-helper read only by an unfinished row: the newest complete row ends before the pre-helper offset (183 < 190)
$pB = @{ exists = $true; length = 190; monoMs = [int64]8995000 }
$pS = @{ exists = $true; length = 200; monoMs = [int64]9000000; before = "26.10.2026,12:00:00,x,20,10,No,No`n26.10.2026,12:00"; window = ''; windowStartsMidRow = $false }; Set-CpOffset $pS
# adversary r8 (e1ce216c) A2: the row must START at or after the pre-helper offset (here it starts at 150), not merely end after it
$pBok = $pB.Clone(); $pBok.length = 150
$r.adversaryR7 = @([string]$a1.reasons['rows'], $a1.rows, $a1.pkgWattsMean, $a2.rows, $a2.pkgWattsMean, $a2.pkgTempCAtStart, [string]$a2.reasons['pkgTempCAtStart'],
    [string](Get-CorePartitionFeedSummary $pS $a2E 120 $pB).reasons['pkgTempCAtStart'], (Get-CorePartitionFeedSummary $pS $a2E 120 $pBok).pkgTempCAtStart)# adversary r7 (6fac125a) A2 (literal): the same file, a day-old data row before the pre-helper read; only a bare newline (length 35) or a header
# line (length 77) appended after it; and the control, a new data row appended after it
$dayOld = "25.10.2026,01:00:00,x,75,50,No,No`n"
$b2B = @{ exists = $true; length = 34; monoMs = [int64]1000 }
$b2Nl = @{ exists = $true; length = 35; monoMs = [int64]2000; before = $dayOld + "`n"; window = ''; windowStartsMidRow = $false }
$b2Hd = @{ exists = $true; length = 77; monoMs = [int64]2000; before = $dayOld + "Date,Time,x,Temp,Power,Throttle1,Throttle2`n"; window = ''; windowStartsMidRow = $false }
$b2Ok = @{ exists = $true; length = 68; monoMs = [int64]2000; before = $dayOld + "26.10.2026,01:00:00,x,61,40,No,No`n"; window = ''; windowStartsMidRow = $false }
foreach ($sm in @($b2Nl, $b2Hd, $b2Ok)) { Set-CpOffset $sm }
$b2E = @{ exists = $true; length = 200; monoMs = [int64]22000; before = ''; window = "26.10.2026,01:00:20,x,70,45,No,No`n"; windowStartsMidRow = $false; replaced = $false; truncated = $false }
# adversary r8 (e1ce216c) A2 (literal): the pre-helper read saw a complete-looking row without its LF (length 33); only the LF was appended (34)
$r8B = @{ exists = $true; length = 33; monoMs = [int64]1000 }
$r8S = @{ exists = $true; length = 34; monoMs = [int64]2000; before = "25.10.2026,01:00:00,x,30,10,No,No`n"; window = ''; windowStartsMidRow = $false }; Set-CpOffset $r8S
$r8x = Get-CorePartitionFeedSummary $r8S $b2E.Clone() 120 $r8B
$r.adversaryR8 = @($r8x.rows, $r8x.pkgTempCAtStart, [string]$r8x.reasons['pkgTempCAtStart'])
$r.adversaryR7b = @(foreach ($sm in @($b2Nl, $b2Hd, $b2Ok)) { $e2 = $b2E.Clone(); $x = Get-CorePartitionFeedSummary $sm $e2 120 $b2B; $x.pkgTempCAtStart; [string]$x.reasons['pkgTempCAtStart'] })# sol r6 CP-07: the one guarded number parse (absent in a pre-r7 generator)
$r.number = 'absent'
if (Get-Command ConvertFrom-CorePartitionNumber -ErrorAction SilentlyContinue) {
    $big = ('{"v":99999999999999999999}' | ConvertFrom-Json).v
    $tick = ('{"v":639286128040000000}' | ConvertFrom-Json).v
    $r.number = @(foreach ($p in @(@(4242, 'int64'), @('4242', 'int64'), @('oops', 'int64'), @($true, 'int64'), @(1.5, 'int64'), @($tick, 'int64'), @(1e19, 'int64'), @($big, 'int64'),
            @(, @(1, 2)), @('1e309', 'double'), @('NaN', 'double'), @($null, 'double'), @(2.5, 'double'), @('oops', 'double'), @(9.21e18, 'int64'))) {
        if ($p.Count -eq 1) { $p = @(@(1, 2), 'int64') }
        $n = ConvertFrom-CorePartitionNumber $p[0] $p[1]; , @($n.ok, $n.value) })
}
# sol r6 CP-07 (sites :4299 :4399 :4404 :4473 :4498 :4501 :4512 :4514): a non-numeric value reaching each consumer directly is no throw
$cpTry = { param($Block) try { & $Block } catch { 'threw: ' + [string]$_.Exception.Message } }
$r.consumers = @(
    (& $cpTry { [string](Get-CorePartitionEffectiveMHz 'oops' 100) }),
    (& $cpTry { [string](Get-CorePartitionEffectiveMHz 2500 'oops') }),
    (& $cpTry { [string](Get-CorePartitionCounterSummary @(@{ app = $true; inst = @('0,99999999999'); freq = @(2500); perf = @(100); park = @(0) }) 1 0).pcoreMHzMean }),
    (& $cpTry { [string](Get-CorePartitionCounterSummary @(@{ app = $true; inst = @('0,0'); freq = @(2500); perf = @(100); park = @('oops') }) 1 0).pcoreParkedSampleFraction }),
    (& $cpTry { [string](Get-CorePartitionCounterSummary @(@{ app = 'false'; inst = @('0,0'); freq = @(2500); perf = @(100); park = @(0) }) 1 0).appSamples }),
    (& $cpTry { [string](Test-CorePartitionMeasuredApp ((New-CpRecord $i5000 @($i5000.Replace('"pid":5000', '"pid":"oops"')))) 5000 ($L + 29000000) ($L + 191000000)).why }),
    (& $cpTry { $x = Get-CorePartitionScalars ($helper.PSObject.Copy() | ForEach-Object { $_.helperAffinityObserved = 'oops'; $_ }) $feed 4095 1044480 8 $w $null $false @mp; '{0}|{1}|{2}' -f $x.partitionLoadApplied, $x.benchAffinityApplied, $x.corePartitionNullReasons }),
    (& $cpTry { $x = Get-CorePartitionScalars ('{"topologyCheck":{"ok":"false","pMask":"oops","eMask":1044480},"app":{"pid":5000,"affinityFirst":4095,"affinityLast":4095},"samples":[]}' | ConvertFrom-Json) $feed 4095 0 0 $w $null $false @mp; '{0}|{1}' -f $x.corePartitionTopologyOk, $x.corePartitionNullReasons }))
# sol r6 CP-06: the record's HMAC under the per-job key (absent in a pre-r7 generator)
$r.mac = 'absent'
if (Get-Command Test-CorePartitionHelperMac -ErrorAction SilentlyContinue) {
    $mb2 = [Text.Encoding]::UTF8.GetBytes('{"schema":"mlv-app/core-partition-helper/v1","pid":4242}')
    $good = [BitConverter]::ToString([Security.Cryptography.HMACSHA256]::new([Text.Encoding]::UTF8.GetBytes('k-0123456789')).ComputeHash($mb2)).Replace('-', '')
    $r.mac = @((Test-CorePartitionHelperMac $mb2 $good 'k-0123456789'), (Test-CorePartitionHelperMac $mb2 $good.ToLowerInvariant() 'k-0123456789'), (Test-CorePartitionHelperMac $mb2 ($good + "`r`n") 'k-0123456789'),
        (Test-CorePartitionHelperMac $mb2 $good 'k-other'), (Test-CorePartitionHelperMac $mb2 $null 'k-0123456789'), (Test-CorePartitionHelperMac $mb2 $good ''), (Test-CorePartitionHelperMac $mb2 'zz' 'k-0123456789'))
}
# the runner's result.json times as the job reads them: a DateTime (pwsh 7 ConvertFrom-Json), an ISO string, absent, unreadable
$r.utcTicks = 'absent'
if (Get-Command ConvertTo-CorePartitionUtcTicks -ErrorAction SilentlyContinue) {
    $iso = [DateTime]::new([int64]639286128030000000, [DateTimeKind]::Utc).ToString('o')
    $r.utcTicks = @((ConvertTo-CorePartitionUtcTicks ('{"t":"' + $iso + '"}' | ConvertFrom-Json).t), (ConvertTo-CorePartitionUtcTicks $iso), (ConvertTo-CorePartitionUtcTicks $null), (ConvertTo-CorePartitionUtcTicks 'garbage'))
}
# sol r4 CP-03 (literal): fresh unchanged marks, two complete rows of finite 1e308 values; a watts-only overflow too
$s308 = $start.Clone(); $s308.before = "26.10.2026,01:00:00,x,30,10,No,No`n"; Set-CpOffset $s308
$w308 = $end.Clone(); $w308.window = "26.10.2026,01:00:01,x,1e308,1e308,No,No`n26.10.2026,01:00:02,x,1e308,1e308,No,No`n"; $w308.windowStartsMidRow = $false
$f308 = Get-CorePartitionFeedSummary $s308 $w308 120
$r.aggregate = @($f308.rows, $f308.pkgWattsMean, $f308.pkgWattsMax, $f308.pkgTempCMean, $f308.pkgTempCMax, $f308.pkgThrottledRows, [string]$f308.reasons['pkgWattsMean'], [string]$f308.reasons['pkgTempCMean'], [string]$f308.reasons['rows'], $f308.pkgTempCAtStart)
$r.aggregateJsonInfinity = ([string]($f308 | ConvertTo-Json -Compress -Depth 4)).Contains('Infinity')
$ww = $w308.Clone(); $ww.window = "26.10.2026,01:00:01,x,70,1e308,No,No`n26.10.2026,01:00:02,x,70,1e308,No,No`n"
$fw = Get-CorePartitionFeedSummary $s308 $ww 120
$r.aggregateWatts = @($fw.pkgWattsMean, $fw.pkgTempCMean, [string]$fw.reasons['pkgWattsMean'], [string]$fw.reasons['pkgTempCMax'])
$sc308 = Get-CorePartitionScalars $helper $f308 4095 1044480 8 $w $null $false @mp
$r.aggregateScalars = @($sc308.pkgWattsMean, $sc308.pkgTempCMean, [string]$sc308.corePartitionNullReasons)
# sol r4 CP-03 (class): a clock reading past the double range, and finite readings whose mean overflows
$r.mhzOverflow = @((Get-CorePartitionEffectiveMHz 1.7e308 100), (Get-CorePartitionEffectiveMHz ([double]::PositiveInfinity) 100), (Get-CorePartitionEffectiveMHz 2500 ([double]::PositiveInfinity)))
$bigS = @{ app = $true; inst = @(0..62 | ForEach-Object { "0,$_" }); freq = @(0..62 | ForEach-Object { 1.7e308 }); perf = @(0..62 | ForEach-Object { 1 }); park = @(0..62 | ForEach-Object { 0 }) }
$csBig = Get-CorePartitionCounterSummary @($bigS, $bigS) ([int64]::MaxValue) 0
$r.counterOverflow = @($csBig.appSamples, $csBig.pcoreMHzMean, ([string]($csBig | ConvertTo-Json -Compress)).Contains('Infinity'))
# sol r4 CP-04: each mark carries its opened handle's file id; a mismatch, or one mark without it (or without a creation time), is a replaced file
$idS = $start.Clone(); $idS.fileId = '0000ABCD-0000000000000001'
$idE = $end.Clone(); $idE.fileId = '0000ABCD-0000000000000002'
$idSame = $end.Clone(); $idSame.fileId = '0000ABCD-0000000000000001'
$crE = $end.Clone(); $crE.created = [int64]639286056000000000
$r.fileId = @([string](Get-CorePartitionFeedSummary $idS $idE 120).reasons['rows'], [string](Get-CorePartitionFeedSummary $start $idSame 120).reasons['rows'],
    (Get-CorePartitionFeedSummary $idS $idSame 120).rows, [string](Get-CorePartitionFeedSummary $start $crE 120).reasons['rows'])
# sol r4 CP-04 (executed): the feed deleted and re-created under its name with the identical prefix plus a replayed 99 W row. NTFS name tunneling
# hands the new file the old creation time, so only the file id tells the two apart.
$ft = Join-Path $env:CP_TMP 'feed-swap.csv'
[IO.File]::WriteAllText($ft, "26.10.2026,01:00:00,x,30,10,No,No`n")
$mt = Read-CorePartitionFeedMark $ft
Remove-Item -LiteralPath $ft
[IO.File]::WriteAllText($ft, "26.10.2026,01:00:00,x,30,10,No,No`n25.10.2026,01:00:01,x,90,99,Yes,No`n")
$et = Read-CorePartitionFeedSince $ft ([int64]$mt.length) ([string]$mt.before)
$st = Get-CorePartitionFeedSummary $mt $et 120
$r.swap = @(([int64]$mt.created -eq [int64]$et.created), $et.exists, $st.rows, $st.pkgWattsMean, [string]$st.reasons['rows'])
$nope = Join-Path $env:CP_TMP 'no-such-feed.csv'
$rm = Read-CorePartitionFeedMark $nope; $rs = Read-CorePartitionFeedSince $nope 0 ''
$r.readerMissing = @($rm.exists, $rs.exists, $rm.ContainsKey('error'), $rs.ContainsKey('error'))
$r | ConvertTo-Json -Depth 6 -Compress
"""

# sol r3 CP-01: the generator's own job text, not a copy. The readiness lines (the helper-reason/flag initialisation and the not-ready rule) come from
# the pre-launch region, the cleanup block is the finally region verbatim, the scalar line is the success region's; the helper is a process double.
CLEANUP_DRIVER = r"""
$src = [IO.File]::ReadAllText($env:CP_GEN) -replace "`r`n", "`n"
$postAt = $src.IndexOf('$cpPost = $cpOpen')
if ($postAt -lt 0) { throw 'no $cpPost region in the generator' }
$b = $src.IndexOf("@'`n", $postAt) + 3
$e = $src.IndexOf("`n'@", $b)
$cleanup = $src.Substring($b, $e - $b)
$preLines = @([regex]::Matches($src.Substring(0, $postAt), '(?m)^(\$corePartitionHelper(Why|NotReady) = .*|if \(\$null -(ne|eq) \$corePartitionHelper -(and|or) -not \$corePartitionHelperLaunch\.ready\).*)$') | ForEach-Object { $_.Value })
if (@($preLines | Where-Object { $_.StartsWith('if ') }).Count -ne 1) { throw "the not-ready rule is not one line: $($preLines -join ' | ')" }
$scalarLine = [regex]::Match($src, '(?m)^\$corePartitionScalars = Get-CorePartitionScalars .*$').Value
if (-not $scalarLine) { throw 'no scalar line in the generator' }
# r14 (sol r13d B1): the cleanup block only builds the record; the success path's region 2 publishes it (its two publication lines, lifted)
$publishLines = @([regex]::Matches($src, '(?m)^(\$cpPublication = Publish-CorePartitionRecord .*|\$corePartitionFeedSummary = \$cpPublication\.feed.*)$') | ForEach-Object { $_.Value })
if ($publishLines.Count -ne 2) { throw "the success path's publication is not two lines: $($publishLines -join ' | ')" }
function Write-JobTrace([string]$Message) { }
function Publish-AttrCudaText { param([string]$Path, [string]$Value) }
function New-AttrCudaDirectory { param([string]$Path) }
# sol r4 CP-05: the publisher double throws as the job's would for an injected IOException, or for a directory sitting at core-partition.json.
function Save-Json {
    param($Object, $Path)
    if ($global:cpPublish -eq 'throw') { throw [IO.IOException]::new('injected publisher IOException') }
    if (Test-Path -LiteralPath $Path -PathType Container) { throw [IO.IOException]::new("'$Path' is a directory") }
    # r13d (Dot 6458932346): the typed unpublished status is not the record; it is captured apart (by value)
    if ((Split-Path -Leaf $Path) -eq 'core-partition-unpublished.json') { $global:cpStatus = $Object | ConvertTo-Json -Depth 30 | ConvertFrom-Json -AsHashtable; return }
    $global:cpSaved = $Object
}
# sol r6 CP-06: the double's exit as the job reads it: exit -> 0, exit-nonzero -> 1, a killed helper -> -1, a failed wait -> not exited (unread).
function New-HelperDouble([string]$Mode) {
    $d = [pscustomobject]@{ Id = 4242; Mode = $Mode; Killed = $false }
    $d | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { param([int]$Ms) if ($this.Mode -eq 'throw') { throw 'wait failed' }; if ($this.Mode -eq 'timeout' -and -not $this.Killed) { return $false }; return $true }
    $d | Add-Member -MemberType ScriptMethod -Name Kill -Value { $this.Killed = $true }
    $d | Add-Member -MemberType ScriptProperty -Name HasExited -Value { $this.Mode -ne 'throw' -and ($this.Mode -ne 'timeout' -or $this.Killed) }
    $d | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { if ($this.Mode -eq 'exit-nonzero') { 1 } elseif ($this.Killed) { -1 } else { 0 } }
    $d
}
# sol r6 CP-06: the per-job key the job hands only to the helper, and the record's HMAC under it (what the helper writes beside the record)
$corePartitionHelperNonce = 'driver-key-00112233445566778899aabbccddeeff'
function Get-CpMac([string]$Json, [string]$Key) { [BitConverter]::ToString([Security.Cryptography.HMACSHA256]::new([Text.Encoding]::UTF8.GetBytes($Key)).ComputeHash([Text.Encoding]::UTF8.GetBytes($Json))).Replace('-', '') }
# sol r6 CP-07: the valid record with one numeric (or flag) field replaced by a non-number, HMAC'd under the job's key
function Set-CpField([string]$Json, [scriptblock]$Edit) { $o = $Json | ConvertFrom-Json; & $Edit $o; $o | ConvertTo-Json -Depth 8 -Compress }
$CorePartitionBenchMask = [int64]4095
$CorePartitionLoadMask = [int64]1044480
$CorePartitionLoadThreads = 8
$CorePartitionHelperMask = [int64]1044480
$record = '{"schema":"mlv-app/core-partition-helper/v1","pid":4242,"topologyCheck":{"ok":true,"reason":null,"pMask":4095,"eMask":1044480},"helperAffinityObserved":1044480,"app":{"pid":5000,"startUtcTicks":639286128040000000,"affinityFirst":4095,"affinityLast":4095},"load":{"seconds":15,"bytes":30000000000,"joined":true},"samples":[{"app":true,"m":1000,"inst":["0,0","0,12"],"freq":[2500,2500],"perf":[160,80],"park":[0,0]}],"instances":[{"pid":5000,"startUtcTicks":639286128040000000,"firstSeenUtcTicks":639286128041000000,"firstMs":4100,"lastSeenUtcTicks":639286128220000000,"goneUtcTicks":639286128222000000,"aliveMs":16000,"goneMs":16200}],"clockSkewMaxMs":0}'
# the runner's result.json: the launched pid and its launch..exit window, as the runner writes them (ISO 'o' strings)
$runnerResult = '{"process":{"id":5000,"startedAtUtc":"' + [DateTime]::new([int64]639286128030000000, [DateTimeKind]::Utc).ToString('o') + '","endedAtUtc":"' + [DateTime]::new([int64]639286128230000000, [DateTimeKind]::Utc).ToString('o') + '"}}'
$cases = @(
    @{ name = 'stop-timeout'; mode = 'timeout'; record = 'valid'; ready = $false },
    @{ name = 'normal-exit'; mode = 'exit'; record = 'valid'; ready = $false },
    @{ name = 'wait-exception'; mode = 'throw'; record = 'valid'; ready = $false },
    @{ name = 'record-unparseable'; mode = 'exit'; record = 'garbage'; ready = $false },
    @{ name = 'record-missing'; mode = 'exit'; record = 'none'; ready = $false },
    @{ name = 'stop-timeout-record-unparseable'; mode = 'timeout'; record = 'garbage'; ready = $false },
    @{ name = 'ready-stop-timeout-control'; mode = 'timeout'; record = 'valid'; ready = $true },
    @{ name = 'ready-normal-exit-control'; mode = 'exit'; record = 'valid'; ready = $true },
    @{ name = 'publish-io-exception'; mode = 'exit'; record = 'valid'; ready = $true; publish = 'throw' },
    @{ name = 'publish-directory'; mode = 'exit'; record = 'valid'; ready = $true; publish = 'directory' },
    @{ name = 'measured-pid-missing'; mode = 'exit'; record = 'valid'; ready = $true; result = 'none' },
    @{ name = 'record-not-the-helpers'; mode = 'exit'; record = 'planted'; ready = $true },
    # sol r6 CP-06 (= adversary A1, literal): the helper's schema and its live pid 4242 (printed on the job's trace line), no HMAC / an HMAC under
    # another key; a genuine record whose bytes were replaced after the helper wrote them; the helper never started (launch pid null) and a record
    # with pid 0; an otherwise valid record from a helper that exited non-zero.
    @{ name = 'planted-live-pid-no-mac'; mode = 'exit'; record = 'planted-live'; ready = $true },
    @{ name = 'planted-live-pid-wrong-key'; mode = 'exit'; record = 'planted-live-wrong-key'; ready = $true },
    @{ name = 'replaced-after-the-helper-wrote'; mode = 'exit'; record = 'replaced'; ready = $true },
    @{ name = 'launch-pid-null-record-pid-0'; mode = 'none'; record = 'pid0'; ready = $true; launchPid = 'null' },
    @{ name = 'helper-exit-nonzero'; mode = 'exit-nonzero'; record = 'valid'; ready = $true },
    # sol r6 CP-07 (= adversary A2, literal): {"schema":...,"pid":"oops"} as planted (no HMAC) and as the helper's own (HMAC'd)
    @{ name = 'pid-oops-planted'; mode = 'exit'; record = 'pid-oops'; ready = $true },
    @{ name = 'pid-oops-macd'; mode = 'exit'; record = 'pid-oops-mac'; ready = $true },
    # r8 A3 (adversary r7 6fac125a A3): Process.Start threw, so no helper object and launch.ready false; the feed has fresh complete rows
    @{ name = 'start-failed-fresh-feed'; mode = 'none'; record = 'none'; ready = $false; launchPid = 'null' })
# sol r6 CP-07: one non-numeric value in each numeric (or flag) field class the job reads from the record
$fieldEdits = [ordered]@{
    'topology-ok' = { param($o) $o.topologyCheck.ok = 'false' }
    'topology-pmask' = { param($o) $o.topologyCheck.pMask = 'oops' }
    'topology-emask' = { param($o) $o.topologyCheck.eMask = 'oops' }
    'helper-affinity' = { param($o) $o.helperAffinityObserved = 'oops' }
    'app-pid' = { param($o) $o.app.pid = 'oops' }
    'app-start' = { param($o) $o.app.startUtcTicks = 'oops' }
    'app-affinity-first' = { param($o) $o.app.affinityFirst = 'oops' }
    'app-affinity-last' = { param($o) $o.app.affinityLast = 'oops' }
    'instance-pid' = { param($o) $o.instances[0].pid = 'oops' }
    'instance-start' = { param($o) $o.instances[0].startUtcTicks = 'oops' }
    'instance-gone' = { param($o) $o.instances[0].goneUtcTicks = 'oops' }
    'load-seconds' = { param($o) $o.load.seconds = 'oops' }
    'load-bytes' = { param($o) $o.load.bytes = 'oops' }
    'sample-app' = { param($o) $o.samples[0].app = 'yes' }
    'sample-freq' = { param($o) $o.samples[0].freq[0] = 'oops' }
    'sample-perf' = { param($o) $o.samples[0].perf[0] = 'oops' }
    'sample-park' = { param($o) $o.samples[0].park[0] = 'oops' }
}
foreach ($k in $fieldEdits.Keys) { $cases += @{ name = "field-$k"; mode = 'exit'; record = 'field'; edit = $fieldEdits[$k]; ready = $true } }
# adversary r5 (40038f92) A2 (literal): another writer's record at the helper's output name
$planted = '{"schema":"not-the-helper-schema","pid":999999,"topologyCheck":{"ok":true,"pMask":4095,"eMask":1044480},"helperAffinityObserved":1044480,"app":{"pid":5000,"startUtcTicks":639286128040000000,"affinityFirst":4095,"affinityLast":4095},"instances":[{"pid":5000,"startUtcTicks":639286128040000000}],"others":[],"load":{"seconds":19,"bytes":38000000000},"samples":[]}'
# adversary r6 A1 (literal): the helper's schema and live pid 4242 with forged app, instances and load
$plantedLive = '{"schema":"mlv-app/core-partition-helper/v1","pid":4242,"topologyCheck":{"ok":true,"pMask":4095,"eMask":1044480},"helperAffinityObserved":1044480,"app":{"pid":5000,"startUtcTicks":639286128040000000,"affinityFirst":4095,"affinityLast":4095},"instances":[{"pid":5000,"startUtcTicks":639286128040000000,"goneUtcTicks":639286128202000000}],"others":[],"load":{"seconds":15,"bytes":30000000000},"samples":[]}'
$out = [ordered]@{}
foreach ($c in $cases) {
  try {
    $dir = Join-Path $env:CP_TMP $c.name
    [void](New-Item -ItemType Directory -Path $dir)
    $Work = $dir; $Pub = $dir
    $corePartitionHelperOut = Join-Path $dir 'core-partition-helper.json'
    $mac = Join-Path $dir 'core-partition-helper.json.mac'
    if ($c.record -eq 'valid') { [IO.File]::WriteAllText($corePartitionHelperOut, $record); [IO.File]::WriteAllText($mac, (Get-CpMac $record $corePartitionHelperNonce)) }
    elseif ($c.record -eq 'garbage') { [IO.File]::WriteAllText($corePartitionHelperOut, '{"topologyCheck":') }
    elseif ($c.record -eq 'planted') { [IO.File]::WriteAllText($corePartitionHelperOut, $planted) }
    elseif ($c.record -eq 'planted-live') { [IO.File]::WriteAllText($corePartitionHelperOut, $plantedLive) }
    elseif ($c.record -eq 'planted-live-wrong-key') { [IO.File]::WriteAllText($corePartitionHelperOut, $plantedLive); [IO.File]::WriteAllText($mac, (Get-CpMac $plantedLive 'a-key-the-job-never-handed-out')) }
    elseif ($c.record -eq 'replaced') { [IO.File]::WriteAllText($mac, (Get-CpMac $record $corePartitionHelperNonce)); [IO.File]::WriteAllText($corePartitionHelperOut, $plantedLive) }
    elseif ($c.record -eq 'pid0') { $j = $record.Replace('"pid":4242', '"pid":0'); [IO.File]::WriteAllText($corePartitionHelperOut, $j); [IO.File]::WriteAllText($mac, (Get-CpMac $j $corePartitionHelperNonce)) }
    elseif ($c.record -eq 'pid-oops') { [IO.File]::WriteAllText($corePartitionHelperOut, '{"schema":"mlv-app/core-partition-helper/v1","pid":"oops"}') }
    elseif ($c.record -eq 'pid-oops-mac') { $j = '{"schema":"mlv-app/core-partition-helper/v1","pid":"oops"}'; [IO.File]::WriteAllText($corePartitionHelperOut, $j); [IO.File]::WriteAllText($mac, (Get-CpMac $j $corePartitionHelperNonce)) }
    elseif ($c.record -eq 'field') { $j = Set-CpField $record $c.edit; [IO.File]::WriteAllText($corePartitionHelperOut, $j); [IO.File]::WriteAllText($mac, (Get-CpMac $j $corePartitionHelperNonce)) }
    $corePartitionStopFile = Join-Path $dir 'core-partition.stop'
    $corePartitionMeasuredFile = Join-Path $dir 'core-partition.measured'
    # sol r4 CP-02: the smoke runner's result.json names the process it launched (the record's bound pid)
    $resultPath = Join-Path $dir 'result.json'
    if ($c.result -ne 'none') { [IO.File]::WriteAllText($resultPath, $runnerResult) }
    $global:cpPublish = $c.publish
    if ($c.publish -eq 'directory') { [void](New-Item -ItemType Directory -Path (Join-Path $dir 'core-partition.json')) }
    $corePartitionFeedPath = Join-Path $dir 'feed.csv'
    [IO.File]::WriteAllText($corePartitionFeedPath, "26.10.2026,01:00:00,x,30,10,No,No`n")
    $corePartitionFeedPreHelper = Read-CorePartitionFeedMark $corePartitionFeedPath
    $corePartitionFeedStart = Read-CorePartitionFeedMark $corePartitionFeedPath
    [IO.File]::AppendAllText($corePartitionFeedPath, "26.10.2026,01:00:01,x,70,45,No,No`n26.10.2026,01:00:02,x,80,55,No,No`n")
    $corePartitionPreHelperUtc = (Get-Date).ToUniversalTime()
    $corePartitionMeasuredLaunchUtc = $corePartitionPreHelperUtc
    $corePartitionErrors = [Collections.Generic.List[string]]::new()
    $corePartitionJob = [ordered]@{ affinityBefore = $null; affinityRequested = '0x00FFF'; affinityApplied = '0x00FFF'; affinityRestored = $null }
    $corePartitionHelperNotReady = $null
    $corePartitionHelperExit = $null; $corePartitionHelperRecord = $null
    # r8 A1: the pre-launch region's (wall, monotonic) pairs at the pre-helper and measured-launch reads (absent before r8)
    $corePartitionClockPairs = [Collections.Generic.List[object]]::new()
    if (Get-Command Get-CorePartitionMonoMs -ErrorAction SilentlyContinue) { foreach ($n in 1, 2) { $corePartitionClockPairs.Add(@([DateTime]::UtcNow.Ticks, (Get-CorePartitionMonoMs))) } }
    $global:cpSaved = $null; $global:cpStatus = $null
    foreach ($l in $preLines) { if (-not $l.StartsWith('if ')) { . ([scriptblock]::Create($l)) } }
    $corePartitionHelper = $(if ($c.mode -ne 'none') { New-HelperDouble $c.mode })
    $corePartitionHelperLaunch = [ordered]@{ pid = $(if ($c.launchPid -ne 'null') { 4242 }); ready = $c.ready; readyWaitMs = 30000 }
    foreach ($l in $preLines) { if ($l.StartsWith('if ')) { . ([scriptblock]::Create($l)) } }
    . ([scriptblock]::Create($cleanup))
    $rawLog = "playback_smoke.start session=1 worker_threads=16`n"
    foreach ($l in $publishLines) { . ([scriptblock]::Create($l)) }
    . ([scriptblock]::Create($scalarLine))
    $s = $corePartitionScalars
    $out[$c.name] = [ordered]@{
        topo = $s.corePartitionTopologyOk; bench = $s.benchAffinityApplied; load = $s.partitionLoadApplied; why = [string]$s.corePartitionNullReasons
        helperWhy = $corePartitionHelperWhy; notReady = [bool]$corePartitionHelperNotReady; killed = $corePartitionHelper.Killed
        pkg = @($s.pkgWattsMean, $s.pkgWattsMax, $s.pkgTempCMean, $s.pkgTempCMax, $s.pkgThrottledRows, $s.pkgTempCAtStart)
        published = $(if ($null -ne $global:cpSaved) { $ps = $global:cpSaved.feed.summary; @($ps.rows, $ps.pkgWattsMean, $ps.pkgWattsMax, $ps.pkgTempCMean, $ps.pkgTempCMax, $ps.pkgThrottledRows, $ps.pkgTempCAtStart, [string]$ps.reasons['pkgWattsMean']) } else { @('not-published') })
        errors = @($corePartitionErrors)
        # core-partition.json carries no refused record, and the summary scalars were computed (the summary line's input)
        publishedHelper = $(if ($null -ne $global:cpSaved) { $null -ne $global:cpSaved.helper } else { 'not-published' })
        scalars = ($null -ne $s -and @($s.Keys).Count -eq 20)
        status = $(if ($null -ne $global:cpStatus) { [ordered]@{ why = $global:cpStatus.why; stage = $global:cpStatus.stage; staleRecordOnDisk = $global:cpStatus.staleRecordOnDisk; errors = @($global:cpStatus.errors) } })
    }
  } catch { $out[$c.name] = [ordered]@{ threw = [string]$_.Exception.Message } }
}
$out | ConvertTo-Json -Depth 6 -Compress
"""


@requires_windows_pwsh
class CorePartitionPureHelperTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="core-partition-feed-")
        cls.addClassCleanup(cls._tmp.cleanup)
        # a file, not -Command: the fixtures outgrew the 32767-char command line in r7
        script = Path(cls._tmp.name) / "fixtures.ps1"
        script.write_text(LIFT + FIXTURES, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def cleanup_cases(self) -> dict:
        """CLEANUP_DRIVER's per-case results, run once per class (the job's own cleanup block and scalar line against process and I/O doubles)."""
        cls = type(self)
        if getattr(cls, "_cleanup", None) is None:
            driver = Path(cls._tmp.name) / "cleanup-driver.ps1"
            driver.write_text(LIFT + CLEANUP_DRIVER, encoding="ascii")
            work = Path(cls._tmp.name) / "cleanup"
            work.mkdir(exist_ok=True)
            proc = run_pwsh(["-File", str(driver)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": str(work)})
            self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
            cls._cleanup = json.loads(proc.stdout.strip().splitlines()[-1])
        return cls._cleanup

    def test_masks(self) -> None:
        self.assertEqual(self.r["mask"], [4095, 1048575, "0x00FFF", "0xFFFFF"])

    def test_the_mask_converter_refuses_a_trailing_line_ending_typed(self) -> None:
        self.assertEqual(self.r["eol"], ["CORE_PARTITION_MASK_FORMAT"] * 4)

    def test_topology_class_check(self) -> None:
        t = self.r["topo"]
        self.assertEqual(t[:3], [True, 4095, 1044480])
        self.assertEqual((t[3], t[4].split(" ")[0]), (False, "bench-mask-not-all-p"))
        self.assertEqual((t[5], t[6].split(" ")[0]), (False, "low-mask-not-all-e"))
        self.assertTrue(t[7], "an A leg (no bench mask) still checks its helper mask and passes on E CPUs")
        self.assertEqual((t[8], t[9].split(" ")[0]), (False, "topology-uniform"))

    def test_effective_mhz(self) -> None:
        self.assertEqual(self.r["mhz"], [4000.0, None, None, None])

    def test_feed_window(self) -> None:
        # the mid-row fragment is dropped, a header row is skipped, CRLF rows parse; the start temperature is the newest row before the launch
        self.assertEqual(self.r["feed"], [3, 50.0, 55.0, 75.0, 80.0, 1, 62.5, 0])
        self.assertEqual(self.r["feedWhole"], 4, "a window that starts on a row boundary keeps its first row")
        self.assertEqual(self.r["rotated"], ["feed-rotated", 62.5])
        self.assertEqual(self.r["stale"], "feed-freshness-unverified", "sol r6 CP-09: rows appended inside a 200 s span may be older than the 120 s limit")
        self.assertEqual(self.r["unparseable"], "feed-unparseable")
        self.assertEqual(self.r["empty"], "feed-no-rows-in-window")
        self.assertEqual(self.r["missing"], ["feed-missing", "feed-missing"])

    def test_counter_summary_counts_app_alive_samples_only(self) -> None:
        self.assertEqual(self.r["counters"], [2, 3500.0, 2250.0, 0.5])

    def test_worker_threads(self) -> None:
        self.assertEqual(self.r["workers"], [12, "worker-threads-line-missing", "run-log-missing"])

    def test_a_replaced_or_over_cap_feed_is_no_evidence_and_an_append_still_is(self) -> None:
        # a plain append (the normal case) is unchanged: the one appended row, no reason
        self.assertEqual(self.r["integrityAppend"], [False, False, 1, 99.0, 0])
        self.assertEqual(self.r["integrityCreated"], "feed-replaced", "a feed whose creation time changed is a different file")
        self.assertEqual(self.r["integrityReplaced"], [True, "feed-replaced"], "different bytes just before the start offset: the file was replaced")
        truncated, reason, wmax = self.r["integrityTruncated"]
        self.assertTrue(truncated)
        self.assertEqual(reason, "feed-window-truncated", "a window over the 2 MiB cap must not report the last row's absence as a 10 W maximum")
        self.assertIsNone(wmax)

    def test_a_helper_not_ready_at_launch_fails_topology_bench_and_load_closed(self) -> None:
        not_ready, control = self.r["notReady"][:4], self.r["notReady"][4:]
        self.assertEqual(not_ready[:3], [False, False, False])
        self.assertIn("corePartitionTopologyOk=helper-not-ready-at-launch", not_ready[3])
        self.assertEqual(control, [True, True, True], "the same record with a ready helper is accepted")
        self.assertEqual(self.r["notReadyFlag"], [False, False, False], "the not-ready flag, not the reason text, holds the criteria closed")

    def test_a_helper_not_ready_at_launch_publishes_no_package_feed_values(self) -> None:
        """opus H2: the late helper's load ran inside the window, so the feed fields are null with a per-field not-ready reason."""
        self.assertEqual(self.r["notReadyFeed"][:6], [None] * 6)
        self.assertEqual(self.r["notReadyFeed"][6:], [50.0, 62.5], "a ready helper still publishes the feed")
        for f in ("pkgWattsMean", "pkgWattsMax", "pkgTempCMean", "pkgTempCMax", "pkgThrottledRows", "pkgTempCAtStart"):
            self.assertIn(f"{f}=helper-not-ready-at-launch", self.r["notReady"][3])

    def test_an_unfinished_last_feed_row_is_not_a_row(self) -> None:
        """sol r4 A3: the end read can land between a row's text and its newline; that row (here its throttle flag cut to 'Y') is not evidence."""
        self.assertEqual(self.r["partialRow"], ["feed-no-rows-in-window", 1, 40.0, 61.0])

    def test_a_non_finite_feed_value_is_unparseable(self) -> None:
        """sol r4 A4: double.TryParse accepts NaN, Infinity and 1e309; the summary must not publish them as package values."""
        self.assertEqual(self.r["nonFinite"], ["feed-unparseable"] * 4)
        self.assertEqual(self.r["nonFiniteStart"], "feed-unparseable")

    def test_launch_readiness_rejection_survives_every_cleanup_outcome(self) -> None:
        """sol r3 CP-01: the job's exact cleanup block (lifted from the generator) run against a helper process double that was not ready at the
        measured launch, then the job's exact scalar line. A late helper that publishes a valid B2 record must never regain the criteria."""
        got = self.cleanup_cases()
        # sol r6 CP-06: a killed helper (exit -1) or one whose exit was never read cannot vouch for its record; that reason is appended too
        first = {
            "stop-timeout": "helper-not-ready-at-launch+helper-killed-after-stop-timeout+helper-exit-nonzero",
            "normal-exit": "helper-not-ready-at-launch",
            "wait-exception": "helper-not-ready-at-launch+helper-exit-unread",
            "record-unparseable": "helper-not-ready-at-launch+helper-record-unparseable",
            "record-missing": "helper-not-ready-at-launch",
            "stop-timeout-record-unparseable": "helper-not-ready-at-launch+helper-killed-after-stop-timeout+helper-record-unparseable",
        }
        for case, why in first.items():
            with self.subTest(case=case):
                c = got[case]
                self.assertEqual([c["topo"], c["bench"], c["load"]], [False, False, False], f"a not-ready helper regained a criterion: {c}")
                self.assertEqual(c["helperWhy"], why, "the first reason is kept, a later cleanup reason is appended")
                self.assertTrue(c["notReady"], c)
                self.assertIn("corePartitionTopologyOk=helper-not-ready-at-launch", c["why"])
                self.assertEqual(c["pkg"], [None] * 6, f"a not-ready helper published package-feed values: {c}")
                self.assertIn("pkgWattsMean=helper-not-ready-at-launch", c["why"])
                # sol r4 A1: core-partition.json's feed summary is held to the same rule as the success-summary scalars. r11 B1: no accepted record
                # carries the app's observed exit, so the window end is unverified too, appended after the not-ready reason
                self.assertEqual(c["published"], [None] * 7 + ["helper-not-ready-at-launch+feed-window-end-unverified"], f"core-partition.json published feed values: {c}")
        self.assertTrue(got["stop-timeout"]["killed"], "the stop-timeout double was killed (the branch under test ran)")
        # sol r6 CP-06: a ready helper the job had to kill no longer vouches for its record (exit -1). r11 B1 (CP-FEED-END-ANCHOR): nor for the
        # app's observed exit, the only independent bound on the feed window's end, so the window rows are unverified evidence (until r11 the
        # window was still published here)
        killed = got["ready-stop-timeout-control"]
        self.assertEqual([killed["topo"], killed["bench"], killed["load"]], [False, False, False], f"a killed helper's record was accepted: {killed}")
        self.assertEqual(killed["helperWhy"], "helper-killed-after-stop-timeout+helper-exit-nonzero")
        self.assertFalse(killed["notReady"])
        self.assertEqual(killed["pkg"][:4], [None] * 4, f"a window end no observed exit bounds was published: {killed}")
        self.assertIn("pkgWattsMean=feed-window-end-unverified", killed["why"])
        self.assertEqual(killed["published"][:3], [None] * 3, f"a window end no observed exit bounds was published: {killed}")
        control = got["ready-normal-exit-control"]
        self.assertEqual([control["topo"], control["bench"], control["load"]], [True, True, True], f"a ready helper that exited 0 with its HMAC'd record is accepted: {control}")
        self.assertIsNone(control["helperWhy"], control)

    def test_summary_scalars(self) -> None:
        b2 = self.r["b2"]
        self.assertEqual(b2[:13], [True, "0x00FFF", "0x00FFF", True, "0xFF000", True, 2.0, 4000.0, 2000.0, 0.0, 16, 50.0, None])
        self.assertEqual(b2[13], len(SCALAR_NAMES), "the scalar set is exactly the summary lines' names")
        self.assertEqual(self.r["a"][:6], ["0xFFFFF", False, None, False, None, None])
        self.assertIn("pcoreMHzMean=no-app-samples", self.r["a"][6])
        self.assertEqual(self.r["moved"], ["0x00FFF/0xFFFFF", False, False], "a mask that moved, or a load under a second, is never applied")
        self.assertFalse(self.r["wrongHelper"], "a load whose helper ran off its mask is not applied")
        none = self.r["none"]
        self.assertEqual(none[:3], [False, None, False])
        for code in ("corePartitionTopologyOk=helper-not-started", "appAffinityObserved=app-not-seen", "pkgWattsMean=feed-missing", "playbackWorkerThreads=run-log-missing"):
            self.assertIn(code, none[3])
        self.assertFalse(self.r["badTopo"][0])
        self.assertIn("corePartitionTopologyOk=topology-uniform", self.r["badTopo"][1])

    def test_the_evidence_is_the_measured_pids_and_a_concurrent_same_path_instance_refuses_it(self) -> None:
        """sol r4 CP-02 (= adversary A1), from its literal: binding, the bound instance's affinity, load totals, samples and scalar acceptance."""
        refused = {
            "r4-bound-4242": "same-path-instance-overlap",
            "bound-5000-beside-4242": "same-path-instance-overlap",
            "pid-unknown": "measured-pid-unknown",
            "window-unknown": "measured-window-unknown",
            "pid-not-observed": "measured-app-not-observed",
            "pid-reused": "measured-pid-ambiguous",
            "helper-bound-another": "helper-app-not-measured-pid",
            # adversary r5 (7760ad24) A1-A3, their literal inputs
            "pre-launch-alive": "same-path-instance-overlap",
            "start-time-overlap": "same-path-instance-overlap",
            "replacement-after-exit": "measured-app-not-observed",
            # adversary r5 (40038f92) A3
            "predecessor-gone-before-launch": "measured-app-not-observed",
        }
        for case, code in refused.items():
            with self.subTest(case=case):
                topo, bench, load, observed, gbps, pcore, why = self.r["measured"][case]
                self.assertEqual([bench, load, observed, gbps, pcore], [False, False, None, None, None], f"evidence not bound to the measured pid was accepted: {why}")
                self.assertTrue(topo, "the host topology is not the app's evidence and stays as checked")
                for field in ("appAffinityObserved", "partitionLoadGBps", "pcoreMHzMean", "ecoreMHzMean", "pcoreParkedSampleFraction"):
                    self.assertIn(f"{field}={code}", why)
        for case in ("probe-then-app-control", "pid-reused-before-window-control"):
            with self.subTest(case=case):
                control = self.r["measured"][case]
                self.assertEqual(control[:6], [True, True, True, "0x00FFF", 2.0, 4000.0], f"a same-path process gone before the measured app started is no overlap: {control}")

    def test_a_wall_clock_step_while_the_helper_watched_refuses_the_overlap_verdict(self) -> None:
        """r8 A1 (adversary r7 6fac125a A1 + the r8 brief's 100 s literal): a backward wall-clock step stamps another same-path process's gone time
        before the measured app's start, so the wall-clock overlap test passes. A wall/monotonic gap over the 1000 ms tolerance (the helper's or the
        job's), or a gap nobody recorded, refuses the verdict with a typed reason; bench and load acceptance are then false."""
        refused = {"step-100s-back": "clock-discontinuity", "step-6s-restored": "clock-discontinuity", "job-step": "clock-discontinuity",
                   "unrecorded": "clock-unverified", "job-unverified": "clock-unverified",
                   # adversary r8 (e1ce216c) A1: under the tolerance the gap widens the overlap test instead
                   "sub-tolerance-step-overlap": "same-path-instance-overlap"}
        for case, code in refused.items():
            with self.subTest(case=case):
                topo, bench, load, observed, gbps, pcore, why = self.r["clock"][case]
                self.assertEqual([bench, load, observed, gbps, pcore], [False, False, None, None, None], f"an overlap verdict under a stepped clock was trusted: {why}")
                for field in ("appAffinityObserved", "partitionLoadGBps", "pcoreMHzMean", "ecoreMHzMean", "pcoreParkedSampleFraction"):
                    self.assertIn(f"{field}={code}", why)
        control = self.r["clock"]["under-tolerance-control"]
        self.assertEqual(control[:6], [True, True, True, "0x00FFF", 2.0, 4000.0], f"a gap under the tolerance with no real overlap is accepted: {control}")
        self.assertEqual(self.r["clockSkew"], [0, 100000, None, None, None], self.r["clockSkew"])

    def test_predecessor_clock_step_an_instance_whose_observed_life_does_not_cover_the_runner_interval_is_refused(self) -> None:
        """CORE-PARTITION-PREDECESSOR-CLOCK-STEP-1 (adversary OPEN A1@40d2259d on #696 r14b; its restatement A1@92715958 on #777): the one recorded
        same-pid instance passed candidate selection on a tolerated clock step and was credited as the runner's app although its observed life did not
        span the runner's launch..exit. The binding is pid plus birth stamp (the helper's app must equal the candidate on both), and the bound instance
        must be first seen within 2 s (plus twice the clock gap) of the runner's launch and seen gone no earlier than 2 s (plus that slack) before the
        runner's exit; otherwise it is refused, typed, and nothing of it is credited."""
        refused = {
            "predecessor-clock-step": "measured-app-gone-before-runner-exit",
            "successor-first-seen-after-exit": "measured-app-seen-after-runner-launch",
            "first-seen-past-tolerance": "measured-app-seen-after-runner-launch",
            "gone-before-tolerance": "measured-app-gone-before-runner-exit",
        }
        for case, code in refused.items():
            with self.subTest(case=case):
                topo, bench, load, observed, gbps, pcore, why, verdict = self.r["step"][case]
                self.assertEqual(verdict, code, f"an instance whose observed life does not cover the runner interval was bound: {self.r['step'][case]}")
                self.assertEqual([bench, load, observed, gbps, pcore], [False, False, None, None, None], f"its evidence was credited: {why}")
                for field in ("appAffinityObserved", "partitionLoadGBps", "pcoreMHzMean", "ecoreMHzMean", "pcoreParkedSampleFraction"):
                    self.assertIn(f"{field}={code}", why)
        for case in ("complete-interval-control", "gone-after-runner-exit-control", "first-seen-in-tolerance-control", "gone-in-tolerance-control"):
            with self.subTest(case=case):
                control = self.r["step"][case]
                self.assertEqual(control[7], "", f"the runner's own instance, observed across its interval, was refused: {control}")
                self.assertEqual(control[:6], [True, True, True, "0x00FFF", 2.0, 4000.0], f"its evidence is credited: {control}")

    def test_the_exit_side_check_uses_the_runners_termination_stamp_and_keeps_every_r1_refusal(self) -> None:
        """r2 (Dot pr-780 S1): the runner's confirmed exit (endedAtUtc - process.exitToEndMs, a monotonic drain duration) replaces endedAtUtc
        (stamped after the stream drain) in the exit-side check only, with the same 2 s tolerance and $slack; the verdict names what it used. An
        exit outside the runner's launch..end window is refused, typed. The overlap test keeps endedAtUtc (adversary 9a2372b7 A1)."""
        s = self.r["stepExit"]
        self.assertIsInstance(s, dict, "Test-CorePartitionMeasuredApp takes no runner termination stamp (-MeasuredExitTicks)")
        refused = {
            "predecessor-clock-step-with-exit-stamp": ("measured-app-gone-before-runner-exit", "exitToEndMs"),
            "successor-with-exit-stamp": ("measured-app-seen-after-runner-launch", ""),
            "gone-before-tolerance-with-exit-stamp": ("measured-app-gone-before-runner-exit", "exitToEndMs"),
            "gone-before-exit-stamp-tolerance": ("measured-app-gone-before-runner-exit", "exitToEndMs"),
            "drained-older-receipt": ("measured-app-gone-before-runner-exit", "endedAtUtc"),
            "exit-stamp-after-end": ("measured-exit-stamp-inconsistent", "exitToEndMs"),
            "exit-stamp-before-launch": ("measured-exit-stamp-inconsistent", "exitToEndMs"),
            "started-before-exit-stamp-control": ("same-path-instance-overlap", ""),
            # adversary 9a2372b7 A1 (literal): 6000 started +19.95 s, before the app's real exit (+20 s); an exit moved to +19.21 s must not hide it
            "adversary-9a2372b7-A1-early-exit": ("same-path-instance-overlap", ""),
            # adversary 6c16f4de advisory A1 (left open, the conservative side): an instance started during the drain is still refused as an overlap
            "drain-only-instance": ("same-path-instance-overlap", ""),
        }
        for case, (code, stamp) in refused.items():
            with self.subTest(case=case):
                observed, gbps, why, verdict, used = s[case]
                self.assertEqual([verdict, used], [code, stamp], s[case])
                self.assertEqual([observed, gbps], [None, None], f"its evidence was credited: {why}")
                self.assertIn(f"appAffinityObserved={code}", why)
        for case in ("drained-bound-on-exit-stamp", "complete-interval-control-with-exit-stamp"):
            with self.subTest(case=case):
                observed, gbps, why, verdict, used = s[case]
                self.assertEqual([observed, gbps, verdict, used], ["0x00FFF", 2.0, "", "exitToEndMs"], s[case])

    def test_a_helper_that_never_started_publishes_no_package_feed_value_through_the_job_cleanup(self) -> None:
        """r8 A3 (adversary r7 6fac125a A3) through the job's own not-ready rule, cleanup block and scalar line: no helper object, fresh feed rows."""
        c = self.cleanup_cases()["start-failed-fresh-feed"]
        self.assertNotIn("threw", c, c)
        self.assertTrue(c["notReady"], f"a helper that never started left the feed open: {c}")
        self.assertEqual(c["helperWhy"], "helper-start-failed+helper-not-started", c)
        self.assertEqual(c["pkg"], [None] * 6, f"the summary published package-feed values: {c}")
        self.assertEqual(c["published"], [None] * 7 + ["helper-not-ready-at-launch+feed-window-end-unverified"], f"core-partition.json published package-feed values: {c}")
        self.assertEqual([c["topo"], c["bench"], c["load"]], [False, False, False], c)

    def test_a_negative_feed_age_is_no_freshness(self) -> None:
        """adversary r5 (40038f92) A4: a backward clock step must not turn a 199 s old feed into package values. r7: freshness is monotonic only,
        so a 200 s window (stepped clock or a future stamp) proves nothing and a 30 s window reads whatever the stamps say."""
        self.assertEqual(self.r["negativeAge"], ["feed-freshness-unverified", None, "feed-freshness-unverified", 1])

    def test_feed_freshness_is_measured_on_the_monotonic_clock(self) -> None:
        """sol r6 CP-09 (= adversary r6 A4), its literal: last write at real +1 s, end read at real +200 s after a 100 s backward UTC step, limit 120 s."""
        m = self.r["monotonic"]
        self.assertEqual(m[:3], [None, None, "feed-freshness-unverified"], f"a feed 199 s old was published as fresh after a backward clock step: {m}")
        self.assertEqual(m[3:6], [1, 45.0, ""], f"a 30 s monotonic window is fresh whatever the wall clock did: {m}")
        for got in m[6:9]:
            self.assertEqual(got, [None, "feed-freshness-unverified"], f"a mark without a usable monotonic baseline proved freshness: {m}")
        self.assertEqual(m[9:], ["feed-stale", "feed-freshness-unverified"], "a feed unchanged for 200 s monotonic is stale; unchanged over 5 s proves nothing")

    def test_no_wall_clock_shape_or_file_swap_makes_an_old_row_fresh(self) -> None:
        """adversary r7 (15b3bbf7) A1 and A2, their literals: a two-way clock step whose endpoints agree, and a feed replaced by a day-old file between
        the pre-helper and start reads; plus a start mark grown only by an unfinished row since the pre-helper read, and its control."""
        a = self.r["adversaryR7"]
        self.assertEqual(a[:3], ["feed-freshness-unverified", None, None], f"A1: a 199 s old row was published: {a}")
        self.assertEqual(a[3:5], [1, 45.0], f"A2: the 20 s window itself is fresh: {a}")
        self.assertEqual(a[5:7], [None, "feed-freshness-unverified"], f"A2: a replaced file's day-old row was the start temperature: {a}")
        self.assertEqual(a[7:], ["feed-freshness-unverified", 20.0], f"only a complete row ending after the pre-helper offset is fresh: {a}")
        # adversary r7 (6fac125a) A2: a bare newline or a header line appended after the pre-helper read proves no new data row
        self.assertEqual(self.r["adversaryR7b"], [None, "feed-freshness-unverified", None, "feed-freshness-unverified", 61.0, ""], self.r["adversaryR7b"])
        # adversary r8 (e1ce216c) A2: an LF that only completes a row already there at the pre-helper read proves no new data
        self.assertEqual(self.r["adversaryR8"], [1, None, "feed-freshness-unverified"], self.r["adversaryR8"])

    def test_one_guarded_parse_reads_every_record_number(self) -> None:
        """sol r6 CP-07: JSON numbers and invariant numeric text parse; text, flags, arrays, fractions, out-of-range and non-finite values do not."""
        self.assertEqual(self.r["number"], [[True, 4242], [True, 4242], [False, None], [False, None], [False, None], [True, 639286128040000000], [False, None],
                                            [False, None], [False, None], [False, None], [False, None], [True, None], [True, 2.5], [False, None],
                                            [True, 9210000000000000000]])

    def test_a_non_numeric_record_value_reaching_a_consumer_never_throws(self) -> None:
        """sol r6 CP-07 sites :4299 :4399 :4404 :4473 :4498 :4501 :4512 :4514, each called directly with a non-number."""
        c = self.r["consumers"]
        self.assertFalse([x for x in c if str(x).startswith("threw")], f"a consumer threw on a non-numeric record value: {c}")
        self.assertEqual(c[:5], ["", "", "", "", "0"], c)
        self.assertEqual(c[5], "helper-record-malformed")
        self.assertTrue(c[6].startswith("False|False|"), c[6])
        self.assertIn("corePartitionTopologyOk=helper-record-malformed", c[6])
        self.assertTrue(c[7].startswith("False|"), c[7])
        self.assertIn("corePartitionTopologyOk=helper-record-malformed", c[7])

    def test_the_record_hmac_is_checked_under_the_jobs_key(self) -> None:
        """sol r6 CP-06: the right key verifies (any hex case, trailing line ending); another key, no MAC, no key or non-hex text does not."""
        self.assertEqual(self.r["mac"], [True, True, True, False, False, False, False])

    def test_a_record_not_provably_the_helpers_own_is_refused(self) -> None:
        """sol r6 CP-06 (= adversary r6 A1), through the job's cleanup block and scalar line: no HMAC or another key's HMAC on a record with the
        helper's schema and live pid, a genuine record's bytes replaced after the helper wrote them, a null launch pid with record pid 0, and a
        non-zero helper exit. Each is refused with a typed reason, every acceptance flag false, core-partition.json still published without it."""
        got = self.cleanup_cases()
        expect = {
            "planted-live-pid-no-mac": "helper-record-not-the-helpers",
            "planted-live-pid-wrong-key": "helper-record-not-the-helpers",
            "replaced-after-the-helper-wrote": "helper-record-not-the-helpers",
            # r8 A3: no helper object at the measured launch is itself not-ready (helper-start-failed), whatever launch.ready says
            "launch-pid-null-record-pid-0": "helper-start-failed+helper-not-started+helper-record-not-the-helpers",
            "helper-exit-nonzero": "helper-exit-nonzero",
        }
        for case, why in expect.items():
            with self.subTest(case=case):
                c = got[case]
                self.assertNotIn("threw", c, c)
                self.assertEqual([c["topo"], c["bench"], c["load"]], [False, False, False], f"a record not provably the helper's was accepted: {c}")
                self.assertEqual(c["helperWhy"], why, c)
                self.assertIn(f"corePartitionTopologyOk={why}", c["why"])
                self.assertIs(c["publishedHelper"], False, f"core-partition.json carried the refused record or was not published: {c}")
                self.assertTrue(c["scalars"], c)

    def test_a_malformed_number_in_the_record_is_a_typed_refusal_and_everything_still_publishes(self) -> None:
        """sol r6 CP-07 (= adversary r6 A2), its literal {"schema":...,"pid":"oops"} (planted and HMAC'd) and one non-number in each numeric (or
        flag) field class of an otherwise valid HMAC'd record: a typed refusal, all flags false, core-partition.json and the summary scalars present."""
        got = self.cleanup_cases()
        cases = {"pid-oops-planted": "helper-record-not-the-helpers", "pid-oops-macd": "helper-record-malformed"}
        cases.update({k: "helper-record-malformed" for k in got if k.startswith("field-")})
        self.assertEqual(len([k for k in cases if k.startswith("field-")]), 17, sorted(got))
        for case, why in cases.items():
            with self.subTest(case=case):
                c = got[case]
                self.assertNotIn("threw", c, f"a malformed record aborted the cleanup: {c}")
                self.assertEqual([c["topo"], c["bench"], c["load"]], [False, False, False], c)
                self.assertEqual(c["helperWhy"], why, c)
                self.assertIs(c["publishedHelper"], False, f"core-partition.json missing or carrying the malformed record: {c}")
                self.assertTrue(c["scalars"], c)

    def test_a_record_another_writer_put_at_the_helpers_name_is_not_the_helpers(self) -> None:
        """adversary r5 (40038f92) A2, its literal record, through the job's cleanup block and scalar line."""
        c = self.cleanup_cases()["record-not-the-helpers"]
        self.assertEqual([c["topo"], c["bench"], c["load"]], [False, False, False], f"a planted helper record was accepted: {c}")
        self.assertEqual(c["helperWhy"], "helper-record-not-the-helpers")
        self.assertIn("corePartitionTopologyOk=helper-record-not-the-helpers", c["why"])

    def test_the_runners_launch_and_exit_times_read_as_utc_ticks(self) -> None:
        """adversary r5 A3: the measured window comes from result.json; a DateTime and its ISO string give the same ticks, absent or unreadable is 0."""
        self.assertEqual(self.r["utcTicks"], [639286128030000000, 639286128030000000, 0, 0])

    def test_finite_feed_rows_whose_mean_overflows_are_a_typed_refusal(self) -> None:
        """sol r4 CP-03 (= adversary A2), its literal rows: both package means, and the success-summary scalars."""
        self.assertEqual(self.r["aggregate"][:6], [None] * 6, f"an overflowing mean published window values: {self.r['aggregate']}")
        self.assertEqual(self.r["aggregate"][6:9], ["feed-aggregate-non-finite"] * 3)
        self.assertEqual(self.r["aggregate"][9], 30.0, "the start temperature (one finite row before the launch) is unaffected")
        self.assertFalse(self.r["aggregateJsonInfinity"], "core-partition.json would carry the string Infinity")
        self.assertEqual(self.r["aggregateWatts"], [None, None, "feed-aggregate-non-finite", "feed-aggregate-non-finite"], "a watts-only overflow refuses the whole window")
        self.assertEqual(self.r["aggregateScalars"][:2], [None, None])
        for f in ("pkgWattsMean", "pkgTempCMean"):
            self.assertIn(f"{f}=feed-aggregate-non-finite", self.r["aggregateScalars"][2])

    def test_counter_readings_never_aggregate_to_a_non_finite_mean(self) -> None:
        """sol r4 CP-03 (class): the clock math and the P/E means."""
        self.assertEqual(self.r["mhzOverflow"], [None, None, None])
        self.assertEqual(self.r["counterOverflow"], [2, None, False])

    def test_a_feed_mark_without_the_same_handle_identity_is_a_replaced_file(self) -> None:
        """sol r4 CP-04 (= adversary A3): file id mismatch, one-sided file id and one-sided creation time are each feed-replaced."""
        self.assertEqual(self.r["fileId"], ["feed-replaced", "feed-replaced", 3, "feed-replaced"])

    def test_a_feed_deleted_and_recreated_under_its_name_supplies_no_window_even_when_its_creation_time_tunnels(self) -> None:
        """sol r4 CP-04, executed through both real readers: the replayed 99 W row is never evidence."""
        tunneled, exists, rows, watts, reason = self.r["swap"]
        self.assertTrue(exists)
        self.assertEqual([rows, watts, reason], [None, None, "feed-replaced"], f"a re-created feed supplied window evidence (creation time tunneled: {tunneled})")
        self.assertEqual(self.r["readerMissing"], [False, False, False, False], "a missing feed is exists=false without an error, from both readers")

    def test_the_feed_readers_take_their_metadata_from_the_opened_handle(self) -> None:
        """sol r4 CP-04: no metadata by path in either reader (the swap between a path lookup and the open is not reachable in a test)."""
        src = lf(GENERATOR.read_text(encoding="utf-8"))
        for name in ("Read-CorePartitionFeedMark", "Read-CorePartitionFeedSince"):
            with self.subTest(reader=name):
                m = re.search(r"(?ms)^function " + re.escape(name) + r"\(.*?^\}$", src)
                self.assertIsNotNone(m)
                body = m.group(0)
                for banned in ("FileInfo", "Get-Item", "Test-Path", "GetCreationTime", "GetLastWriteTime", ".Exists", "LastWriteTimeUtc", "CreationTimeUtc"):
                    self.assertNotIn(banned, body, f"{name} reads metadata by path ({banned})")
                self.assertLess(body.index("[IO.File]::Open("), body.index("Get-CorePartitionFeedHandleInfo $fs"), "the identity is the opened stream's")
                self.assertIn("created = $id.created; fileId = $id.fileId", body)

    def test_a_core_partition_json_publish_failure_clears_every_acceptance_flag(self) -> None:
        """sol r4 CP-05 (= adversary A4): an injected publisher IOException, and a directory at Pub/core-partition.json, through the scalar line."""
        got = self.cleanup_cases()
        control = got["ready-normal-exit-control"]
        self.assertEqual([control["topo"], control["bench"], control["load"]], [True, True, True], f"a published ready run is accepted: {control}")
        for case in ("publish-io-exception", "publish-directory"):
            with self.subTest(case=case):
                c = got[case]
                self.assertEqual(c["published"], "not-published", c)
                self.assertEqual([c["topo"], c["bench"], c["load"]], [False, False, False], f"an unpublished core-partition.json left a flag true: {c}")
                for flag in ("corePartitionTopologyOk", "benchAffinityApplied", "partitionLoadApplied"):
                    self.assertIn(f"{flag}=core-partition-json-unpublished", c["why"])
                self.assertTrue(any(e.startswith("publish: ") for e in c["errors"]), c)
        # r13d (Dot 6458932346, the class of the late errors): the publish error is raised after the record's error snapshot, so a typed status
        # beside it carries it durably (on 51c90c3d it was in memory only). A directory at core-partition.json leaves the status name writable.
        st = got["publish-directory"]["status"]
        self.assertIsNotNone(st, f"a failed publication left no durable status: {got['publish-directory']}")
        self.assertEqual([st["why"], st["stage"], st["staleRecordOnDisk"]], ["core-partition-json-unpublished", "publish", False], st)
        self.assertTrue(any(e.startswith("publish: ") and "is a directory" in e for e in st["errors"]), st)
        # a publisher that refuses every write cannot write the status either: that error is named in memory, nothing is claimed durable
        io = got["publish-io-exception"]
        self.assertIsNone(io["status"], io)
        self.assertIn("unpublished-status: injected publisher IOException", io["errors"], io)
        self.assertIsNone(control["status"], control)

    def test_an_unknown_measured_pid_through_the_job_cleanup_binds_nothing(self) -> None:
        """sol r4 CP-02 through the job's cleanup block: no runner result.json, so no measured pid, so no app evidence is accepted."""
        c = self.cleanup_cases()["measured-pid-missing"]
        self.assertEqual([c["bench"], c["load"]], [False, False], c)
        self.assertIn("appAffinityObserved=measured-pid-unknown", c["why"])
        self.assertTrue(any(e.startswith("measured-pid: ") for e in c["errors"]), c)


# --- the runner's mapping (offline test mode, stub generator) -------------------------------------------------------------------------------
# r9: the Dot items' literals against the generator's own pure consumers (lifted). Each RED case fails on aeacec83; each control passes on both.
R9_PURE = r"""
$L = 639286128000000000
$r = [ordered]@{}
$feed = [ordered]@{ reasons = [ordered]@{} }
$w = @{ value = 16; why = $null }
# r10 B2: as in FIXTURES, a hand-built mark without doneMs completed its read at its stamp, and the end read at the window's end
$cpFeedSummaryImpl = ${function:Get-CorePartitionFeedSummary}
function Get-CorePartitionFeedSummary($Start, $End, [double]$StaleSec, $Base = $null) {
    $s0 = $Start; $e0 = $End
    if ($s0 -is [hashtable] -and $s0.ContainsKey('monoMs') -and -not $s0.ContainsKey('doneMs')) { $s0 = $s0.Clone(); $s0.doneMs = $s0.monoMs }
    if ($e0 -is [hashtable] -and $e0.ContainsKey('monoMs') -and -not $e0.ContainsKey('doneMs')) { $e0 = $e0.Clone(); $e0.doneMs = $e0.monoMs }
    # r11 B1: the app's last observed-alive poll is at the window end (a pre-r11 generator ignores the extra arguments)
    $we = $(if ($null -ne $e0 -and $e0.doneMs -is [ValueType]) { $e0.doneMs } else { 0 })
    & $cpFeedSummaryImpl $s0 $e0 $StaleSec $Base $we 2000 $we
}
# Dot 1 (= adversary r8 aeacec83 A1, literal): B2 masks bench 0x00FFF, load/helper 0xFF000, 8 threads. Helper 4242; app 5000 starts 12:00:03Z, runner
# window 12:00:02.9Z..12:00:23Z. A stop file at 12:00:04.95Z ends the genuine helper's watch; it signs at 12:00:05Z with affinityFirst = affinityLast
# = 4095, load 2 s and positive bytes, the app's goneUtcTicks null, clockSkewMaxMs 0. Control: the same run stopped after the observed exit.
function New-R9Record([string]$Gone, [string]$GoneMs, [string]$AliveMs, [string]$EndedBy, [string]$Samples = '[]') {
    ('{"schema":"mlv-app/core-partition-helper/v1","pid":4242,"topologyCheck":{"ok":true,"reason":null,"pMask":4095,"eMask":1044480},"helperAffinityObserved":1044480,' +
        '"app":{"pid":5000,"startUtcTicks":' + ($L + 30000000) + ',"affinityFirst":4095,"affinityLast":4095},"load":{"seconds":2.0,"bytes":4000000000,"joined":true},"samples":' + $Samples + ',' +
        '"instances":[{"pid":5000,"startUtcTicks":' + ($L + 30000000) + ',"firstSeenUtcTicks":' + ($L + 31000000) + ',"firstMs":3100,"lastSeenUtcTicks":' + ($L + 49000000) + ',"goneUtcTicks":' + $Gone +
        ',"aliveMs":' + $AliveMs + ',"goneMs":' + $GoneMs + ',"affinityFirst":4095,"affinityLast":4095}],"others":[],"clockSkewMaxMs":0,"endedBy":"' + $EndedBy + '"}') | ConvertFrom-Json
}
$mp = @{ MeasuredPid = [int64]5000; MeasuredStartTicks = $L + 29000000; MeasuredEndTicks = $L + 230000000 }
$r.dot1 = [ordered]@{}
foreach ($k in @('stop-while-alive', 'deadline-while-alive', 'endpoint-gap-3400ms', 'full-window-control')) {
    $rec = switch ($k) {
        'stop-while-alive' { New-R9Record 'null' 'null' '4900' 'stop-file' }
        'deadline-while-alive' { New-R9Record 'null' 'null' '4900' 'deadline' }
        # adversary r9 (5592421d) A2 (literal): last alive poll 20000 ms, exit seen at 23400 ms (a descheduled helper); steady clocks
        'endpoint-gap-3400ms' { New-R9Record ([string]($L + 234000000)) '23400' '20000' 'stop-file' }
        'full-window-control' { New-R9Record ([string]($L + 230500000)) '23050' '22950' 'stop-file' }
    }
    $s = Get-CorePartitionScalars $rec $feed 4095 1044480 8 $w $null $false @mp
    $r.dot1[$k] = @($s.benchAffinityApplied, $s.partitionLoadApplied, $s.appAffinityObserved, [string]$s.corePartitionNullReasons, (Test-CorePartitionMeasuredApp $rec 5000 $mp.MeasuredStartTicks $mp.MeasuredEndTicks 0).endpointMs)
}
# Dot 4 (= adversary r8 aeacec83 A4, literal): measured 5000 runs +3..+23 s; the helper saw it alive at 22.95 s (aliveMs), was descheduled, took a sample at
# 24 s still tagged with 5000 (inst 0,0, 2500 MHz at 80 %), and saw it gone at 24.2 s. Control: the same sample taken at 20 s.
$r.dot4 = [ordered]@{}
# The literal's exit seen at 24.2 s is a 1250 ms alive-to-gone gap, which r9 refuses outright (adversary r9 5592421d A2: coverage-endpoint-gap); the
# sub-tolerance variant (exit seen at 23.9 s, the sample at 23.5 s) isolates the sample clip.
foreach ($k in @('post-exit-sample', 'literal-gone-24200', 'in-window-control')) {
    $m = $(switch ($k) { 'post-exit-sample' { 23500 } 'literal-gone-24200' { 24000 } default { 20000 } })
    $gm = $(if ($k -eq 'literal-gone-24200') { 24200 } else { 23900 })
    $smp = '[{"tMs":' + $m + ',"m":' + $m + ',"app":true,"appPid":5000,"inst":["0,0"],"freq":[2500],"perf":[80],"park":[0]}]'
    $s = Get-CorePartitionScalars (New-R9Record ([string]($L + [int64]$gm * 10000)) ([string]$gm) '22950' 'stop-file' $smp) $feed 4095 1044480 8 $w $null $false @mp
    $r.dot4[$k] = @($s.pcoreMHzMean, [string]$s.corePartitionNullReasons)
}
# Dot 2 (Dot literal): an old 34-byte row at byte 0; the pre-helper read saw 100 bytes. The start read stat 200 bytes, the file was truncated under it,
# and the read returned only the old row: an aeacec83 mark keeps length 200 and invents row start 166 (>= 100), so its 99 C start temperature is published.
$old = "25.10.2026,12:00:00,x,99,10,No,No`n"
$base = @{ exists = $true; length = 100; monoMs = [int64]1000; created = 123; fileId = 'same' }
$end = @{ exists = $true; length = 300; monoMs = [int64]9000; created = 123; fileId = 'same'; before = ''; window = "26.10.2026,12:00:08,x,70,45,No,No`n"; windowStartsMidRow = $false; replaced = $false; truncated = $false }
$aeacec83Mark = @{ exists = $true; length = 200; monoMs = [int64]6000; created = 123; fileId = 'same'; before = $old; window = ''; windowStartsMidRow = $false }
# the same short read as an r9 reader reports it: the bytes read (length 34 from offset 0) and shortRead
$r9Mark = @{ exists = $true; length = 34; beforeOffset = 0; shortRead = $true; monoMs = [int64]6000; created = 123; fileId = 'same'; before = $old; window = ''; windowStartsMidRow = $false }
# control: a complete full-length read (134 bytes): the old row, a non-data line, then a new row starting at byte 100
$full = $old + ('x' * 65) + "`n" + "26.10.2026,12:00:05,x,61,40,No,No`n"
$fullMark = @{ exists = $true; length = 134; beforeOffset = 0; shortRead = $false; monoMs = [int64]6000; created = 123; fileId = 'same'; before = $full; window = ''; windowStartsMidRow = $false }
$r.dot2 = [ordered]@{}
foreach ($k in @('aeacec83-mark', 'r9-short-read', 'full-read-control')) {
    $sm = switch ($k) { 'aeacec83-mark' { $aeacec83Mark } 'r9-short-read' { $r9Mark } 'full-read-control' { $fullMark } }
    $x = Get-CorePartitionFeedSummary $sm $end.Clone() 120 $base
    $r.dot2[$k] = @($x.pkgTempCAtStart, [string]$x.reasons['pkgTempCAtStart'])
}
# Dot 2, the real reader: a short read through its byte-read seam (the file truncated to the old row between the stat and the read), and complete
# reads of a small and a >4 KiB file, whose text must be exactly the bytes from beforeOffset to length
$r.dot2Reader = 'absent'
if (Get-Command Read-CorePartitionFeedBytes -ErrorAction SilentlyContinue) {
    $fp = Join-Path $env:CP_TMP 'r9-feed.csv'
    [IO.File]::WriteAllText($fp, $full)
    $impl = ${function:Read-CorePartitionFeedBytes}
    function Read-CorePartitionFeedBytes($Stream, $Buffer, $Count) {
        $tw = [IO.File]::Open($fp, [IO.FileMode]::Open, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete); try { $tw.SetLength(34) } finally { $tw.Dispose() }
        & $impl $Stream $Buffer $Count
    }
    $short = Read-CorePartitionFeedMark $fp
    Remove-Item function:Read-CorePartitionFeedBytes; Set-Item function:Read-CorePartitionFeedBytes $impl
    [IO.File]::WriteAllText($fp, $full)
    $whole = Read-CorePartitionFeedMark $fp
    $sb = [Text.StringBuilder]::new(); for ($i = 0; $i -lt 200; $i++) { [void]$sb.Append("26.10.2026,12:00:00,x,30,10,No,No`n") }
    [IO.File]::WriteAllText($fp, $sb.ToString())
    $big = Read-CorePartitionFeedMark $fp
    $shortSince = $null
    [IO.File]::WriteAllText($fp, $full)
    function Read-CorePartitionFeedBytes($Stream, $Buffer, $Count) {
        $tw = [IO.File]::Open($fp, [IO.FileMode]::Open, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete); try { $tw.SetLength(60) } finally { $tw.Dispose() }
        & $impl $Stream $Buffer $Count
    }
    $shortSince = Read-CorePartitionFeedSince $fp 34 $old
    Remove-Item function:Read-CorePartitionFeedBytes; Set-Item function:Read-CorePartitionFeedBytes $impl
    $r.dot2Reader = [ordered]@{
        short = @($short.length, $short.beforeOffset, $short.shortRead, [string](Test-CorePartitionFeedMarkAccounted $short), [string](Get-CorePartitionFeedSummary $short $end.Clone() 120 $base).reasons['pkgTempCAtStart'])
        whole = @($whole.length, $whole.beforeOffset, $whole.shortRead, [string](Test-CorePartitionFeedMarkAccounted $whole))
        big = @($big.length, $big.beforeOffset, $big.shortRead, [string](Test-CorePartitionFeedMarkAccounted $big), ($big.beforeOffset % 34))
        since = @($shortSince.length, $shortSince.shortRead, [string](Get-CorePartitionFeedSummary $whole $shortSince 120 $base).reasons['rows'])
    }
}
$r | ConvertTo-Json -Depth 6 -Compress
"""


# CORE-PARTITION-PREDECESSOR-CLOCK-STEP-1 r2 (Dot pr-780 S1): the producer chain, end to end. A real app process (python) exits at once, but a child it
# started holds the inherited stdout pipe open for $HoldSec, so the runner's REAL Wait-GuiSmokeProcessBounded drains stdout until then. The runner's
# own finalize text (its Wait-GuiSmokeProcessBounded call through its end stamp) and its own process receipt block are executed as written; the
# receipt goes through JSON to a result.json, the job's own result.json read and its own measured-app call are executed as written, and the helper
# record says what a helper polling at 200 ms would: the app first seen just after its start, seen gone just after its real exit.
EXIT_STAMP_DRIVER = r"""
$ErrorActionPreference = 'Stop'
Import-Module $env:CP_BOUNDARY -Force
$runnerText = [IO.File]::ReadAllText($env:CP_RUNNER) -replace "`r`n", "`n"
$genText = [IO.File]::ReadAllText($env:CP_GEN) -replace "`r`n", "`n"
function Get-Slice([string]$Text, [string]$From, [string]$To) {
    $i = $Text.IndexOf($From); if ($i -lt 0) { throw "slice start not found: $From" }
    $j = $Text.IndexOf($To, $i); if ($j -lt 0) { throw "slice end not found: $To" }
    $Text.Substring($i, $j + $To.Length - $i)
}
$runnerFinalize = Get-Slice $runnerText '$processBoundary = Wait-GuiSmokeProcessBounded' '$endUtc = [datetime]::UtcNow'
$rpI = $runnerText.IndexOf("`n    process = [pscustomobject]@{`n"); if ($rpI -lt 0) { throw 'runner process receipt block not found' }
$rpJ = $runnerText.IndexOf("`n    }`n", $rpI + 1)
$runnerProcess = $runnerText.Substring($rpI + 15, $rpJ + 6 - ($rpI + 15))
$jobRead = Get-Slice $genText '$corePartitionMeasuredPid = [int64]0;' 'catch { $corePartitionErrors.Add("measured-pid: $([string]$_.Exception.Message)") }'
$jobVerdict = Get-Slice $genText 'try { $cpAppVerdict = Test-CorePartitionMeasuredApp ' 'catch { $corePartitionErrors.Add("measured-app: $([string]$_.Exception.Message)") }'
$out = [ordered]@{}
foreach ($case in @(@('drain-held', 3.5, $false), @('drain-held-older-receipt', 3.5, $true), @('no-hold-control', 0.0, $false))) {
    $name = $case[0]; $holdSec = [double]$case[1]; $older = [bool]$case[2]
    $code = if ($holdSec -gt 0) { "import subprocess, sys; print('app-ok', flush=True); subprocess.Popen([sys.executable, '-c', 'import time; time.sleep($holdSec)']); sys.exit(0)" } else { "print('app-ok', flush=True)" }
    # r3: the runner's own launch reads (its wall stamp and, from r3, its monotonic stamp beside it), executed as written
    if ($runnerText.Contains('$startTimestamp = [System.Diagnostics.Stopwatch]::GetTimestamp()')) {
        . ([scriptblock]::Create((Get-Slice $runnerText '$startUtc = [datetime]::UtcNow' '$startTimestamp = [System.Diagnostics.Stopwatch]::GetTimestamp()')))
    } else { $startUtc = [datetime]::UtcNow }
    $psi = [Diagnostics.ProcessStartInfo]::new(); $psi.FileName = $env:CP_PY; $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true
    [void]$psi.ArgumentList.Add('-c'); [void]$psi.ArgumentList.Add($code)
    $process = [Diagnostics.Process]::new(); $process.StartInfo = $psi; [void]$process.Start()
    $stdoutTask = $process.StandardOutput.ReadToEndAsync(); $stderrTask = $process.StandardError.ReadToEndAsync()
    # VENUE-SMOKE-PROCESS-TIMEOUT-BOUND-2 r1: the finalize computes its own wait from the launch stamp and the whole budget (no precomputed remainder),
    # and is handed the wait loop's first exit sighting (-1 = none)
    $effectiveProcessTimeoutMs = 60000; $exitSeenByMs = [double]-1; $captureBindingFailures = @()
    . ([scriptblock]::Create($runnerFinalize))
    $receiptProcess = . ([scriptblock]::Create($runnerProcess))
    if ($older) { foreach ($n in @('exitObservedAtUtc', 'exitToEndMs', 'elapsedMonoMs')) { $receiptProcess.PSObject.Properties.Remove($n) } }
    $resultPath = Join-Path $env:CP_TMP "$name.result.json"
    [IO.File]::WriteAllText($resultPath, ([ordered]@{ process = $receiptProcess } | ConvertTo-Json -Depth 6))
    $appStart = $process.StartTime.ToUniversalTime().Ticks; $appExit = $process.ExitTime.ToUniversalTime().Ticks
    $inst = '{"pid":' + $process.Id + ',"startUtcTicks":' + $appStart + ',"firstSeenUtcTicks":' + ($appStart + 100000) + ',"firstMs":10,"lastSeenUtcTicks":' + $appStart +
        ',"goneUtcTicks":' + ($appExit + 1000000) + ',"aliveMs":10,"goneMs":210,"affinityFirst":4095,"affinityLast":4095,"pinned":true}'
    $corePartitionHelperRecord = ('{"schema":"mlv-app/core-partition-helper/v1","pid":4242,"app":' + $inst + ',"instances":[' + $inst + '],"others":[],"samples":[],"clockSkewMaxMs":0,"monoBaseMs":0,"endedBy":"stop-file"}') | ConvertFrom-Json
    $corePartitionErrors = [System.Collections.Generic.List[string]]::new(); $corePartitionJobClockSkewMs = 0
    . ([scriptblock]::Create($jobRead))
    $cpAppVerdict = @{ why = 'measured-app-unverified' }
    . ([scriptblock]::Create($jobVerdict))
    $out[$name] = [ordered]@{
        why = [string]$cpAppVerdict.why; exitStamp = $cpAppVerdict.exitStamp; errors = @($corePartitionErrors)
        terminationConfirmed = [bool]$processBoundary.terminationConfirmed; stdoutDrained = [bool]$processBoundary.stdoutDrained; stdout = [string]$processBoundary.stdout
        receiptHasExitStamp = ($null -ne $receiptProcess.PSObject.Properties['exitToEndMs'] -and $null -ne $receiptProcess.exitToEndMs)
        receiptHasElapsedMono = ($null -ne $receiptProcess.PSObject.Properties['elapsedMonoMs'] -and $null -ne $receiptProcess.elapsedMonoMs)
        runnerClock = [string]$cpAppVerdict.runnerClock; runnerSkewMs = $cpAppVerdict.runnerSkewMs
        endAfterExitMs = [int](($endUtc.Ticks - $appExit) / 1e4)
        exitObservedAfterExitMs = $(if ($corePartitionMeasuredExitTicks -ne 0) { [int](($corePartitionMeasuredExitTicks - $appExit) / 1e4) } else { $null })
    }
}
# adversary 56b25d8b A2: a receipt whose exitToEndMs is there but is no usable drain (does not parse, negative, longer than launch..end, overflows)
# is refused, never a silent fall back; null (termination never confirmed) falls back. The last case's real app, receipt and helper record.
foreach ($bad in @(@('drain-1e20', 1e20), @('drain-negative', -5.0), @('drain-text', 'abc'), @('drain-over-window', 1e9), @('drain-null', $null))) {
    $crafted = $receiptProcess | ConvertTo-Json -Depth 6 | ConvertFrom-Json
    $crafted.exitToEndMs = $bad[1]
    $resultPath = Join-Path $env:CP_TMP "$($bad[0]).result.json"
    [IO.File]::WriteAllText($resultPath, ([ordered]@{ process = $crafted } | ConvertTo-Json -Depth 6))
    $corePartitionErrors = [System.Collections.Generic.List[string]]::new()
    . ([scriptblock]::Create($jobRead))
    $cpAppVerdict = @{ why = 'measured-app-unverified' }
    . ([scriptblock]::Create($jobVerdict))
    $out[$bad[0]] = @([string]$cpAppVerdict.why, [string]$cpAppVerdict.exitStamp, $corePartitionErrors.Count)
}
# adversary f5182886 A1 (literal), through the job's own result.json read and verdict call: L = 639286128000000000. The runner's 5000 launched at
# L+4 s, its termination was confirmed at L+20 s and its monotonic end read at L+24 s (exitToEndMs 4000; launch..end on the monotonic clock 20000 ms).
# An unsampled UTC excursion lands only on the endedAtUtc read: +5 s stamps L+29 s (derived exit L+25 s, a false gone-before-exit refusal), -5 s
# stamps L+19 s (derived exit L+15 s, before the real one). Both skews are 0 and the helper saw the app gone at L+20.1 s. r3: the runner's wall
# launch..end disagrees with its monotonic launch..end by 5000 ms, over the 1000 ms CLOCK TOLERANCE: clock-discontinuity. Controls: no excursion,
# and an 800 ms excursion (under the tolerance, widened into the slack). A drain with no monotonic launch..end to check it against proves no exit
# (clock-unverified); one that is there but unusable is refused, never a silent fallback.
$advInst = '{"pid":5000,"startUtcTicks":639286128040500000,"firstSeenUtcTicks":639286128042000000,"firstMs":4200,"goneUtcTicks":639286128201000000,"aliveMs":19900,"goneMs":20100,"pinned":true}'
$advRecordJson = '{"schema":"mlv-app/core-partition-helper/v1","pid":4242,"app":{"pid":5000,"startUtcTicks":639286128040500000,"affinityFirst":4095,"affinityLast":4095},"instances":[' + $advInst +
    '],"others":[],"samples":[],"load":{"seconds":15,"bytes":30000000000,"joined":true},"helperAffinityObserved":1044480,"topologyCheck":{"ok":true,"pMask":4095,"eMask":1044480},"clockSkewMaxMs":0,"monoBaseMs":0,"endedBy":"stop-file"}'
$advL = [int64]639286128000000000
foreach ($adv in @(@('adv-f5182886-A1-plus5', 29.0, 20000.0), @('adv-f5182886-A1-minus5', 19.0, 20000.0), @('adv-f5182886-A1-no-excursion-control', 24.0, 20000.0),
        @('adv-f5182886-A1-800ms-control', 24.8, 20000.0), @('adv-f5182886-A1-elapsed-missing', 24.0, 'absent'), @('adv-f5182886-A1-elapsed-null', 24.0, $null),
        @('adv-f5182886-A1-elapsed-text', 24.0, 'abc'), @('adv-f5182886-A1-elapsed-negative', 24.0, -1.0))) {
    $p = [ordered]@{ id = 5000; startedAtUtc = ([datetime]::new($advL + 40000000, [DateTimeKind]::Utc)).ToString('o'); endedAtUtc = ([datetime]::new($advL + [int64]($adv[1] * 1e7), [DateTimeKind]::Utc)).ToString('o'); exitToEndMs = 4000.0 }
    if (-not ($adv[2] -is [string] -and $adv[2] -eq 'absent')) { $p.elapsedMonoMs = $adv[2] }
    $resultPath = Join-Path $env:CP_TMP "$($adv[0]).result.json"
    [IO.File]::WriteAllText($resultPath, ([ordered]@{ process = $p } | ConvertTo-Json -Depth 6))
    $corePartitionHelperRecord = $advRecordJson | ConvertFrom-Json
    $corePartitionErrors = [System.Collections.Generic.List[string]]::new(); $corePartitionJobClockSkewMs = 0
    . ([scriptblock]::Create($jobRead))
    $cpAppVerdict = @{ why = 'measured-app-unverified' }
    . ([scriptblock]::Create($jobVerdict))
    $out[$adv[0]] = @([string]$cpAppVerdict.why, [string]$cpAppVerdict.exitStamp, [string]$cpAppVerdict.runnerClock, $corePartitionErrors.Count)
}
# r3: the runner's monotonic launch stamp is read right after its wall launch stamp, before the app starts
$out.startOrder = @($runnerText.IndexOf('$startUtc = [datetime]::UtcNow'), $runnerText.IndexOf('$startTimestamp = [System.Diagnostics.Stopwatch]::GetTimestamp()'), $runnerText.IndexOf('$process = [System.Diagnostics.Process]::Start($startInfo)'))
# adversary 56b25d8b A1: the runner reads its monotonic end BEFORE its wall end, after the bounded wait
$out.order =@($runnerText.IndexOf('$processBoundary = Wait-GuiSmokeProcessBounded'), $runnerText.IndexOf('$endTimestamp = [System.Diagnostics.Stopwatch]::GetTimestamp()'), $runnerText.IndexOf('$endUtc = [datetime]::UtcNow'))
$out | ConvertTo-Json -Depth 6 -Compress
"""


@requires_windows_pwsh
class CorePartitionRunnerExitStampTests(unittest.TestCase):
    """CORE-PARTITION-PREDECESSOR-CLOCK-STEP-1 r2 (Dot pr-780 S1, hub-verified at bd6f283a): the r1 exit-side check compared the helper's gone stamp
    with the runner's process.endedAtUtc, which the runner stamps only after Wait-GuiSmokeProcessBounded has drained stdout and stderr (up to 15 s
    each). A correctly bound app whose stdout drain ran more than 2 s past its exit was refused. The runner now also records the moment termination
    was confirmed (process.exitObservedAtUtc); the job's exit-side check uses it, says which stamp it used, and falls back to endedAtUtc for an
    older receipt."""

    @classmethod
    def setUpClass(cls) -> None:
        import sys
        cls._tmp = tempfile.TemporaryDirectory(prefix="core-partition-exit-stamp-")
        cls.addClassCleanup(cls._tmp.cleanup)
        driver = Path(cls._tmp.name) / "exit-stamp-driver.ps1"
        driver.write_text(LIFT + EXIT_STAMP_DRIVER, encoding="ascii")
        cls.raw = run_pwsh(["-File", str(driver)], env_extra={
            "CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name, "CP_PY": sys.executable,
            "CP_RUNNER": str(ROOT / "tools" / "profiling" / "run-release-gui-smoke.ps1"),
            "CP_BOUNDARY": str(ROOT / "tools" / "profiling" / "gui-smoke-process-boundary.psm1")}, timeout=180)
        lines = cls.raw.stdout.strip().splitlines()
        cls.r = json.loads(lines[-1]) if cls.raw.returncode == 0 and lines else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the producer chain did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_a_correct_app_whose_stdout_drain_outlasts_the_tolerance_is_bound_on_its_termination_stamp(self) -> None:
        c = self.r["drain-held"]
        # the scenario is real: the app exited, its stdout drained in full, and the runner's endedAtUtc landed more than 2 s (plus margin) after the exit
        self.assertEqual([c["terminationConfirmed"], c["stdoutDrained"], c["stdout"].strip(), c["errors"]], [True, True, "app-ok", []], c)
        self.assertGreater(c["endAfterExitMs"], 2500, f"the drain did not hold endedAtUtc past the 2 s tolerance: {c}")
        self.assertTrue(c["receiptHasExitStamp"], f"the runner's receipt carries no termination stamp: {c}")
        self.assertIsNotNone(c["exitObservedAfterExitMs"], c)
        self.assertLess(c["exitObservedAfterExitMs"], 1000, f"the termination stamp is not the moment the runner saw the exit: {c}")
        self.assertEqual(c["why"], "", f"the runner's own app, observed across its life, was refused because cleanup outlasted the tolerance: {c}")
        self.assertEqual(c["exitStamp"], "exitToEndMs", c)

    def test_an_older_receipt_without_the_termination_stamp_falls_back_to_endedAtUtc_and_says_so(self) -> None:
        c = self.r["drain-held-older-receipt"]
        self.assertFalse(c["receiptHasExitStamp"], c)
        self.assertGreater(c["endAfterExitMs"], 2500, c)
        self.assertEqual(c["why"], "measured-app-gone-before-runner-exit", f"the fallback did not keep the r1 rule: {c}")
        self.assertEqual(c["exitStamp"], "endedAtUtc", f"the verdict does not say which stamp it used: {c}")

    def test_a_drain_that_is_there_but_unusable_is_refused_never_a_silent_fallback(self) -> None:
        """adversary 56b25d8b A2: exitToEndMs that overflows, is negative, does not parse or is longer than the runner's window is refused, typed."""
        for case in ("drain-1e20", "drain-negative", "drain-text", "drain-over-window"):
            with self.subTest(case=case):
                self.assertEqual(self.r[case][:2], ["measured-exit-stamp-inconsistent", "exitToEndMs"], self.r[case])
        self.assertEqual(self.r["drain-null"], ["", "endedAtUtc", 0], "termination never confirmed (null) falls back to endedAtUtc")

    def test_the_runner_reads_its_monotonic_end_before_its_wall_end(self) -> None:
        """adversary 56b25d8b A1: a delay between the two end reads can only shorten exitToEndMs, so the derived exit never moves before the real one."""
        wait, mono, wall = self.r["order"]
        self.assertTrue(0 <= wait < mono < wall, self.r["order"])
    def test_a_wall_clock_excursion_on_the_runners_end_read_is_a_clock_discontinuity(self) -> None:
        """adversary f5182886 A1 (literal): an unsampled +5 s / -5 s UTC excursion that lands only on the runner's endedAtUtc read moved the derived
        exit (endedAtUtc - exitToEndMs) to a false refusal / before the real exit. The runner's wall launch..end now has to agree with its monotonic
        launch..end (process.elapsedMonoMs) within the 1000 ms CLOCK TOLERANCE; over it the verdict is clock-discontinuity."""
        for case in ("adv-f5182886-A1-plus5", "adv-f5182886-A1-minus5"):
            with self.subTest(case=case):
                self.assertEqual(self.r[case][0], "clock-discontinuity", self.r[case])
                self.assertEqual(self.r[case][3], 0, self.r[case])
        for case in ("adv-f5182886-A1-no-excursion-control", "adv-f5182886-A1-800ms-control"):
            with self.subTest(case=case):
                self.assertEqual(self.r[case], ["", "exitToEndMs", "verified", 0], f"the runner's own app under a checked runner clock was refused: {self.r[case]}")

    def test_a_drain_with_no_runner_clock_check_proves_no_exit(self) -> None:
        """r3: exitToEndMs without the runner's monotonic launch..end (missing or null) is clock-unverified for the exit-side check, labelled; a
        value that is there but unusable is refused, never a silent fallback."""
        for case in ("adv-f5182886-A1-elapsed-missing", "adv-f5182886-A1-elapsed-null"):
            with self.subTest(case=case):
                self.assertEqual(self.r[case], ["clock-unverified", "exitToEndMs", "unverified", 0], self.r[case])
        for case in ("adv-f5182886-A1-elapsed-text", "adv-f5182886-A1-elapsed-negative"):
            with self.subTest(case=case):
                self.assertEqual(self.r[case][0], "clock-unverified", self.r[case])
                self.assertEqual(self.r[case][2], "unusable", self.r[case])

    def test_the_runner_records_its_monotonic_launch_to_end_and_the_job_checks_it(self) -> None:
        """r3: the real producer chain: the runner's receipt carries elapsedMonoMs, read right after its wall launch stamp, and the job checks it."""
        launch, mono, start = self.r["startOrder"]
        self.assertTrue(0 <= launch < mono < start, self.r["startOrder"])
        for case in ("drain-held", "no-hold-control"):
            with self.subTest(case=case):
                c = self.r[case]
                self.assertTrue(c["receiptHasElapsedMono"], c)
                self.assertEqual(c["runnerClock"], "verified", c)
                self.assertLess(c["runnerSkewMs"], 1000, c)
        self.assertFalse(self.r["drain-held-older-receipt"]["receiptHasElapsedMono"])
        self.assertEqual(self.r["drain-held-older-receipt"]["runnerClock"], "unverified", "the older-receipt fallback does not say its runner clock is unchecked")

    def test_an_app_with_no_held_drain_is_bound_control(self) -> None:
        c = self.r["no-hold-control"]
        self.assertEqual([c["terminationConfirmed"], c["stdoutDrained"], c["stdout"].strip(), c["errors"]], [True, True, "app-ok", []], c)
        self.assertLess(c["endAfterExitMs"], 2000, c)
        self.assertEqual(c["why"], "", c)


@requires_windows_pwsh
class CorePartitionR9Tests(unittest.TestCase):
    """r9 (Dot record a65f1786 = adversary r8 aeacec83 A1, A2, A4): the literals against the generator's own pure consumers and readers."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="core-partition-r9-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "r9.ps1"
        script.write_text(LIFT + R9_PURE, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_a_record_whose_watch_ended_before_the_runners_exit_is_refused_typed(self) -> None:
        """Dot 1 (= adversary r8 aeacec83 A1): a genuinely authenticated record whose app exit the helper never observed does not cover the runner's
        window, so bench and load acceptance are false with a typed coverage reason; the full-window control stays accepted."""
        for case, code in (("stop-while-alive", "coverage-stop-before-runner-exit"), ("deadline-while-alive", "coverage-ended-before-runner-exit"),
                           ("endpoint-gap-3400ms", "coverage-endpoint-gap")):
            with self.subTest(case=case):
                bench, load, observed, why, _endpoint = self.r["dot1"][case]
                self.assertEqual([bench, load, observed], [False, False, None], f"a record that did not cover the window was accepted: {why}")
                for field in ("appAffinityObserved", "partitionLoadGBps", "pcoreMHzMean"):
                    self.assertIn(f"{field}={code}", why)
        self.assertEqual(self.r["dot1"]["full-window-control"][:3], [True, True, "0x00FFF"], self.r["dot1"]["full-window-control"])
        # adversary r9 (5592421d) A2: the published endpoint bound is the observed gap (100 ms here), and 3400 ms is reported, not hidden
        self.assertEqual(self.r["dot1"]["full-window-control"][4], 100, self.r["dot1"])
        self.assertEqual(self.r["dot1"]["endpoint-gap-3400ms"][4], 3400, self.r["dot1"])

    def test_a_sample_taken_after_the_last_poll_that_saw_the_app_alive_is_not_the_apps(self) -> None:
        """Dot 4 (= adversary r8 aeacec83 A4): a sample after the 22.95 s alive poll is excluded (23.5 s, exit seen at 23.9 s); the literal (sample 24 s,
        exit seen 24.2 s) is refused outright by its 1250 ms alive-to-gone gap; the in-window control counts."""
        self.assertEqual(self.r["dot4"]["post-exit-sample"][0], None, self.r["dot4"])
        self.assertIn("pcoreMHzMean=no-app-samples", self.r["dot4"]["post-exit-sample"][1])
        self.assertEqual(self.r["dot4"]["literal-gone-24200"][0], None, self.r["dot4"])
        self.assertIn("pcoreMHzMean=coverage-endpoint-gap", self.r["dot4"]["literal-gone-24200"][1])
        self.assertEqual(self.r["dot4"]["in-window-control"][0], 2000.0, self.r["dot4"])

    def test_a_short_or_torn_feed_read_is_a_typed_not_ready_never_a_row_position(self) -> None:
        """Dot 2 (= adversary r8 aeacec83 A2, the Dot literal): no start temperature from a mark whose text does not reach its length; the r9 reader's
        short read is typed; a complete full-length read still publishes."""
        self.assertEqual(self.r["dot2"]["aeacec83-mark"], [None, "feed-mark-torn"], self.r["dot2"])
        self.assertEqual(self.r["dot2"]["r9-short-read"], [None, "feed-short-read"], self.r["dot2"])
        self.assertEqual(self.r["dot2"]["full-read-control"], [61.0, ""], self.r["dot2"])

    def test_the_feed_readers_describe_only_the_bytes_they_read(self) -> None:
        """Dot 2 siblings (Read-CorePartitionFeedMark / Read-CorePartitionFeedSince): a file truncated between the stat and the read gives a mark of the
        bytes read, flagged shortRead and typed feed-short-read; complete reads account for every byte from beforeOffset to length."""
        rd = self.r["dot2Reader"]
        self.assertNotEqual(rd, "absent", "the readers have no byte-read seam")
        self.assertEqual(rd["short"], [34, 0, True, "feed-short-read", "feed-short-read"], rd)
        self.assertEqual(rd["whole"], [134, 0, False, ""], rd)
        self.assertEqual(rd["big"][0], 6800, rd)
        self.assertEqual(rd["big"][2:], [False, "", 0], f"a >4 KiB mark's text does not start on a row boundary or does not add up: {rd}")
        self.assertEqual(rd["since"][:2], [60, True], rd)
        self.assertEqual(rd["since"][2], "feed-short-read", rd)


# r10 (sol r9 key on 8cf7e883, B1-B4; hub ruling HUB-TICK 20261027T1112Z): each blocker's literal against the generator's own consumers, readers,
# helper body and load class. Each RED case fails on 8cf7e883; each control passes on both.
R10_PURE = r"""
$L = 639286128000000000
$r = [ordered]@{}
$feed = [ordered]@{ reasons = [ordered]@{} }
$w = @{ value = 16; why = $null }
$mp = @{ MeasuredPid = [int64]5000; MeasuredStartTicks = $L + 29000000; MeasuredEndTicks = $L + 230000000 }
# seconds after L: start, first seen, last alive, seen gone (monotonic ms = seconds x 1000; no clock step unless a case says so)
function New-R10Inst([int]$ProcId, $Start, [double]$First, [double]$Last, [double]$Gone, $FirstMs = 'auto') {
    $fm = $(if ($FirstMs -eq 'auto') { [string][int64]($First * 1000) } elseif ($null -eq $FirstMs) { 'null' } else { [string]$FirstMs })
    '{"pid":' + $ProcId + ',"startUtcTicks":' + ($L + [int64]($Start * 1e7)) + ',"firstSeenUtcTicks":' + ($L + [int64]($First * 1e7)) + ',"firstMs":' + $fm + ',"lastSeenUtcTicks":' + ($L + [int64]($Last * 1e7)) +
        ',"goneUtcTicks":' + ($L + [int64]($Gone * 1e7)) + ',"aliveMs":' + [int64]($Last * 1000) + ',"goneMs":' + [int64]($Gone * 1000) + ',"affinityFirst":4095,"affinityLast":4095}'
}
$app = New-R10Inst 5000 3 3.1 22.95 23.05
function New-R10Record([string[]]$Inst, [string]$Load = '{"seconds":19.8,"bytes":39600000000,"joined":true}', [string]$App = $app) {
    ('{"schema":"mlv-app/core-partition-helper/v1","pid":4242,"topologyCheck":{"ok":true,"reason":null,"pMask":4095,"eMask":1044480},"helperAffinityObserved":1044480,' +
        '"app":' + $App + ',"load":' + $Load + ',"samples":[],"instances":[' + ($Inst -join ',') + '],"others":[],"clockSkewMaxMs":0,"endedBy":"stop-file"}') | ConvertFrom-Json
}
# B3 (sol r9 B3, literal): measured 5000 runs real 3..23 s. Between the real 4.9 / 5.1 s polls UTC is advanced 3600 s, PID 6000 starts at real 5 s, and UTC
# is restored, so 6000's start stamp is L+3605 s while the 5.1 s poll first saw it at L+5.1 s; it stays observed until real 10 s. Sampled skew 0.
$r.b3 = [ordered]@{}
$b3 = [ordered]@{
    'utc-step-hides-overlap' = @($app, (New-R10Inst 6000 3605 5.1 9.9 10))
    # wall stamps all consistent and after the app, but the monotonic first sight and last alive poll say 6000 was observed while the app was alive
    'monotonic-concurrent-wall-disjoint' = @($app, (New-R10Inst 6000 24 24.1 29.9 30 5100).Replace('"aliveMs":29900', '"aliveMs":9900').Replace('"goneMs":30000', '"goneMs":10000'))
    'first-sight-unrecorded' = @($app, (New-R10Inst 6000 0.5 0.6 1.9 2 $null))
    'no-step-no-overlap-control' = @($app, (New-R10Inst 6000 0.5 0.6 1.9 2))
}
foreach ($k in $b3.Keys) {
    $s = Get-CorePartitionScalars (New-R10Record $b3[$k]) $feed 4095 1044480 8 $w $null $false @mp
    $r.b3[$k] = @($s.benchAffinityApplied, $s.partitionLoadApplied, [string]$s.corePartitionNullReasons)
}
# B4 (sol r9 B4): the measured app's load session as the helper's Halt() reported it
$r.b4 = [ordered]@{}
foreach ($k in @('not-joined', 'join-unrecorded', 'joined-control')) {
    $ld = switch ($k) { 'not-joined' { '{"seconds":19.8,"bytes":39600000000,"joined":false}' } 'join-unrecorded' { '{"seconds":19.8,"bytes":39600000000}' } default { '{"seconds":19.8,"bytes":39600000000,"joined":true}' } }
    $s = Get-CorePartitionScalars (New-R10Record @($app) $ld) $feed 4095 1044480 8 $w $null $false @mp
    $r.b4[$k] = @($s.benchAffinityApplied, $s.partitionLoadApplied, $s.partitionLoadGBps, [string]$s.corePartitionNullReasons)
}
# B2 (sol r9 B2, literal): same file; start mark read at mono 1000; the smoke ends at 21000; the end reader stamps 21000 but its Length and read are
# delayed until 141000, and a 99 W / 99 C row appended at 140000 is in its window. Variants: the window row appended at 2000 (139 s old at the read);
# a 40 s delay (inside the 120 s staleness limit). Control: the read completes 500 ms after the smoke end. r11: the helper saw the app alive at 20900
# (a pre-r11 generator ignores that argument).
$row = "26.10.2026,12:02:20,x,99,99,Yes,Yes`n"
$s2 = @{ exists = $true; length = 34; beforeOffset = 0; shortRead = $false; monoMs = [int64]1000; doneMs = [int64]1000; created = 123; fileId = 'same'; before = "26.10.2026,12:00:00,x,30,10,No,No`n"; window = ''; windowStartsMidRow = $false }
$b2b = @{ exists = $true; length = 0; monoMs = [int64]500; doneMs = [int64]500; created = 123; fileId = 'same' }
function New-R10End([int64]$Done, [string]$Window = $row) { @{ exists = $true; length = 34 + $Window.Length; monoMs = [int64]21000; doneMs = $Done; created = 123; fileId = 'same'; before = ''; window = $Window; windowStartsMidRow = $false; replaced = $false; truncated = $false; shortRead = $false } }
$r.b2 = [ordered]@{}
$b2 = [ordered]@{
    'read-delayed-to-141000' = (New-R10End 141000)
    'stale-row-read-at-141000' = (New-R10End 141000 "26.10.2026,12:00:01,x,99,99,Yes,Yes`n")
    'read-delayed-40s' = (New-R10End 61000)
    'in-window-control' = (New-R10End 21500 "26.10.2026,12:00:10,x,61,40,No,No`n")
}
foreach ($k in $b2.Keys) {
    $x = Get-CorePartitionFeedSummary $s2 $b2[$k] 120 $b2b 21000 2000 20900
    $r.b2[$k] = @($x.rows, $x.pkgWattsMean, $x.pkgTempCMax, [string]$x.reasons['rows'])
}
# the start mark's freshness runs to its read's completion too: stamped at 2000 (row appended after the pre-helper read), completed at 200000
$late = $s2.Clone(); $late.monoMs = [int64]2000; $late.doneMs = [int64]200000; $late.length = 34; $late.beforeOffset = 0
$lb = @{ exists = $true; length = 0; monoMs = [int64]1000; created = 123; fileId = 'same' }
$x = Get-CorePartitionFeedSummary $late (New-R10End 21500 "26.10.2026,12:00:10,x,61,40,No,No`n") 120 $lb 21000 2000 20900
$ok = $late.Clone(); $ok.doneMs = [int64]2100
$y = Get-CorePartitionFeedSummary $ok (New-R10End 21500 "26.10.2026,12:00:10,x,61,40,No,No`n") 120 $lb 21000 2000 20900
$r.b2Start = @($x.pkgTempCAtStart, [string]$x.reasons['pkgTempCAtStart'], $y.pkgTempCAtStart, [string]$y.reasons['pkgTempCAtStart'])
# the readers: a read delayed 1500 ms after its stamp (through the byte-read seam) carries a completion time at least 1500 ms after the stamp
$r.b2Reader = 'absent'
$fp = Join-Path $env:CP_TMP 'r10-feed.csv'
[IO.File]::WriteAllText($fp, "26.10.2026,12:00:00,x,30,10,No,No`n26.10.2026,12:00:01,x,31,11,No,No`n")
$impl = ${function:Read-CorePartitionFeedBytes}
function Read-CorePartitionFeedBytes($Stream, $Buffer, $Count) { Start-Sleep -Milliseconds 1500; & $impl $Stream $Buffer $Count }
$m1 = Read-CorePartitionFeedMark $fp
$m2 = Read-CorePartitionFeedSince $fp 34 "26.10.2026,12:00:00,x,30,10,No,No`n"
$r.b2Reader = @(@($m1.ContainsKey('doneMs'), ($m1.doneMs - $m1.monoMs)), @($m2.ContainsKey('doneMs'), ($m2.doneMs - $m2.monoMs)))
$r | ConvertTo-Json -Depth 6 -Compress
"""

# The helper body and its three spliced functions, lifted from the generator by AST (the job's own source; no job is generated).
HELPER_SOURCE = r"""
$tk = $null; $er = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($env:CP_GEN, [ref]$tk, [ref]$er)
$fn = @{}; foreach ($f in $ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true)) { $fn[$f.Name] = $f.Extent.Text }
$hb = ($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -eq '$corePartitionHelperBody' }, $true) | Select-Object -First 1).Right.Expression.Value
# the sha256 of the three spliced functions and the helper body with its counter category stubbed, CRLF read as LF: the drivers that run that text on a counted
# clock allow only it
$cpHelperPin = 'C76B82AD388FBE82877A3F1EADF09DF6EE8FE5CAC5EE2604E78B5F0B6CBAF279'
"""

# CORE-PARTITION-R10-B1-ENDPOINT-GAP-1 r3: the lifted text (the three functions, then the body, as the generator splices them) against the helper a generated
# job runs (CP_EMITTED). The lifted side gets the generator's line filter (indentation, blank and whole-line comment lines dropped); the spaces it drops
# around '=' do not change a token.
EMITTED_HELPER_CHECK = HELPER_SOURCE + r"""
function Get-CpTokens([string]$Text) {
    $t = $null; $e = $null
    [void][System.Management.Automation.Language.Parser]::ParseInput($Text, [ref]$t, [ref]$e)
    if (@($e).Count) { throw "$(@($e).Count) parse error(s)" }
    @($t | ForEach-Object { if ($_.Kind -eq 'NewLine') { 'NewLine' } else { "$($_.Kind) $($_.Text.Replace("`r`n", "`n"))" } })
}
$lifted = (@('Format-CorePartitionMask', 'Get-CorePartitionTopology', 'Test-CorePartitionMaskClass') | ForEach-Object { $fn[$_] }) -join "`n"
$lifted = $lifted + "`n" + $hb
$lifted = @($lifted -split "\r?\n" | ForEach-Object { $_.TrimStart() } | Where-Object { $_ -ne '' -and -not $_.StartsWith('#') }) -join "`n"
foreach ($a in 'Start-Sleep -m 200', "'OrdinalIgnoreCase'") { if (-not $lifted.Contains($a)) { throw "the helper changed shape (the mutant anchor $a)" } }
$want = (Get-CpTokens $lifted) -join "`n"
$got = Get-CpTokens ([IO.File]::ReadAllText($env:CP_EMITTED))
# Ordinal, never -ceq: that is a culture comparison, which ignores a soft hyphen or a zero-width character inside a string.
function Test-CpSame($Tokens) { [string]::Equals(($Tokens -join "`n"), $want, [StringComparison]::Ordinal) }
$mutants = @($lifted.Replace('Start-Sleep -m 200', 'Start-Sleep -m 2e3'))
foreach ($c in 0x00AD, 0x200B, 0x200D, 0xFEFF) { $mutants += $lifted.Replace("'OrdinalIgnoreCase'", "'Ordinal" + [char]$c + "IgnoreCase'") }
[ordered]@{ tokens = @($got).Count; emitted = (Test-CpSame $got); mutants = $mutants.Count
    accepted = @($mutants | Where-Object { Test-CpSame (Get-CpTokens $_) }).Count } | ConvertTo-Json -Compress
"""

# The one line of a generated job that hands the helper its payload (adversary 03aa2d05 A1).
HELPER_LAUNCH = ('$cpPsi = [Diagnostics.ProcessStartInfo]::new("$env:ProgramFiles\\PowerShell\\7\\pwsh.exe", "-NoLogo -NoProfile -NonInteractive '
                 '-ExecutionPolicy Bypass -EncodedCommand $CorePartitionHelperEncoded")')


# Every line of a generated job that names the start info, in order, as the generator emits them: the same for every partition arm.
HELPER_START_INFO_LINES = [
    HELPER_LAUNCH,
    "$cpPsi.UseShellExecute = $false",
    "$cpPsi.CreateNoWindow = $true",
    "$cpPsi.Environment['MLV_CP_EXE'] = $exePath",
    "$cpPsi.Environment['MLV_CP_STOP'] = $corePartitionStopFile",
    "$cpPsi.Environment['MLV_CP_READY'] = $corePartitionReadyFile",
    "$cpPsi.Environment['MLV_CP_LAUNCH'] = $corePartitionLaunchFile",
    "$cpPsi.Environment['MLV_CP_MEASURED'] = $corePartitionMeasuredFile",
    "$cpPsi.Environment['MLV_CP_OUT'] = $corePartitionHelperOut",
    "$cpPsi.Environment['MLV_CP_BENCH'] = [string]$CorePartitionBenchMask",
    "$cpPsi.Environment['MLV_CP_LOAD'] = [string]$CorePartitionLoadMask",
    "$cpPsi.Environment['MLV_CP_HELPER'] = [string]$CorePartitionHelperAffinity",
    "$cpPsi.Environment['MLV_CP_THREADS'] = [string]$CorePartitionLoadThreads",
    "$cpPsi.Environment['MLV_CP_NONCE'] = $corePartitionHelperNonce",
    "$cpPsi.Environment['MLV_CP_DEADLINE_MS'] = [string][int64](30000 + [double]$SmokeProcessTimeoutMs + 60000)",
    "$corePartitionHelper = [Diagnostics.Process]::Start($cpPsi)",
]


def helper_launch_faults(job: str) -> list[str]:
    """Why a generated job may not hand its helper the payload it was emitted with. An allow-list (sol r3 on 81a1c34c: a list of refused rewrites
    always has one more spelling): the lines naming the payload variable, and the lines naming the start info (any letter case; backticks are dropped
    to ask that question only), must be exactly the emitted ones, in order, compared as written but for leading and trailing blanks.
    A line that reaches either without writing its name out (one built at run time, Get-Variable ('cp' + 'Psi'), or a wildcard) stays outside."""
    def naming(name: str) -> list[str]:
        return [line.strip(" \t") for line in job.split("\n") if name in line.replace("`", "").casefold()]

    faults = []
    # The literal's value is the payload itself, which the caller compares with the lifted helper.
    payload = [re.sub(r"^(\$CorePartitionHelperEncoded = )'[A-Za-z0-9+/=]+'$", r"\1<payload>", line) for line in naming("corepartitionhelperencoded")]
    if payload != ["$CorePartitionHelperEncoded = <payload>", HELPER_LAUNCH]:
        faults.append("the lines that name the payload variable changed")
    if naming("cppsi") != HELPER_START_INFO_LINES:
        faults.append("the lines that name the start info changed")
    return faults


# r10 B1 (sol r9 B1), the real helper body with a process double for the measured app (never MLVApp) and a stub counter category (the counters are not
# under test; a real read can take hundreds of ms inside a poll). 2.5 s after its first sighting the double's affinity read, which the helper makes after
# the liveness query that saw it alive, either returns at once (tight: the control) or stalls 1500 ms (delayed: a descheduled helper); the app exits
# 100 ms into that read. Its exit, once a poll observes it, writes the measured pid and the stop file, as the job does after the runner.
B1_DRIVER = HELPER_SOURCE + r"""
$cat = "[Diagnostics.PerformanceCounterCategory]::new('Processor Information')"
if (-not $hb.Contains($cat)) { throw 'the helper no longer reads the Processor Information category (the stub anchor)' }
$hb = $hb.Replace($cat, '$cpFakeCat')
# CORE-PARTITION-R10-B1-ENDPOINT-GAP-1: the helper runs on a counted clock (New-CpWatch and Get-CpNow in the prelude), which only a Start-Sleep moves, by
# exactly what it asked for: the helper's own poll sleep and the pauses this fixture injects. So its stamps and its verdict are the polls and stalls it
# decided on, and time the host takes from it is in neither.
# A clock read or wait the counted clock does not count would let uncounted time back in, and a list of refused ones always has one more spelling (a quoted
# .'Join'(), a second stopwatch, the poll sleep inside a loop, a busy loop with no call at all: adversary 27cdb2ef A1-A3). So the helper's generator text,
# the three spliced functions (one of them could redefine Start-Sleep) and the body, is allowed only as it is: it must hash to the pin below, and it is
# checked before any fixture-only hold is added. Only CRLF is read as LF: a lone CR ends a PowerShell line, so it stays in the text (adversary ea7fcedd
# A1, A3). A change to any of the four is refused here: check that every wait and clock read it adds is one the counted clock counts, then pin the digest
# the refusal prints.
# $cpCounted $false leaves the helper on the host's clocks, for a test of those clocks themselves (R11_HELPER_BASE_DRIVER).
$cpCounted = $true
$cpFns = (@('Format-CorePartitionMask', 'Get-CorePartitionTopology', 'Test-CorePartitionMaskClass') | ForEach-Object { $fn[$_] }) -join "`n"
if ($cpCounted) {
    $hbSha = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes(($cpFns + "`n" + $hb).Replace("`r`n", "`n"))))
    if ($hbSha -cne $cpHelperPin) { throw "the helper body is not the pinned one (sha256 $hbSha)" }
    $hb = ($hb -replace '\[DateTime\]::UtcNow|\$dt::UtcNow', '(Get-CpNow)').Replace('$cw = [Diagnostics.Stopwatch]::StartNew()', '$cw = New-CpWatch')
    if ($hb -match 'UtcNow|::Now\b|StartNew|Get-Date|TickCount' -or [regex]::Matches($hb, 'GetTimestamp').Count -ne 1 -or -not $hb.Contains('$cw = New-CpWatch')) { throw 'the helper reads a clock the counted clock does not replace' }
}
# The load worker is a real thread. How long the host takes to let it end is not under test here (B4_DRIVER holds one past the 5000 ms join), so the join
# waits for it; a worker that never ends is this driver's own 90 s kill.
$lj = 't.Join(5000)'
if (-not $hb.Contains($lj)) { throw 'the helper no longer joins its load workers (the join anchor)' }
$hb = $hb.Replace($lj, 't.Join(-1)')
# CORE-PARTITION-R14B-A1A-TIMING-1 r2: the knob (CP_LOAD_STARVE_MS, default none) holds the real load worker off its first pass for that long, as a host that
# gives a BelowNormal thread no CPU does, so the fixture is proven independent of how soon the worker's first pass completes. The hold is a 5 ms sleep loop
# that ends at the stop flag, so Halt() joins it at once, as it joins a starved worker that gets CPU again (the hold is not a second, join-time mechanism).
if ($env:CP_LOAD_STARVE_MS) {
    $lp = 'while (!stop) {'
    if (-not $hb.Contains($lp)) { throw 'the helper no longer has the load worker loop (the starve anchor)' }
    $hb = $hb.Replace($lp, "var cpS = System.Diagnostics.Stopwatch.StartNew(); for (int sl = 0; sl < $([int]$env:CP_LOAD_STARVE_MS) && !stop; sl += 5) { System.Threading.Thread.Sleep(5); } " +
        'try { System.IO.File.WriteAllText(System.Environment.GetEnvironmentVariable("MLV_CP_OUT") + ".injected.CP_LOAD_STARVE_MS", cpS.ElapsedMilliseconds.ToString()); } catch { } ' + $lp)
}
# CORE-PARTITION-R10-B1-ENDPOINT-GAP-1: the knob (CP_LOAD_JOIN_HOLD_MS, default none) keeps the worker from ending for that long after the stop flag.
if ($env:CP_LOAD_JOIN_HOLD_MS) {
    $lt = 'Interlocked.Add(ref total, (long)b.Length * 8); }'
    if (-not $hb.Contains($lt)) { throw 'the helper no longer has the load worker loop (the join-hold anchor)' }
    $hb = $hb.Replace($lt, "$lt var cpH = System.Diagnostics.Stopwatch.StartNew(); System.Threading.Thread.Sleep($([int]$env:CP_LOAD_JOIN_HOLD_MS)); " +
        'try { System.IO.File.WriteAllText(System.Environment.GetEnvironmentVariable("MLV_CP_OUT") + ".injected.CP_LOAD_JOIN_HOLD_MS", cpH.ElapsedMilliseconds.ToString()); } catch { }')
}
$prelude = @'
$cpFakeCat = [pscustomobject]@{}; $cpFakeCat | Add-Member -MemberType ScriptMethod -Name ReadCategory -Value { @{} }
# CORE-PARTITION-R10-B1-ENDPOINT-GAP-1: the counted clock, in ms since $cpEpoch (the driver's launch instant is 1 s before it). Start-Sleep really sleeps too: the load worker is real.
$global:cpMs = [long]0; $global:cpEpoch = [DateTime]::new(2026, 1, 1, 0, 0, 0, [DateTimeKind]::Utc)
function global:Start-Sleep([int]$Milliseconds) { [Threading.Thread]::Sleep($Milliseconds); $global:cpMs += $Milliseconds }
function global:Get-CpNow { $global:cpEpoch.AddMilliseconds($global:cpMs) }
function global:New-CpWatch { $w = [pscustomobject]@{ from = $global:cpMs }
    $w | Add-Member -MemberType ScriptProperty -Name ElapsedMilliseconds -Value { [long]($global:cpMs - $this.from) }
    $w | Add-Member -MemberType ScriptProperty -Name Elapsed -Value { [TimeSpan]::FromMilliseconds([double]($global:cpMs - $this.from)) }
    $w }
$global:cpF = @{ sw = New-CpWatch; firstAt = $null; exitAt = [long]::MaxValue; stalled = $false; stopped = $false; start = $null; loadSeen = $false }
# CORE-PARTITION-R10-B1-ENDPOINT-GAP-1: a paused host. CP_HOST_PAUSE ('point=ms,point=ms', default none) holds this process once at each named point: enum
# (the first enumeration), birth (the StartTime read), alive-read (the last read that saw the double alive), gone-read (the first one that sees it gone).
# It is host time, so it does not move the counted clock; the CP_*_DELAY_MS knobs and the delayed case's stall are the helper's own time and do.
# sol r2 on 18762e90 (B2): a declared injection is witnessed by the real time around its sleep, one file for each (injection_faults reads them). Nothing is written
# for a knob that is not declared.
function global:Add-CpDone([string]$Name, [long]$Ms) { try { [IO.File]::WriteAllText("$($env:MLV_CP_OUT).injected.$Name", [string]$Ms) } catch { } }
function global:Wait-CpHost([string]$At) { foreach ($hp in @([string]$env:CP_HOST_PAUSE -split ',')) { $n, $v = $hp -split '='; if ($n -eq $At -and -not $global:cpF["paused-$At"]) { $global:cpF["paused-$At"] = $true; $w = [Diagnostics.Stopwatch]::StartNew(); [Threading.Thread]::Sleep([int]$v); Add-CpDone "pause-$At" $w.ElapsedMilliseconds } } }
# sol r1 on 913dd0fe (B2, the same class): a pause this fixture would not perform is refused, never run as no pause: its four points, each named once (it
# pauses once per point), the durations adding to at most 30000 ms (the driver kills the helper at 90 s)
$cpPauses = @(if ($env:CP_HOST_PAUSE) { [string]$env:CP_HOST_PAUSE -split ',' })
if (@($cpPauses | Where-Object { $_ -cnotmatch '^(enum|birth|alive-read|gone-read)=[1-9][0-9]{0,4}\z' }).Count -or
    @($cpPauses | ForEach-Object { ($_ -split '=')[0] } | Select-Object -Unique).Count -ne $cpPauses.Count -or
    ($cpPauses | ForEach-Object { [int]($_ -split '=')[1] } | Measure-Object -Sum).Sum -gt 30000) { throw "CP_HOST_PAUSE names a pause this fixture would not perform: $env:CP_HOST_PAUSE" }
# CORE-PARTITION-B1-RECUR-1: a slow host (hosted Windows: the helper's Add-Type compile and topology read before its first poll) spends real time between this
# prelude and the helper's first sighting; the knob injects that time (CP_SETUP_DELAY_MS, default none) so the fixture is proven independent of it.
if ($env:CP_SETUP_DELAY_MS) { $w = [Diagnostics.Stopwatch]::StartNew(); Start-Sleep -Milliseconds ([int]$env:CP_SETUP_DELAY_MS); Add-CpDone 'CP_SETUP_DELAY_MS' $w.ElapsedMilliseconds }
# CORE-PARTITION-HELPER-PID-REUSE-1: its handle opens, as a real app's does (the helper refuses a measured app it could not pin with a held handle)
# CORE-PARTITION-B1-RECUR-1 (r3): the birth stamp is taken at the last read the helper makes before it stamps first sight, the StartTime getter (Get-CpBirth,
# first read stamps), never at prelude time (r1) and never in the enumeration (r2 finding): the host time the helper spends on its own setup, or paused
# between the enumeration and its first sighting (CP_ENUM_DELAY_MS), cannot push the first sighting past the runner-launch tolerance.
function global:Get-CpBirth { if ($null -eq $global:cpF.start) { $global:cpF.start = Get-CpNow; Wait-CpHost 'birth' }; $global:cpF.start }
# CORE-PARTITION-R14B-A1A-TIMING-1 r2: the double's life is tied to the load it is asserted against, never to the wall clock alone. The helper's one load
# worker (BelowNormal) adds to its byte total only after a full pass, and the helper keeps the count read at its last alive poll, so a host that starves the
# worker for the double's whole life leaves loadBytes 0 and partitionLoadApplied false. The double therefore exits only after a poll has read the worker's
# bytes above 0 (Test-CpLoadRan answers for an EARLIER call: the alive poll after the one that saw them reads them before its liveness query, so the
# count it keeps is above 0), at the earliest 2500 ms after its first sighting and at the latest 30000 ms after it (a worker that never ran then fails the
# control honestly, never hangs it). A helper with no load worker (MLV_CP_THREADS 0) waits for nothing.
function global:Test-CpLoadRan { $was = $global:cpF.loadSeen; if (-not $was) { $global:cpF.loadSeen = ([int]$env:MLV_CP_THREADS -le 0) -or ($null -ne $ld -and $ld.Bytes -gt 0) }; $was }
function global:Test-CpExitDue([long]$T, [long]$FirstAt, [bool]$LoadRan) { $T -ge $FirstAt + 2500 -and ($LoadRan -or $T -ge $FirstAt + 30000) }
$global:cpP =[pscustomobject]@{ Id = 5000; Path = $env:MLV_CP_EXE; PriorityClass = 'Normal'; Handle = [IntPtr]1 }
$global:cpP | Add-Member -MemberType ScriptProperty -Name StartTime -Value { Get-CpBirth }
$global:cpP | Add-Member -MemberType ScriptMethod -Name Refresh -Value { }
$global:cpP | Add-Member -MemberType ScriptProperty -Name HasExited -Value {
    $e = $global:cpF.sw.ElapsedMilliseconds -ge $global:cpF.exitAt
    if ($e -and -not $global:cpF.stopped) { $global:cpF.stopped = $true; [IO.File]::WriteAllText($env:MLV_CP_MEASURED, '5000'); [IO.File]::WriteAllText($env:MLV_CP_STOP, [string](Get-CpNow).Ticks); Wait-CpHost 'gone-read' }
    $e }
$global:cpP | Add-Member -MemberType ScriptProperty -Name ProcessorAffinity -Value {
    $t = $global:cpF.sw.ElapsedMilliseconds
    if ($null -eq $global:cpF.firstAt) { $global:cpF.firstAt = $t }
    elseif (-not $global:cpF.stalled -and (Test-CpExitDue $t $global:cpF.firstAt (Test-CpLoadRan))) { $global:cpF.stalled = $true; $global:cpF.exitAt = $t + 100; if ($env:CP_MODE -eq 'delayed') { Start-Sleep -Milliseconds 1500 }; Wait-CpHost 'alive-read' }
    [int64]4095 }
function Get-Process { [CmdletBinding()] param([string]$Name, [int]$Id) if ($PSBoundParameters.ContainsKey('Id')) { return (@($global:cpP, $global:cpQ) | Where-Object { $null -ne $_ -and $_.Id -eq $Id }) }; if (-not $global:cpF.stopped -and $global:cpF.sw.ElapsedMilliseconds -lt $global:cpF.exitAt) { if ($env:CP_ENUM_DELAY_MS -and -not $global:cpF.enumDelayed) { $global:cpF.enumDelayed = $true; $w = [Diagnostics.Stopwatch]::StartNew(); Start-Sleep -Milliseconds ([int]$env:CP_ENUM_DELAY_MS); Add-CpDone 'CP_ENUM_DELAY_MS' $w.ElapsedMilliseconds }; Wait-CpHost 'enum'; $global:cpP } }
'@
$src = $prelude + "`n" + $cpFns
$src = $src + "`n" + $hb
$out = [ordered]@{}
foreach ($mode in @('delayed', 'tight')) {
    $dir = Join-Path $env:CP_DIR $mode
    [void](New-Item -ItemType Directory -Path $dir)
    $hp = Join-Path $dir 'helper.ps1'; [IO.File]::WriteAllText($hp, $src)
    $launch = [DateTime]::new(2026, 1, 1, 0, 0, 0, [DateTimeKind]::Utc).AddSeconds(-1).Ticks
    [IO.File]::WriteAllText((Join-Path $dir 'launch'), [string]$launch)
    $psi = [Diagnostics.ProcessStartInfo]::new("$env:ProgramFiles\PowerShell\7\pwsh.exe", "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File `"$hp`"")
    $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
    $psi.Environment['CP_MODE'] = $mode
    $psi.Environment['MLV_CP_EXE'] = Join-Path $dir 'mlvfake.exe'
    $psi.Environment['MLV_CP_STOP'] = Join-Path $dir 'stop'
    $psi.Environment['MLV_CP_READY'] = Join-Path $dir 'ready'
    $psi.Environment['MLV_CP_OUT'] = Join-Path $dir 'helper.json'
    $psi.Environment['MLV_CP_LAUNCH'] = Join-Path $dir 'launch'
    $psi.Environment['MLV_CP_MEASURED'] = Join-Path $dir 'measured'
    $psi.Environment['MLV_CP_BENCH'] = '4095'; $psi.Environment['MLV_CP_LOAD'] = '0'; $psi.Environment['MLV_CP_HELPER'] = '1'; $psi.Environment['MLV_CP_THREADS'] = '1'
    $psi.Environment['MLV_CP_NONCE'] = 'r10-b1'; $psi.Environment['MLV_CP_DEADLINE_MS'] = '60000'
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $h = [Diagnostics.Process]::Start($psi)
    if (-not $h.WaitForExit(90000)) { $h.Kill(); throw "the $mode helper did not end" }
    # CORE-PARTITION-R14B-A1A-TIMING-1: the host time between the helper's stop and this read (its record write, its process teardown, a descheduled
    # driver); the knob injects it (CP_TEARDOWN_DELAY_MS, default none) so the fixture is proven independent of it.
    if ($env:CP_TEARDOWN_DELAY_MS) { $w = [Diagnostics.Stopwatch]::StartNew(); Start-Sleep -Milliseconds ([int]$env:CP_TEARDOWN_DELAY_MS); try { [IO.File]::WriteAllText((Join-Path $dir 'helper.json.injected.CP_TEARDOWN_DELAY_MS'), [string]$w.ElapsedMilliseconds) } catch { } }
    # a witness that cannot be listed or read is a fault of its mode (injection_faults), never a throw that drops the next mode; nor is a stop file or a record
    # that cannot be read afterwards (sol r3 on cbdeaa6c, B5)
    $injected = @(try { Get-ChildItem -LiteralPath $dir -Filter 'helper.json.injected.*' | ForEach-Object { $cpName = $_.Name.Substring('helper.json.injected.'.Length); try { "$cpName $([IO.File]::ReadAllText($_.FullName))" } catch { "$cpName unreadable" } } } catch { 'the witnesses could not be listed' })
    $end = [DateTime]::UtcNow.Ticks
    # CORE-PARTITION-R14B-A1A-TIMING-1: the runner's exit is the moment the double's exit was first read, which is when the job writes the stop: the
    # counted time the double writes into the stop file (the helper only looks for the file; no extra write in the double's exit path, which runs before
    # the helper stamps the app gone, adversary 6006172f A1).
    # The helper's own teardown and this driver's wait come after it and are no part of the runner's window (the PREDECESSOR-CLOCK-STEP-1 reading
    # of the late-read driver, which stamps its end at the stop poll).
    try {
    $end = [int64][IO.File]::ReadAllText((Join-Path $dir 'stop'))
    $rec = [IO.File]::ReadAllText((Join-Path $dir 'helper.json')) | ConvertFrom-Json
    $i = @($rec.instances | Where-Object { $_.pid -eq 5000 })[0]
    $start = [int64]$i.startUtcTicks
    $s = Get-CorePartitionScalars $rec ([ordered]@{ reasons = [ordered]@{} }) 4095 ([int64]$rec.helperAffinityObserved) 1 @{ value = 1; why = $null } $null $false -MeasuredPid 5000 -MeasuredStartTicks ($start - 5000000) -MeasuredEndTicks $end
    $v = Test-CorePartitionMeasuredApp $rec 5000 ($start - 5000000) $end 0
    $out[$mode] = [ordered]@{ endedBy = $rec.endedBy; aliveMs = $i.aliveMs; goneMs = $i.goneMs; endpointMs = $v.endpointMs; bench = $s.benchAffinityApplied; load = $s.partitionLoadApplied; why = [string]$s.corePartitionNullReasons; exit = $h.ExitCode; injected = $injected }
    } catch { $out[$mode] = [ordered]@{ exit = $h.ExitCode; injected = @("the mode could not be collected: $($_.Exception.Message)") } }
}
$out | ConvertTo-Json -Compress -Depth 4
"""

# r10 B4 (sol r9 B4), the helper's own load class (lifted from the helper body), compiled with a test hold: the hold marks the first loop pass of the
# first worker of session A and keeps that worker parked past Halt()'s 5 s Join (a descheduled worker); session B (8 workers, 32 MiB) then starts and
# the parked worker is released inside it. Every loop pass is counted per thread, so B's bytes can be checked against B's own workers' passes.
B4_DRIVER = HELPER_SOURCE + r"""
$m = [regex]::Match($hb, '(?s)Add-Type -TypeDefinition @"\r?\n(.*?)\r?\n"@')
if (-not $m.Success) { throw 'no load class in the helper body' }
$cs = $m.Groups[1].Value
$loop = [regex]::Matches($cs, 'while \(!(\w+)\) \{')
if ($loop.Count -ne 1) { throw "the worker loop is not one 'while (!flag) {' ($($loop.Count))" }
$cs = $cs.Substring(0, $loop[0].Index + $loop[0].Length) + ' CpTestHold.Pass();' + $cs.Substring($loop[0].Index + $loop[0].Length)
$cs += @'

public static class CpTestHold {
    public static readonly System.Threading.ManualResetEventSlim Gate = new System.Threading.ManualResetEventSlim(true);
    public static volatile bool HoldNext; public static volatile int HeldId = -1; public static volatile bool Counting;
    public static readonly System.Collections.Concurrent.ConcurrentDictionary<int, long> Passes = new System.Collections.Concurrent.ConcurrentDictionary<int, long>();
    static readonly object gate = new object();
    public static void Pass() {
        int id = System.Threading.Thread.CurrentThread.ManagedThreadId;
        if (HoldNext) { lock (gate) { if (HoldNext) { HoldNext = false; HeldId = id; Gate.Reset(); } } }
        if (id == HeldId) { Gate.Wait(); }
        if (Counting) { Passes.AddOrUpdate(id, 1, (k, v) => v + 1); }
    }
}
'@
Add-Type -TypeDefinition $cs
$static = $null -ne [MlvCorePartitionLoad].GetMethod('Begin')
$res = [ordered]@{ api = $(if ($static) { 'static' } else { 'session' }) }
try {
    [CpTestHold]::HoldNext = $true
    if ($static) { [MlvCorePartitionLoad]::Begin(1, 1) } else { $A = [MlvCorePartitionLoad]::new(1, 1) }
    $sw = [Diagnostics.Stopwatch]::StartNew(); while ([CpTestHold]::HeldId -lt 0 -and $sw.ElapsedMilliseconds -lt 10000) { Start-Sleep -Milliseconds 20 }
    $held = [CpTestHold]::HeldId
    $sw.Restart()
    if ($static) { [MlvCorePartitionLoad]::End(); $res.aJoined = $null } else { $res.aJoined = $A.Halt() }
    $res.aEndMs = $sw.ElapsedMilliseconds
    $b0 = $(if ($static) { [MlvCorePartitionLoad]::Bytes } else { 0 })
    [CpTestHold]::Counting = $true
    if ($static) { [MlvCorePartitionLoad]::Begin(8, 32) } else { $B = [MlvCorePartitionLoad]::new(8, 32) }
    Start-Sleep -Milliseconds 300
    [CpTestHold]::Gate.Set()
    Start-Sleep -Milliseconds 700
    if ($static) { [MlvCorePartitionLoad]::End(); $res.bJoined = $null; $bBytes = [MlvCorePartitionLoad]::Bytes - $b0 } else { $res.bJoined = $B.Halt(); $bBytes = $B.Bytes }
    [CpTestHold]::Counting = $false
    $own = @([CpTestHold]::Passes.Keys | Where-Object { $_ -ne $held })
    $ownPasses = [int64]0; foreach ($k in $own) { $ownPasses += [CpTestHold]::Passes[$k] }
    $res.heldWorkerPassesInB = $(if ([CpTestHold]::Passes.ContainsKey($held)) { [CpTestHold]::Passes[$held] } else { 0 })
    $res.bWorkers = $own.Count
    $res.bBytes = $bBytes
    $res.bOwnWorkersBytes = $ownPasses * 32 * 1048576
} finally { [CpTestHold]::Gate.Set() }
$res | ConvertTo-Json -Compress
"""


def _r14b_unidentified_driver() -> str:
    """adversary r14b (c05dc76b) A1: B1_DRIVER's real helper body and measured-app double (tight poll), plus a second process double of the same
    name (pid 200, started 5 s before the launch, alive throughout) whose Path getter (unreadable-path) or StartTime getter (unreadable-start, on
    the app's own path) throws Win32Exception(5). tight is the control: no second process."""
    d = B1_DRIVER
    for old, new in (("$global:cpP | Add-Member -MemberType ScriptMethod -Name Refresh -Value { }\n",
                      "$global:cpP | Add-Member -MemberType ScriptMethod -Name Refresh -Value { }\n"
                      "$global:cpQ = [pscustomobject]@{ Id = 200; PriorityClass = 'Normal'; ProcessorAffinity = [int64]4095; HasExited = $false }\n"
                      "$global:cpQ | Add-Member -MemberType ScriptMethod -Name Refresh -Value { }\n"
                      "$global:cpQ | Add-Member -MemberType ScriptProperty -Name Path -Value { if ($env:CP_MODE -eq 'unreadable-path') { throw [ComponentModel.Win32Exception]::new(5) }; $env:MLV_CP_EXE }\n"
                      "$global:cpQ | Add-Member -MemberType ScriptProperty -Name StartTime -Value { if ($env:CP_MODE -eq 'unreadable-start') { throw [ComponentModel.Win32Exception]::new(5) }; (Get-CpBirth).AddSeconds(-5) }\n"),
                     ("Wait-CpHost 'enum'; $global:cpP } }\n'@", "Wait-CpHost 'enum'; $global:cpP }; if ($env:CP_MODE -like 'unreadable-*') { $global:cpQ } }\n'@"),
                     ("foreach ($mode in @('delayed', 'tight')) {", "foreach ($mode in @('unreadable-path', 'unreadable-start', 'tight')) {"),
                     ("    $out[$mode] = [ordered]@{ endedBy = $rec.endedBy;",
                      "    $out[$mode] = [ordered]@{ vwhy = [string]$v.why; unidentified = @(@($rec.others) | Where-Object { $null -ne $_ -and $null -ne $_.unidentified }).Count; endedBy = $rec.endedBy;")):
        if d.count(old) != 1:
            raise AssertionError(f"B1_DRIVER changed shape near {old!r}")
        d = d.replace(old, new)
    return d


R14B_UNIDENTIFIED_DRIVER = _r14b_unidentified_driver()

# CORE-PARTITION-R14B-A1A-TIMING-1 r2 (TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1): the B1 double's own exit, driven by a fake clock (no real sleeps) over every
# timing input of its gate: the real load worker's first-pass delay (0..36000 ms in 500 ms steps, across the 2500 ms minimum life and the 30000 ms cap), the
# helper's first-poll phase (0, 50, 100, 150 ms against its 200 ms poll). The prelude is the driver's own text (CP_PRELUDE); the helper's alive poll is
# replayed in its order (the load byte count read, the liveness query, the affinity read, then the byte count kept). Each point reports the poll at which
# the double was first read gone (relative to the first poll) and the byte count kept at the last alive poll.
B1_EXIT_SWEEP_DRIVER = r"""
$ErrorActionPreference = 'Stop'
$pre = [IO.File]::ReadAllText($env:CP_PRELUDE)
$passMs = 20
$rows = [Collections.Generic.List[object]]::new()
foreach ($phase in 0, 50, 100, 150) {
    foreach ($step in 0..72) {
        $starve = $step * 500
        $d = Join-Path $env:CP_DIR "p$($rows.Count)"; [void](New-Item -ItemType Directory -Path $d)
        $env:MLV_CP_EXE = Join-Path $d 'mlvfake.exe'; $env:MLV_CP_MEASURED = Join-Path $d 'measured'; $env:MLV_CP_STOP = Join-Path $d 'stop'
        $env:MLV_CP_THREADS = '1'; $env:CP_MODE = 'tight'
        . ([scriptblock]::Create($pre))
        $global:fakeNow = [long]0; $global:bytesAt = [long]($phase + $starve + $passMs)
        $global:cpF.sw = [pscustomobject]@{}; $global:cpF.sw | Add-Member -MemberType ScriptProperty -Name ElapsedMilliseconds -Value { [long]$global:fakeNow }
        $ld = [pscustomobject]@{}; $ld | Add-Member -MemberType ScriptProperty -Name Bytes -Value { if ($global:fakeNow -ge $global:bytesAt) { [int64]33554432 } else { [int64]0 } }
        $lb = [int64]0; $goneAt = $null
        for ($t = [long]$phase; $t -lt 200000; $t += 200) {
            $global:fakeNow = $t
            $bn = $ld.Bytes
            if ($global:cpP.HasExited) { $goneAt = $t - $phase; break }
            [void]$global:cpP.ProcessorAffinity
            $lb = $bn
        }
        $rows.Add(@($phase, $starve, $goneAt, $lb))
    }
}
ConvertTo-Json -Compress -Depth 3 -InputObject @($rows)
"""

# CORE-PARTITION-SAME-PATH-HANDOVER-RACE-1: the real helper body against process doubles whose reads fail on a schedule counted in the helper's own
# enumerations, never in time, so a failed first-sight read is forced with no timing dependence. Each double: id; from/to, the enumerations that list
# it; goneAt, the enumeration count from which it has exited; startSec, its start relative to the launch; pathFail/startFail, the enumerations up to
# which that read fails (-1: always); pathFailFrom/startFailFrom, the enumeration from which it fails; pathMode, how a failed Path read looks (empty
# is what MainModule gives a real process before its loader has run; throw is an access-denied read); exe 'other', readable at another path;
# recycleAt, the enumeration from which the pid belongs to a process whose start is stamped 3 s after that read, well past any gap the helper's own
# clock sampling can record on a loaded host. The measured pid and the stop file arrive at enumeration 8.
# Every enumeration stamps the double's clock, so a test can place the record's first sight among the helper's polls.
# r2 additions. Two doubles may share an id: the pid passes from one to the other, and which one is listed is decided by from/to alone. stepMs: every wall
# clock read the helper makes is that much earlier from enumeration 1 on (a backward step, which its own clock sampling then sees); startBeforeFirstPollMs:
# the start is that long before enumeration 1 on the unstepped clock, so the process really did start before the first listing that stamps a later time.
# exitedNullAt (to exitedNullTo, when set): from that enumeration count HasExited gives nothing, which is what PowerShell makes of the getter's access-denied throw once
# the pid belongs to a process this user cannot open (measured on csrss, wininit and smss from an unelevated pwsh 7.6: Path '', StartTime null, HasExited null, no throw).
# exitedThrowAt: Refresh throws at that one enumeration count. pathFailAt/startFailAt: that read fails at that one enumeration. A negative startBeforeFirstPollMs is a
# start after enumeration 1 on the unstepped clock.
# r3 addition. stepFrom: the enumeration count from which stepMs applies (default 1). The pass that reaches it samples the clock gap at its top, before its
# enumeration counts, so a step from enumeration 2 is one the helper has not sampled when that pass decides (adversary A2 on 6180c3e7).
# handleFail: opening the process's handle fails, as for a process this user cannot open (csrss gives $null; this double throws). Otherwise each double has a
# handle, and its HasExited (goneAt) is what that held handle reports, which on a real process is exact for that process and never for its pid's successor.
_APP ={"id": 5000, "from": 1, "to": 6, "goneAt": 6, "startSec": 1}
_Q = {"from": 1, "to": 99, "goneAt": 999}
# Opus key3's pid 300: P1 is tracked and read at once. P2 takes the pid in the pass that sees P1 gone (enumeration 4), Path empty, its start readable and new.
# CORE-PARTITION-EXITED-PINNED-APP-LISTING-1 ruling: a pid the helper holds a handle on is never reused, so P1 is tracked with no handle held (handleFail); with
# one held, P2 could not take its pid (test_no_fake_reuses_a_pid_whose_exit_a_held_handle_reported).
_P1_TRACKED = {"id": 300, "from": 1, "to": 3, "goneAt": 3, "startSec": 1, "handleFail": 1}
_P2_PATH_UNREAD = {"id": 300, "from": 4, "goneAt": 999, "startSec": 2, "pathMode": "empty"}
# P1 unread on enumerations 1-2, its pid then held by P2.
_P1_UNREAD = {"id": 300, "from": 1, "to": 2, "goneAt": 999, "startSec": 1, "pathFail": -1, "pathMode": "empty"}
# Adversary A1 and A2 on 6180c3e7: P1 unread both ways in enumeration 1 only, then P2 on its pid with a readable start earlier than enumeration 1's stamp:
# 400 ms earlier (A1, a start that came between the enumeration and its stamp, skew 0), and 300 ms earlier with the clock stepped back 500 ms after the deciding
# pass sampled the gap (A2, a stale gap).
_P1_BOTH_UNREAD_ONE_PASS = {"id": 300, "from": 1, "to": 1, "goneAt": 999, "startSec": 1, "pathFail": -1, "pathMode": "empty", "startFail": -1}
_P2_A1 = {"id": 300, "from": 2, "to": 99, "goneAt": 999, "startBeforeFirstPollMs": 400}
_P2_A2 = {**_P2_A1, "startBeforeFirstPollMs": 300}
# Adversary A1 and A2 on 203a5bb1 (pass 4): P1's Path is unread at first sight and the start read there is also its successor's: the pid passed to P2 between
# the Path and StartTime reads (A1), or P2 got the very same start after a backward clock step (A2). P1 has exited by enumeration 2, where P2 is listed.
_P1_PATH_UNREAD_EXITS = {"id": 300, "from": 1, "to": 1, "goneAt": 2, "startBeforeFirstPollMs": 400, "pathFail": -1, "pathMode": "empty"}
_P2_SAME_START = {"id": 300, "from": 2, "to": 99, "goneAt": 999, "startBeforeFirstPollMs": 400}
# Sol's input: the process started 50 ms before enumeration 1, whose stamp is stepMs earlier. One failed read at first sight, then every read succeeds.
_CLOCK_APP = {**_APP, "startBeforeFirstPollMs": 50}
CLOCK_STEPS_MS = (100, 500, 1000)
# With the start unread at first sight the process refuses whatever the clock did (r3); these steps check that a backward step does not change that.
CLOCK_START_UNREAD_STEPS_MS = (400, 700, 1000)
# CI-FLAKE-CORE-PARTITION-PID-REUSE-R2-FRESH-IDENTITY-1. hostStall: the host holds the helper once, for ms, at that point of its first pass (enum: after the
# enumeration's stamp; path, start: in that read), or, at join, after its load worker's join returns, on whatever pass. helperStallMs: the helper's own time after enumeration 1. The driver puts the runner's launch 200 ms before the
# app's start and the job allows 2000 ms from the launch to the first sight, so the birth may be 1800 ms old there; _APP is born 1000 ms before enumeration 1.
HOST_STALL_POINTS = ("enum", "path", "start")
HOST_STALLS_MS = (900, 2500)
BIRTH_AGES_IN_BOUND_MS, BIRTH_AGES_PAST_BOUND_MS = (0, 1000, 1799, 1800), (1801, 1900, 2500)
HELPER_STALLS_IN_BOUND_MS, HELPER_STALLS_PAST_BOUND_MS = (400, 799, 800), (801, 1500)
# CORE-PARTITION-HELPER-PID-REUSE-1: the measured app with no handle held (byPid), and the process that takes its pid at enumeration 4 (idFrom/idTo: it holds the
# pid from 4 to 9 without being listed by name unless from/to say so), started after the app.
_REUSED_APP = {"id": 5000, "from": 1, "to": 3, "goneAt": 4, "startSec": 1, "handleFail": 1, "byPid": 1}
_REUSER = {"id": 5000, "from": 99, "to": 0, "idFrom": 4, "idTo": 9, "goneAt": 10, "startBeforeFirstPollMs": -500}
_GONE_KEY_P0_B = ({"id": 300, "from": 1, "to": 1, "goneAt": 2, "startSec": 1, "handleFail": 1, "byPid": 1},
                  {"id": 300, "from": 99, "to": 0, "idFrom": 2, "idTo": 3, "goneAt": 4, "startSec": 2, "exe": "other"})
# r3 (Dot pr-777 I3): the app's exe for the equal-length comparison cases ("mlv" U+00C5 "fake.exe"), and one scenario per path comparison site with the
# compared process at exe kind `e` ('angstrom' or 'case'): the same shapes as the soft-hyphen cases at those sites.
_ANGSTROM_APP_EXE = "mlvÅfake.exe"
_ORDINAL_SITES = {
    "gone-key-relisted": lambda e: {"procs": [_APP, *_GONE_KEY_P0_B, {"id": 300, "from": 4, "to": 99, "goneAt": 999, "startSec": 1, "exe": e}]},
    "pid-reused-same-start": lambda e: {"sleepMs": 250, "stopAt": 12, "procs": [_REUSED_APP, {**_REUSER, "exe": e, "startBeforeFirstPollMs": None, "startSec": 1}]},
    "path-start-unread": lambda e: {"procs": [_APP, {**_Q, "id": 400, "startSec": 1, "exe": e, "startFail": -1}]},
    "path-listed": lambda e: {"procs": [_APP, {**_Q, "id": 400, "startSec": 1, "exe": e}]},
}
LATE_READ_SCENARIOS = {
    "control": {"procs": [_APP]},
    "path-empty-late": {"procs": [{**_APP, "pathFail": 3, "pathMode": "empty"}]},
    "path-throw-late": {"procs": [{**_APP, "pathFail": 3, "pathMode": "throw"}]},
    "start-late": {"procs": [{**_APP, "startFail": 3}]},
    "both-late": {"procs": [{**_APP, "pathFail": 3, "pathMode": "empty", "startFail": 3}]},
    "lifelong-path-exits": {"procs": [_APP, {**_Q, "id": 200, "to": 3, "startSec": 1, "pathFail": -1, "pathMode": "empty"}]},
    "lifelong-start-exits": {"procs": [_APP, {**_Q, "id": 200, "to": 3, "startSec": 1, "startFail": -1}]},
    "lifelong-both-exits": {"procs": [_APP, {**_Q, "id": 200, "to": 3, "startSec": 1, "pathFail": -1, "pathMode": "throw", "startFail": -1}]},
    "lifelong-path-to-stop": {"procs": [_APP, {**_Q, "id": 200, "startSec": 1, "pathFail": -1, "pathMode": "empty"}]},
    "lifelong-start-to-stop": {"procs": [_APP, {**_Q, "id": 200, "startSec": 1, "startFail": -1}]},
    "prelaunch-late": {"threads": 1, "procs": [_APP, {**_Q, "id": 200, "startSec": -5, "pathFail": 3, "pathMode": "empty"}]},
    "prelaunch-start-late": {"procs": [_APP, {**_Q, "id": 200, "startSec": -5, "startFail": 3}]},
    "owner-keeps-its-load": {"threads": 1, "procs": [_APP, {**_Q, "id": 300, "startSec": 1, "pathFail": 3, "pathMode": "empty"}]},
    "late-app-owns-from-its-classing": {"threads": 1, "procs": [{**_APP, "pathFail": 3, "pathMode": "empty"}]},
    "reads-fail-while-tracked": {"procs": [{**_APP, "to": 7, "goneAt": 7, "pathFailFrom": 5, "pathMode": "empty", "startFailFrom": 5}]},
    "reads-fail-as-seen-gone": {"procs": [{**_APP, "to": 7, "goneAt": 6, "pathFailFrom": 6, "pathMode": "empty", "startFailFrom": 6}]},
    # CORE-PARTITION-EXITED-PINNED-APP-LISTING-1 (Bachelor leg 48d488e0, 2026-12-03: others = [{unidentified, pid = the measured pid 103580}]): the pinned
    # app is seen exited (pass 7 reads enumeration 6's HasExited on the held handle) and the same pass's listing, and the next, still carry it, its Path no
    # longer readable (path-unread), both reads failing (both-unread), or its Path still reading (readable). Each -unpinned twin is the same with no handle
    # held, where the pid can be reused, so it still refuses.
    **{f"exited-still-listed-{what}{pin}": {"procs": [{**_APP, "to": 8, "goneAt": 6, **reads, **extra}]}
       for what, reads in (("path-unread", {"pathFailFrom": 7, "pathMode": "empty"}), ("both-unread", {"pathFailFrom": 7, "pathMode": "empty", "startFailFrom": 7}),
                           ("readable", {}))
       for pin, extra in (("", {}), ("-unpinned", {"handleFail": 1}))},
    "other-path-once-readable": {"procs": [_APP, {**_Q, "id": 400, "startSec": 1, "exe": "other", "pathFail": 3, "pathMode": "empty"}]},
    "recycled-start-unread": {"procs": [_APP, {**_Q, "id": 300, "startSec": 1, "startFail": 2, "recycleAt": 3}]},
    "recycled-path-unread": {"procs": [_APP, {**_Q, "id": 300, "startSec": 1, "pathFail": 2, "pathMode": "empty", "recycleAt": 3}]},
    "recycled-over-tracked-gone-next-pass": {"procs": [_APP, _P1_TRACKED, {**_P2_PATH_UNREAD, "to": 4, "pathFail": -1}]},
    "recycled-over-tracked-read-later": {"procs": [_APP, _P1_TRACKED, {**_P2_PATH_UNREAD, "to": 6, "pathFail": 5}]},
    "recycled-over-tracked-never-seen-gone": {"procs": [_APP, {**_P1_TRACKED, "goneAt": 999}, {**_P2_PATH_UNREAD, "to": 5, "pathFail": -1}]},
    "recycled-over-tracked-unopenable": {"procs": [_APP, {**_P1_TRACKED, "goneAt": 999, "exitedNullAt": 3}, {**_P2_PATH_UNREAD, "to": 6, "pathFail": -1, "pathMode": "throw", "startFail": -1}]},
    "recycled-over-tracked-both-unread-one-pass": {"procs": [_APP, _P1_TRACKED, {**_P2_PATH_UNREAD, "to": 4, "pathFail": -1, "startFail": -1}]},
    "start-recovered-then-recycled-other-path": {"procs": [_APP, {"id": 300, "from": 1, "to": 2, "goneAt": 999, "startBeforeFirstPollMs": 3000, "pathFail": -1, "pathMode": "empty", "startFail": 1},
                                                           {"id": 300, "from": 3, "to": 4, "goneAt": 999, "startBeforeFirstPollMs": 2000, "exe": "other"}]},
    "start-recovered-then-recycled-same-path": {"procs": [_APP, {"id": 300, "from": 1, "to": 2, "goneAt": 999, "startBeforeFirstPollMs": 3000, "pathFail": -1, "pathMode": "empty", "startFail": 1},
                                                          {"id": 300, "from": 3, "to": 99, "goneAt": 999, "startBeforeFirstPollMs": 2000}]},
    "recycled-inside-gap-other-path": {"stepMs": 500, "procs": [_APP, {**_P1_UNREAD, "startFail": -1}, {"id": 300, "from": 3, "to": 4, "goneAt": 999, "startBeforeFirstPollMs": 300, "exe": "other"}]},
    "recycled-inside-gap-same-path": {"stepMs": 500, "procs": [_APP, {**_P1_UNREAD, "startFail": -1}, {"id": 300, "from": 3, "to": 99, "goneAt": 999, "startBeforeFirstPollMs": 300}]},
    "recycled-over-alive-both-unread": {"procs": [_APP, {**_P1_TRACKED, "goneAt": 4}, {**_P2_PATH_UNREAD, "to": 4, "pathFail": -1, "startFail": -1}]},
    # adversary pass 6 A1 on 0a40778b: P0 is tracked on pid 300 and gone; its successor gets P0's exact start (a clock step during creation), is unread at first
    # sight (both reads, or the start alone at the app's path), and reads P0's seen key on the next enumeration
    "successor-on-gone-key-both-unread": {"procs": [_APP, _P1_TRACKED, {"id": 300, "from": 4, "to": 99, "goneAt": 999, "startSec": 1, "pathFailAt": 4, "pathMode": "empty", "startFailAt": 4}]},
    "successor-on-gone-key-start-unread": {"procs": [_APP, _P1_TRACKED, {"id": 300, "from": 4, "to": 99, "goneAt": 999, "startSec": 1, "startFailAt": 4}]},
    "reads-fail-once-while-tracked": {"procs": [{**_APP, "pathFailAt": 5, "pathMode": "empty", "startFailAt": 5}]},
    "reads-and-liveness-fail-once-while-tracked": {"procs": [{**_APP, "pathFailAt": 5, "pathMode": "empty", "startFailAt": 5, "exitedNullAt": 4, "exitedNullTo": 4}]},
    # r5 (sol r4 blocker = adversary pass 7 A1 on 00e5f732): P0 is tracked on pid 300 and gone; its successor's FIRST read gives P0's exact start and an unread
    # Path, so nothing is pending on the pid when it meets P0's seen key. Unread for good (sol's literal row: Path '', start T), unread once, as a throw, and unopenable.
    "successor-on-gone-key-path-unread": {"procs": [_APP, _P1_TRACKED, {"id": 300, "from": 4, "to": 99, "goneAt": 999, "startSec": 1, "pathFail": -1, "pathMode": "empty"}]},
    "successor-on-gone-key-path-unread-once": {"procs": [_APP, _P1_TRACKED, {"id": 300, "from": 4, "to": 99, "goneAt": 999, "startSec": 1, "pathFailAt": 4, "pathMode": "empty"}]},
    "successor-on-gone-key-path-throws": {"procs": [_APP, _P1_TRACKED, {"id": 300, "from": 4, "to": 99, "goneAt": 999, "startSec": 1, "pathFail": -1, "pathMode": "throw"}]},
    "successor-on-gone-key-path-unread-unopenable": {"procs": [_APP, _P1_TRACKED, {"id": 300, "from": 4, "to": 99, "goneAt": 999, "startSec": 1, "pathFail": -1, "pathMode": "empty", "handleFail": 1}]},
    # its control: the tracked process itself, still live, with its Path unread on a later poll and its start readable
    "path-unread-once-while-tracked": {"procs": [{**_APP, "pathFailAt": 5, "pathMode": "empty"}]},
    "liveness-null-once": {"procs": [{**_APP, "exitedNullAt": 2, "exitedNullTo": 2}]},
    "liveness-throw-once": {"procs": [{**_APP, "exitedThrowAt": 2}]},
    "recycled-other-path-start-unread": {"procs": [_APP, _P1_UNREAD, {"id": 300, "from": 3, "to": 4, "goneAt": 999, "startSec": 2, "exe": "other", "startFail": -1}]},
    "recycled-start-not-later": {"procs": [_APP, _P1_UNREAD, {"id": 300, "from": 3, "to": 99, "goneAt": 999, "startSec": 2}]},
    "other-path-start-unread-from-the-first": {"procs": [_APP, {**_Q, "id": 400, "startSec": 1, "exe": "other", "startFail": -1}]},
    "a1-recycled-before-stamp-other-path": {"procs": [_APP, _P1_BOTH_UNREAD_ONE_PASS, {**_P2_A1, "to": 4, "exe": "other"}]},
    "a1-recycled-before-stamp-same-path": {"procs": [_APP, _P1_BOTH_UNREAD_ONE_PASS, _P2_A1]},
    "a2-step-after-gap-sample-other-path": {"stepMs": 500, "stepFrom": 2, "procs": [_APP, _P1_BOTH_UNREAD_ONE_PASS, {**_P2_A2, "to": 4, "exe": "other"}]},
    "a2-step-after-gap-sample-same-path": {"stepMs": 500, "stepFrom": 2, "procs": [_APP, _P1_BOTH_UNREAD_ONE_PASS, _P2_A2]},
    "p4a1-same-start-other-path": {"procs": [_APP, _P1_PATH_UNREAD_EXITS, {**_P2_SAME_START, "to": 4, "exe": "other"}]},
    "p4a1-same-start-same-path": {"procs": [_APP, _P1_PATH_UNREAD_EXITS, _P2_SAME_START]},
    "p4a2-same-start-after-step-same-path": {"stepMs": 200, "stepFrom": 2, "procs": [_APP, _P1_PATH_UNREAD_EXITS, _P2_SAME_START]},
    "path-late-handle-unopened": {"procs": [{**_APP, "pathFail": 3, "pathMode": "empty", "handleFail": 1}]},
    # adversary pass 5 A2 on 8ad00092: the first Processor Information read throws, before the pending state exists
    "counter-read-throws": {"catThrow": 1, "procs": [_APP]},
    # CORE-PARTITION-HELPER-PID-REUSE-1 (adversary A1 on 74c7d7d3, #696 r14b; Dot pr-696 comment 6470100169). The measured app is tracked with no handle held on
    # it (its handle did not open, so every liveness poll opens the pid). The runner held its own handle through its post-exit sampling; the app exits at
    # enumeration 4, once that handle is released, and before the helper's next poll another process holds the pid until enumeration 9. The pid is free from
    # enumeration 10, which is the gone evidence a no-handle poll can see, and the stop arrives at enumeration 12. Polls are 250 ms apart, so the helper's
    # once-a-second samples fall inside the reuse. Another image (never listed by name), and the same image (listed by name from its start, a new key).
    "pid-reused-by-another-image": {"sleepMs": 250, "stopAt": 12, "procs": [_REUSED_APP, {**_REUSER, "exe": "other"}]},
    "pid-reused-by-the-same-image": {"sleepMs": 250, "stopAt": 12, "procs": [_REUSED_APP, {**_REUSER, "from": 4, "to": 9}]},
    # its control: the same app, the same identity on every poll, alive until enumeration 10
    "pid-same-identity-control": {"sleepMs": 250, "stopAt": 12, "procs": [{**_REUSED_APP, "to": 9, "goneAt": 10}]},
    # adversary A1 on aa71dd11: the process that takes the pid has the app's exact start (an unsampled clock step) and its path, so no read on the pid tells them apart
    "pid-reused-with-the-same-start-and-path": {"sleepMs": 250, "stopAt": 12, "procs": [_REUSED_APP, {**_REUSER, "from": 4, "to": 9, "startBeforeFirstPollMs": None, "startSec": 1}]},
    # adversary A1 on 4fdc1512: P0 on pid 300 is tracked unpinned and exits at enumeration 2; another image holds the pid at 2-3, so the identity re-read retires
    # P0 (its key goes to 2); from 4 a same-path process listed with P0's exact start and a readable Path carries P0's key. Its control: the same, at another exe.
    "gone-key-relisted-readable": {"procs": [_APP, *_GONE_KEY_P0_B, {"id": 300, "from": 4, "to": 99, "goneAt": 999, "startSec": 1}]},
    "gone-key-relisted-other-exe": {"procs": [_APP, *_GONE_KEY_P0_B, {"id": 300, "from": 4, "to": 99, "goneAt": 999, "startSec": 1, "exe": "other"}]},
    # the pinned control: the app's handle is held (the pid cannot be reused while it is), alive until enumeration 10
    "pid-pinned-control": {"sleepMs": 250, "stopAt": 12, "procs": [{"id": 5000, "from": 1, "to": 9, "goneAt": 10, "startSec": 1}]},
    # r2 (Dot pr-777 I1): the path branch alone. Another image takes the pid with the app's exact start, so only the Path read on the pid differs.
    "pid-reused-same-start-other-path": {"sleepMs": 250, "stopAt": 12, "procs": [_REUSED_APP, {**_REUSER, "exe": "other", "startBeforeFirstPollMs": None, "startSec": 1}]},
    # r2 (Dot pr-777 I1): HasExited reads false on every poll to enumeration 9, and from enumeration 4 on ONE of the two fresh identity reads fails (the other
    # reads and matches). Pinned (a held handle): the fallback keeps stamping it alive. Unpinned: no new alive stamp, and no exit either, until the pid is free.
    **{f"id-{what}-unread-{pin}": {"sleepMs": 250, "stopAt": 12, "procs": [{**base, f"id{what.capitalize()}FailFrom": 4}]}
       for what in ("path", "start")
       for pin, base in (("pinned", {"id": 5000, "from": 1, "to": 9, "goneAt": 10, "startSec": 1}), ("unpinned", {**_REUSED_APP, "to": 9, "goneAt": 10}))},
    # r2 adversary A1 on f82e5037: exe 'soft' is the app's path with a soft hyphen (U+00AD) in the file name, another file that PowerShell's culture-sensitive
    # -ieq / -ine call equal to the app's. Each of the helper's four path comparisons in turn: the seen-key rule, the identity re-read, and the listing's two.
    "gone-key-relisted-culture-equal-exe": {"procs": [_APP, *_GONE_KEY_P0_B, {"id": 300, "from": 4, "to": 99, "goneAt": 999, "startSec": 1, "exe": "soft"}]},
    "pid-reused-same-start-culture-equal-path": {"sleepMs": 250, "stopAt": 12, "procs": [_REUSED_APP, {**_REUSER, "exe": "soft", "startBeforeFirstPollMs": None, "startSec": 1}]},
    "culture-equal-path-listed": {"procs": [_APP, {**_Q, "id": 400, "startSec": 1, "exe": "soft"}]},
    "culture-equal-path-start-unread": {"procs": [_APP, {**_Q, "id": 400, "startSec": 1, "exe": "soft", "startFail": -1}]},
    # r3 (Dot pr-777 I3): the soft hyphen changes the length, so the length guard alone tells those apart. The same four sites, with the app's exe named with
    # U+00C5 (appExe): 'angstrom' (U+212B in its place: equal length, culture-equal, ordinally another file) is another exe; 'case' (the same path, ASCII case
    # only) is the exe. Mode suffix -angstrom / -case, in site order: the seen-key rule, the identity re-read, the listing's pending and tracking tests.
    **{f"{site}-{exe}": {"appExe": _ANGSTROM_APP_EXE, **spec(exe)} for exe in ("angstrom", "case") for site, spec in _ORDINAL_SITES.items()},
    # CORE-PARTITION-PREDECESSOR-CLOCK-STEP-1: polls 250 ms apart, so the app (gone at enumeration 6) outlives the step and its stepped gone stamp still follows the
    # runner's launch, as a real app's does (at 20 ms polls it lived about 0.3 s, and a 1000 ms step stamped it gone before its own start)
    **{f"clock-back-path-{ms}": {"stepMs": ms, "sleepMs": 250, "procs": [{**_CLOCK_APP, "pathFail": 1, "pathMode": "empty"}]} for ms in CLOCK_STEPS_MS},
    **{f"clock-back-start-{ms}": {"stepMs": ms, "procs": [{**_CLOCK_APP, "startFail": 1}]} for ms in CLOCK_START_UNREAD_STEPS_MS},
    # CI-FLAKE-CORE-PARTITION-PID-REUSE-R2-FRESH-IDENTITY-1: the host holds the helper between enumeration 1 and its first sight (the two hosted failures' shapes)
    **{f"host-stall-{at}-{ms}": {"hostStall": {"at": at, "ms": ms}, "procs": [{**_APP, "pathFail": 3, "pathMode": "throw"}]} for at in HOST_STALL_POINTS for ms in HOST_STALLS_MS},
    **{f"host-stall-id-{what}-unread-pinned": {"hostStall": {"at": "enum", "ms": 2500}, "sleepMs": 250, "stopAt": 12,
                                               "procs": [{"id": 5000, "from": 1, "to": 9, "goneAt": 10, "startSec": 1, f"id{what.capitalize()}FailFrom": 4}]} for what in ("path", "start")},
    "host-stall-start-late": {"hostStall": {"at": "enum", "ms": 2500}, "procs": [{**_APP, "startFail": 3}]},
    # the 2 s launch bound itself: the birth's age at enumeration 1, then the helper's own time between enumeration 1 and its first sight
    **{f"birth-age-{ms}": {"procs": [{**_APP, "startBeforeFirstPollMs": ms}]} for ms in (*BIRTH_AGES_IN_BOUND_MS, *BIRTH_AGES_PAST_BOUND_MS)},
    **{f"helper-stall-{ms}": {"helperStallMs": ms, "procs": [_APP]} for ms in (*HELPER_STALLS_IN_BOUND_MS, *HELPER_STALLS_PAST_BOUND_MS)},
    # adversary A1 on 815060ee: the load worker ends 1500 ms after its stop flag, and the helper waits for it before it stamps the app gone
    "load-join-held": {"threads": 1, "joinHoldMs": 1500, "procs": [{**_APP, "pathFail": 3, "pathMode": "empty"}]},
    # sol r1 on 913dd0fe (B1): the join across the 1000 ms endpoint bound (the gap is one 20 ms poll plus the hold), and a host stall between the join's return
    # and the helper's next clock read, alone and at the bound
    **{f"load-join-{ms}": {"threads": 1, "joinHoldMs": ms, "procs": [{**_APP, "pathFail": 3, "pathMode": "empty"}]} for ms in (979, 980, 981)},
    **{f"host-stall-join-{ms}": {"threads": 1, "hostStall": {"at": "join", "ms": ms}, "procs": [{**_APP, "pathFail": 3, "pathMode": "empty"}]} for ms in HOST_STALLS_MS},
    "host-stall-join-at-bound": {"threads": 1, "joinHoldMs": 980, "hostStall": {"at": "join", "ms": 1500}, "procs": [{**_APP, "pathFail": 3, "pathMode": "empty"}]},
    # sol r2 on 18762e90 (B1): the host leaves the load worker unscheduled for joinLagMs after its stop flag, past the 5000 ms of the helper's own join
    "load-join-descheduled": {"threads": 1, "joinHoldMs": 980, "joinLagMs": 5001, "procs": [{**_APP, "pathFail": 3, "pathMode": "empty"}]},
    # the negative control of stall_faults: with no load worker there is no join, so this declared stall is never performed and must be reported
    "join-stall-never-reached": {"hostStall": {"at": "join", "ms": 900}, "procs": [_APP]},
    # adversary A3 on 11cc1fec: the helper fails before it owns a load worker, so this hold never runs either
    "join-hold-lost-to-an-early-failure": {"catThrow": 1, "threads": 1, "joinHoldMs": 980, "procs": [_APP]},
}


def evidence_faults(want: dict[str, int], performed: list, counts: dict[str, int] | None = None, sessions: int | None = None) -> list[str]:
    """Why `performed` is no proof of the injections in `want` (kind to declared ms). A line is proof only as '<kind> <1 to 9 ASCII digits>' with a kind that
    is declared (or 'join-timed-out', itself a fault): an unknown label, a longer number or anything else is a fault, never skipped and never raised. Every line
    of a kind must show nine tenths of its ms, and a kind named in `counts` must have exactly that many lines. A join line names its load session
    ('join-held#2', 'join-lag#2'); with `sessions`, the proven ones of a kind must be 1 to `sessions`, each once.
    A limit (sol r3 on cbdeaa6c, B2): elapsed time cannot tell a sleep from a host pause of the same length, so a removed sleep can pass on a run the host
    paused that long inside its stopwatch, and that run is a slower one of the same kind."""
    got: dict[str, list[int]] = {}
    numbers: dict[str, list[int]] = {}
    faults = []
    for line in performed:
        m = re.fullmatch(r"([^\s#]+)(?:#([0-9]{1,9}))? ([0-9]{1,9})", line) if isinstance(line, str) else None
        if m and (m[1] in want or m[1] == "join-timed-out") and (m[2] is None or m[1].startswith("join-")):
            got.setdefault(m[1], []).append(int(m[3]))
            numbers.setdefault(m[1], []).append(int(m[2] or 0))
        else:
            faults.append(f"unreadable evidence line: {line!r:.80}")
    for kind in ("join-held", "join-lag"):
        proven = sorted(numbers.get(kind, []))
        if sessions is not None and kind in want and proven and proven != list(range(1, sessions + 1)):
            faults.append(f"{kind}: load sessions 1 to {sessions} expected, {proven[:8]} proven")
    if "join-timed-out" in got:
        faults.append(f"join-timed-out: Halt() returned false after {min(got['join-timed-out'])} ms, so no hold is proven")
    for kind, ms in want.items():
        seen = got.get(kind, [])
        if not seen or min(seen) * 10 < ms * 9:
            faults.append(f"{kind}: {ms} ms declared, {min(seen) if seen else 'none'} performed")
        elif counts and kind in counts and len(seen) != counts[kind]:
            faults.append(f"{kind}: {counts[kind]} performed at {ms} ms expected, {len(seen)} proven")
    return faults


def stall_faults(spec: dict, performed: list, sessions: int | None = None) -> list[str]:
    """The stalls a late-read scenario declares that its evidence does not show (the limit: evidence_faults). Each line of `performed` is '<kind> <ms>': a host
    stall's point and the real time around its sleep, 'helper' and the ms the counted clock moved, 'join-held#<session>' and 'join-lag#<session>' and the ms
    around the load worker's own hold and lag sleeps, 'join-timed-out' when Halt() returned false, 'step' and the backward ms the clock was first read with,
    or 'sleep' and the real ms around the first poll sleep. The record says how many load sessions started (`sessions`), and each needs its own join lines: a
    session whose line was lost is not covered by another's."""
    want, counts = {}, {}
    if "hostStall" in spec:
        want[spec["hostStall"]["at"]] = spec["hostStall"]["ms"]
        counts[spec["hostStall"]["at"]] = 1
    for key, kind in (("helperStallMs", "helper"), ("stepMs", "step"), ("sleepMs", "sleep")):
        if key in spec:
            want[kind], counts[kind] = spec[key], 1
    for key, kind in (("joinHoldMs", "join-held"), ("joinLagMs", "join-lag")):
        if key in spec:
            want[kind] = spec[key]
    unread = [f"{kind}: unreadable declaration {ms!r:.40}" for kind, ms in want.items() if type(ms) is not int]
    return unread + evidence_faults({kind: ms for kind, ms in want.items() if type(ms) is int}, performed, counts, sessions)


def sessions_of(case: dict) -> int:
    """How many load sessions a late-read case's record started, 0 when it names no whole number of them (no record, a helper that failed early, another
    type): a join proven beside 0 sessions is a fault."""
    said = case.get("sessions")
    return said if type(said) is int and 0 <= said <= 1000 else 0


def injection_faults(knobs: dict, performed: list) -> list[str]:
    """stall_faults for the B1 drivers' knobs (CP_*_MS and CP_HOST_PAUSE): each declared injection is one line, named for its knob or its pause point, with the
    real time its sleep took; an undeclared line is a fault too, and so is a declaration that is no whole number of ms (PowerShell would round it)."""
    want, faults = {}, []
    for knob, value in knobs.items():
        if not value:
            continue
        for one in value.split(",") if knob == "CP_HOST_PAUSE" else [f"={value}"]:
            point, _, ms = one.partition("=")
            if re.fullmatch(r"[0-9]{1,9}", ms):
                want[f"pause-{point}" if knob == "CP_HOST_PAUSE" else knob] = int(ms)
            else:
                faults.append(f"{knob}: unreadable declaration {one!r:.40}")
    return faults + evidence_faults(want, performed, dict.fromkeys(want, 1))


def wall_stall_faults(work: Path, cases: dict, ms: int) -> list[str]:
    """injection_faults for CP_WALL_STALL_MS in a feed driver's run: one proof in each case's directory."""
    faults = []
    for case in cases:
        said = read_witness(work / case / "injected.CP_WALL_STALL_MS")
        performed = [] if said is None else [f"CP_WALL_STALL_MS {said}"]
        faults += [f"{case}: {fault}" for fault in injection_faults({"CP_WALL_STALL_MS": str(ms)}, performed)]
    return faults


def read_witness(mark: Path) -> str | None:
    """A witness file's text, None when there is none; one that cannot be read or decoded reads as 'unreadable', a fault of its own case."""
    try:
        return mark.read_text(encoding="utf-8")
    except FileNotFoundError:
        return None
    except (OSError, UnicodeError):
        return "unreadable"
_LATE_READ_DRIVER_BODY = HELPER_SOURCE + r"""
$cat = "[Diagnostics.PerformanceCounterCategory]::new('Processor Information')"
if (-not $hb.Contains($cat)) { throw 'the helper no longer reads the Processor Information category (the stub anchor)' }
$hb = $hb.Replace($cat, '$cpFakeCat')
# sol r1 on 913dd0fe (B3): the helper's generator text is allowed only as it is, as in B1_DRIVER (a list of refused clock reads and waits always has one more
# spelling: a stopwatch made with ::new() and .Start(), a Thread sleep). Checked after the counter stub, as B1_DRIVER hashes it, and before any other change.
$cpFns = (@('Format-CorePartitionMask', 'Get-CorePartitionTopology', 'Test-CorePartitionMaskClass') | ForEach-Object { $fn[$_] }) -join "`n"
$hbSha = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes(($cpFns + "`n" + $hb).Replace("`r`n", "`n"))))
if ($hbSha -cne $cpHelperPin) { throw "the helper body is not the pinned one (sha256 $hbSha)" }
# Every clock read of the helper's goes through the double. A helper whose reads this no longer finds is refused here, so the step cannot go missing unnoticed.
# CI-FLAKE-CORE-PARTITION-PID-REUSE-R2-FRESH-IDENTITY-1: the helper runs on a counted clock, as in B1_DRIVER: it stands at launch +30 s and only the helper's
# own waits move it, each by the amount the scenario plans (its poll sleep, the hold of its load join, helperStallMs). Every made-up start is placed on that
# clock, so the time the host takes between the enumeration that lists a process and the helper's reads of it (0.95 s and 2.03 s on hosted Windows, over the
# 0.8 s the app's 1 s age leaves) is in no stamp and no verdict. A clock read or wait the counted clock does not count is refused by the helper pin above.
# (The record's monoBaseMs is still the host's; no assertion of this driver reads it.)
$hb = ($hb -replace '\[DateTime\]::UtcNow|\$dt::UtcNow', '(Get-CpNow)').Replace('$cw = [Diagnostics.Stopwatch]::StartNew()', '$cw = New-CpWatch')
if ($hb -match 'UtcNow|::Now\b|StartNew|Get-Date|TickCount' -or [regex]::Matches($hb, 'GetTimestamp').Count -ne 1 -or -not $hb.Contains('$cw = New-CpWatch')) { throw 'the helper reads a clock the counted clock does not replace' }
# The helper's other wait, the join of its load worker, comes before it stamps the app gone (adversary A1 on 815060ee). At both places that make it, the join
# is counted as exactly the hold the scenario plans (joinHoldMs): a long one is in the endpoint gap, as in the job. The real time it took is not counted (sol
# r1 on 913dd0fe B1: a host stall there was charged to the gap); it is recorded, to show the hold happened.
if ([regex]::Matches($hb, '\$ld\.Halt\(\)').Count -ne 2) { throw 'the helper no longer joins its load worker at two places (the join anchor)' }
$hb = $hb.Replace('$ld.Halt()', '(Stop-CpLoad $ld)')
# joinHoldMs: the load worker ends that long after it leaves its loop at the stop flag
$lt = 'Interlocked.Add(ref total, (long)b.Length * 8); }'
if (-not $hb.Contains($lt)) { throw 'the helper no longer has the load worker loop (the join-hold anchor)' }
$lf = 'volatile bool stop; long total; Thread[] w;'
if (-not $hb.Contains($lf)) { throw 'the helper no longer has the load class fields (the join-witness anchor)' }
# adversary A3 on bc6ab562: the worker times its own hold and lag, each apart, so neither stands in for the other and host time around Halt() is neither
$hb = $hb.Replace($lf, $lf + ' public long cpHeld, cpLag;').Replace($lt, $lt + ' var cpW = System.Diagnostics.Stopwatch.StartNew(); System.Threading.Thread.Sleep(int.Parse(System.Environment.GetEnvironmentVariable("CP_LATE_JOIN_HOLD"))); cpHeld = cpW.ElapsedMilliseconds; cpW.Restart(); System.Threading.Thread.Sleep(int.Parse(System.Environment.GetEnvironmentVariable("CP_LATE_JOIN_LAG"))); cpLag = cpW.ElapsedMilliseconds;')
# sol r2 on 18762e90 (B1): the load worker is a real thread, and when the host next runs it is not under test here (B4_DRIVER holds one past the 5000 ms
# join), so the join waits for it, as in B1_DRIVER: no verdict of this driver depends on a real deadline. A worker that never ends is the driver's 120 s kill.
$lj = 't.Join(5000)'
if (-not $hb.Contains($lj)) { throw 'the helper no longer joins its load workers (the join anchor)' }
$hb = $hb.Replace($lj, 't.Join(-1)')
$prelude = @'
$cpFakeCat = [pscustomobject]@{}; $cpFakeCat | Add-Member -MemberType ScriptMethod -Name ReadCategory -Value { if ($global:cpSpec.catThrow) { throw [InvalidOperationException]::new('Category does not exist.') }; @{} }
$global:cpPoll = 0
$global:cpSpec = $env:CP_SPEC | ConvertFrom-Json
$global:cpLaunch = [DateTime]::new([int64]$env:CP_LAUNCH_TICKS, [DateTimeKind]::Utc)
$global:cpMs = [long]0
function Get-CpUnstepped { $global:cpLaunch.AddMilliseconds(30000 + $global:cpMs) }
function New-CpWatch { $w = [pscustomobject]@{ from = $global:cpMs }
    $w | Add-Member -MemberType ScriptProperty -Name ElapsedMilliseconds -Value { [long]($global:cpMs - $this.from) }
    $w | Add-Member -MemberType ScriptProperty -Name Elapsed -Value { [TimeSpan]::FromMilliseconds([double]($global:cpMs - $this.from)) }
    $w }
function Get-CpNow { $n = Get-CpUnstepped; if ($global:cpPoll -ge [math]::Max(1, [int]$global:cpSpec.stepFrom) -and $global:cpSpec.stepMs) { $s = $n.AddMilliseconds(-$global:cpSpec.stepMs)
    # adversary A5 on 64c54bcd: the backward step is proven by the first stepped read
    if (-not $global:cpStepped) { $global:cpStepped = $true; Add-CpStall 'step' ([long]($n - $s).TotalMilliseconds) }; $s } else { $n } }
# evidence that cannot be written is a stall reported as not performed, never a throw into the helper (it would join its load worker a second time)
function Add-CpStall([string]$Kind, [long]$Ms) { try { [IO.File]::AppendAllText("$($env:CP_POLLS)stalls", "$Kind $Ms`n") } catch { } }
# a worker that did not join (Halt() false after 5000 ms) may never have run its hold: that is recorded as a timed-out join, which no other join's hold covers
function Stop-CpLoad($Load) { $w = [Diagnostics.Stopwatch]::StartNew(); $joined = $Load.Halt()
    if ($global:cpSpec.joinHoldMs -or $global:cpSpec.joinLagMs) {
        if (-not $joined) { Add-CpStall 'join-timed-out' $w.ElapsedMilliseconds } else {
            if ($global:cpSpec.joinHoldMs) { Add-CpStall "join-held#$([int]$rec.load.sessions)" ([long]$Load.cpHeld) }
            if ($global:cpSpec.joinLagMs) { Add-CpStall "join-lag#$([int]$rec.load.sessions)" ([long]$Load.cpLag) } } }
    Wait-CpHost 'join'; if ($joined) { $global:cpMs += [long]$global:cpSpec.joinHoldMs }; $joined }
# enum, path and start hold the first pass; join holds the helper between its load worker's join returning and its next clock read, at whatever pass that is
function Wait-CpHost([string]$At) { if ($global:cpSpec.hostStall.at -eq $At -and ($At -eq 'join' -or $global:cpPoll -eq 1) -and -not $global:cpHeld) {
    $global:cpHeld = $true; $w = [Diagnostics.Stopwatch]::StartNew(); [Threading.Thread]::Sleep([int]$global:cpSpec.hostStall.ms); Add-CpStall $At $w.ElapsedMilliseconds } }
function Test-CpFails($Up, $From) { ($Up -eq -1) -or ($null -ne $Up -and $global:cpPoll -le $Up) -or ($null -ne $From -and $global:cpPoll -ge $From) }
$global:cpDoubles = @(foreach ($s in @($global:cpSpec.procs)) {
    $d = [pscustomobject]@{ Id = [int]$s.id; cpS = $s; PriorityClass = 'Normal'; ProcessorAffinity = [int64]4095 }
    $d | Add-Member -MemberType ScriptMethod -Name Refresh -Value { }
    $d | Add-Member -MemberType ScriptProperty -Name HasExited -Value { if ($null -ne $this.cpS.exitedNullAt -and $global:cpPoll -ge $this.cpS.exitedNullAt -and ($null -eq $this.cpS.exitedNullTo -or $global:cpPoll -le $this.cpS.exitedNullTo)) { return $null }
        if ($this.cpS.byPid) { $o = Get-CpOccupant $this.Id; return ($null -eq $o -or $global:cpPoll -ge $o.cpS.goneAt) }
        $global:cpPoll -ge $this.cpS.goneAt }
    $d | Add-Member -MemberType ScriptMethod -Name Refresh -Force -Value { if ($global:cpPoll -eq $this.cpS.exitedThrowAt) { throw [ComponentModel.Win32Exception]::new(5) } }
    $d | Add-Member -MemberType ScriptProperty -Name Handle -Value { if ($this.cpS.handleFail) { throw [ComponentModel.Win32Exception]::new(5) }; [IntPtr]1 }
    $d | Add-Member -MemberType ScriptProperty -Name Path -Value {
        $s = $this.cpS; Wait-CpHost 'path'
        if ((Test-CpFails $s.pathFail $s.pathFailFrom) -or $global:cpPoll -eq $s.pathFailAt -or ($this.cpFresh -and (Test-CpFails $null $s.idPathFailFrom))) { if ($s.pathMode -eq 'throw') { throw [ComponentModel.Win32Exception]::new(5) }; return '' }
        # r3 (Dot pr-777 I3): 'angstrom' is the app's path with its U+00C5 (appExe) swapped for U+212B ANGSTROM SIGN, the same length, equal under culture
        # comparison and different under ordinal; 'case' is the app's path with every ASCII lower-case letter upper-cased (the same file).
        if ($s.exe -eq 'other') { 'C:\elsewhere\mlvfake.exe' } elseif ($s.exe -eq 'soft') { $env:MLV_CP_EXE -replace 'mlvfake\.exe$', "mlv$([char]0xAD)fake.exe" } elseif ($s.exe -eq 'angstrom') {
            $env:MLV_CP_EXE.Replace([string][char]0xC5, [string][char]0x212B) } elseif ($s.exe -eq 'case') { [regex]::Replace($env:MLV_CP_EXE, '[a-z]', { $args[0].Value.ToUpperInvariant() }) } else { $env:MLV_CP_EXE } }
    $d | Add-Member -MemberType ScriptProperty -Name StartTime -Value {
        $s = $this.cpS; Wait-CpHost 'start'
        if ((Test-CpFails $s.startFail $s.startFailFrom) -or $global:cpPoll -eq $s.startFailAt -or ($this.cpFresh -and (Test-CpFails $null $s.idStartFailFrom))) { throw [ComponentModel.Win32Exception]::new(5) }
        if ($null -ne $s.recycleAt -and $global:cpPoll -ge $s.recycleAt) { if ($null -eq $global:cpNew) { $global:cpNew = (Get-CpUnstepped).AddSeconds(3) }; return $global:cpNew }
        if ($null -ne $s.startBeforeFirstPollMs) { return $global:cpT1.AddMilliseconds(-$s.startBeforeFirstPollMs) }
        # CORE-PARTITION-PREDECESSOR-CLOCK-STEP-1: a process started after the launch (startSec >= 0) is stamped startSec - 2 s from enumeration 1, so the
        # app (startSec 1) started 1 s before the helper's first listing, as a runner-launched app is seen within a poll of its start (it was 29 s before
        # it, the shape a successor first seen after the app exited has). A process started before the launch (startSec < 0) stays relative to it.
        if ($s.startSec -ge 0) { return $global:cpT1.AddSeconds($s.startSec - 2) }
        $global:cpLaunch.AddSeconds($s.startSec) }
    $d })
# CORE-PARTITION-HELPER-PID-REUSE-1: Get-Process -Id is the pid's occupant now (never counted as an enumeration): the double listed on that pid at this count, or
# one whose idFrom/idTo say it holds the pid without being listed by name (another executable on the pid). byPid: no handle is held on the double, so its
# HasExited, like a real Process's with no handle, opens the pid and reads whatever process holds it now (alive until that occupant's goneAt).
# r2 (Dot pr-777 I1): -Id returns a fresh object (a copy of the occupant, marked cpFresh), as the real cmdlet does, so idPathFailFrom/idStartFailFrom fail
# only the identity re-read's Path or StartTime on that fresh object from that enumeration count on, never the listing's reads or the liveness query.
function Get-CpOccupant([int]$Id) { @($global:cpDoubles | Where-Object { $_.Id -eq $Id -and $global:cpPoll -ge $(if ($null -ne $_.cpS.idFrom) { $_.cpS.idFrom } else { $_.cpS.from }) -and $global:cpPoll -le $(if ($null -ne $_.cpS.idTo) { $_.cpS.idTo } else { $_.cpS.to }) }) | Select-Object -Last 1 }
function Get-Process { [CmdletBinding()] param([string]$Name, [int]$Id)
    if ($PSBoundParameters.ContainsKey('Id')) { $o = Get-CpOccupant $Id; if ($null -eq $o) { return }; $f = $o.psobject.Copy(); $f | Add-Member -NotePropertyName cpFresh -NotePropertyValue 1; return $f }
    $global:cpPoll++
    if ($global:cpPoll -eq 1) { $global:cpT1 = Get-CpUnstepped }
    [IO.File]::AppendAllText($env:CP_POLLS, "$((Get-CpUnstepped).Ticks)`n")
    # the helper's own monotonic stamp of this enumeration ($cw is the helper's stopwatch; this function runs in its scope)
    [IO.File]::AppendAllText("$($env:CP_POLLS)ms", "$($cw.ElapsedMilliseconds)`n")
    if ($global:cpPoll -eq $(if ($global:cpSpec.stopAt) { [int]$global:cpSpec.stopAt } else { 8 })) { [IO.File]::WriteAllText($env:MLV_CP_MEASURED, '5000'); [IO.File]::WriteAllText($env:MLV_CP_STOP, 'stop') }
    Wait-CpHost 'enum'
    if ($global:cpPoll -eq 1 -and $global:cpSpec.helperStallMs) { $at = $global:cpMs; $global:cpMs += [int]$global:cpSpec.helperStallMs; Add-CpStall 'helper' ($global:cpMs - $at) }
    $global:cpDoubles | Where-Object { $global:cpPoll -ge $_.cpS.from -and $global:cpPoll -le $_.cpS.to } }
function Start-Sleep { param([int]$Milliseconds) $z = [math]::Max(20, [int]$global:cpSpec.sleepMs); $w = [Diagnostics.Stopwatch]::StartNew(); [Threading.Thread]::Sleep($z); $real = $w.ElapsedMilliseconds; $global:cpMs += $z
    # sol r3 on cbdeaa6c (B1): the witness is the time that really passed around the sleep, not the number asked for
    if ($global:cpSpec.sleepMs -and -not $global:cpSlept) { $global:cpSlept = $true; Add-CpStall 'sleep' $real } }
'@
$src = $prelude + "`n" + $cpFns + "`n" + $hb
$out = [ordered]@{}
$names = @($scenarios.PSObject.Properties.Name)
# a stall this driver would skip, round or read backwards is refused, never run as no stall (adversary A2 and A4 on 815060ee; sol r1 on 913dd0fe B2): a key
# it does not read, a stall point it does not have, or a duration that is no whole number of ms from 1 to its cap (a held or lagging worker is real time
# inside this driver's 120 s kill; joinHoldMs stays under the helper's own 5000 ms join, which the job gives it)
$cpCaps = @{ hostStall = 10000; helperStallMs = 10000; joinHoldMs = 4000; joinLagMs = 10000; stepMs = 10000; sleepMs = 1000; stopAt = 100; stepFrom = 100; threads = 8; catThrow = 1 }
$cpKeys = 'procs', 'threads', 'sleepMs', 'stopAt', 'stepMs', 'stepFrom', 'catThrow', 'appExe', 'hostStall', 'helperStallMs', 'joinHoldMs', 'joinLagMs'
$cpPoints = 'enum', 'path', 'start', 'join'
# Array.IndexOf, never -cnotin: that is a culture comparison, which ignores a soft hyphen or a zero-width character inside a name (adversary A2 on 11cc1fec)
foreach ($n in $names) { $s = $scenarios.$n
    foreach ($p in $s.PSObject.Properties) {
        if ([array]::IndexOf($cpKeys, $p.Name) -lt 0) { throw "$n has a key this driver does not read: $($p.Name)" }
        if (-not $cpCaps.ContainsKey($p.Name)) { continue }
        $ms = $p.Value
        if ($p.Name -ceq 'hostStall') {
            if ($p.Value -isnot [Management.Automation.PSCustomObject] -or [array]::IndexOf($cpPoints, $p.Value.at) -lt 0) { throw "$n names no stall point: $($p.Value.at)" }
            # .at and .ms read a name in any case, and an extra name would be dropped: the object is exactly those two
            foreach ($inner in $p.Value.PSObject.Properties.Name) { if ([array]::IndexOf(@('at', 'ms'), $inner) -lt 0) { throw "$n has a hostStall name this driver does not read: $inner" } }
            $ms = $p.Value.ms }
        if ($ms -isnot [long] -or $ms -lt 1 -or $ms -gt $cpCaps[$p.Name]) { throw "$n has a $($p.Name) that is no whole number of ms from 1 to $($cpCaps[$p.Name]): $ms" } }
    # sol r3 on cbdeaa6c (B4): of a double's own numbers these five are checked; its other counts are not
    foreach ($d in @($s.procs)) { foreach ($k in 'id', 'from', 'to', 'goneAt', 'startSec') { $v = $d.$k; if ($null -ne $v -and ($v -isnot [long] -or $v -lt -100000 -or $v -gt 100000)) { throw "$n has a double's $k that is no whole number from -100000 to 100000: $v" } } }
    # adversary A1 on 64c54bcd: every double can own a load session, and each join of one takes the hold and the lag in real time; with the host stall they
    # must leave half of the 120 s kill to the helper, with the poll sleeps up to the stop (sol r3 B3: each one 20 ms at the least, as Start-Sleep runs it)
    # adversary A1 on 3bcefd6f: a recycled double has two start keys, so two sessions
    $real = ([long]$s.joinHoldMs + [long]$s.joinLagMs) * [math]::Max(1, @($s.procs).Count + @($s.procs | Where-Object { $null -ne $_.recycleAt }).Count) +[long]$s.hostStall.ms + [math]::Max(20, [long]$s.sleepMs) * $(if ($s.stopAt) { [long]$s.stopAt } else { 8 })
    if ($real -gt 60000) { throw "$n declares $real ms of real stalls, over the 60000 ms that fit the helper's kill" } }
for ($b = 0; $b -lt $names.Count; $b += 4) {
    $runs = @(foreach ($mode in @($names[$b..([math]::Min($b + 3, $names.Count - 1))])) {
        $spec = $scenarios.$mode
        $dir = Join-Path $env:CP_DIR $mode
        [void](New-Item -ItemType Directory -Path $dir)
        $hp = Join-Path $dir 'helper.ps1'; [IO.File]::WriteAllText($hp, $src)
        $launch = [DateTime]::new(2026, 1, 1, 0, 0, 0, [DateTimeKind]::Utc).Ticks
        [IO.File]::WriteAllText((Join-Path $dir 'launch'), [string]$launch)
        $threads = $(if ($null -ne $spec.threads) { [int]$spec.threads } else { 0 })
        $psi = [Diagnostics.ProcessStartInfo]::new("$env:ProgramFiles\PowerShell\7\pwsh.exe", "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File `"$hp`"")
        $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
        $psi.Environment['CP_SPEC'] = ($spec | ConvertTo-Json -Compress -Depth 6); $psi.Environment['CP_LAUNCH_TICKS'] = [string]$launch; $psi.Environment['CP_POLLS'] = Join-Path $dir 'polls'
        $psi.Environment['CP_LATE_JOIN_HOLD'] = [string][int]$spec.joinHoldMs; $psi.Environment['CP_LATE_JOIN_LAG'] = [string][int]$spec.joinLagMs
        $psi.Environment['MLV_CP_EXE'] = Join-Path $dir $(if ($spec.appExe) { [string]$spec.appExe } else { 'mlvfake.exe' })
        $psi.Environment['MLV_CP_STOP'] = Join-Path $dir 'stop'
        $psi.Environment['MLV_CP_READY'] = Join-Path $dir 'ready'
        $psi.Environment['MLV_CP_OUT'] = Join-Path $dir 'helper.json'
        $psi.Environment['MLV_CP_LAUNCH'] = Join-Path $dir 'launch'
        $psi.Environment['MLV_CP_MEASURED'] = Join-Path $dir 'measured'
        $psi.Environment['MLV_CP_BENCH'] = '4095'; $psi.Environment['MLV_CP_LOAD'] = '0'; $psi.Environment['MLV_CP_HELPER'] = '1'; $psi.Environment['MLV_CP_THREADS'] = [string]$threads
        $psi.Environment['MLV_CP_NONCE'] = 'late-read'; $psi.Environment['MLV_CP_DEADLINE_MS'] = '60000'
        @{ mode = $mode; dir = $dir; launch = $launch; threads = $threads; h = [Diagnostics.Process]::Start($psi) } })
    foreach ($run in $runs) {
        if (-not $run.h.WaitForExit(120000)) { $run.h.Kill(); throw "the $($run.mode) helper did not end" }
        # a helper that published no record is reported as such, so one scenario cannot take the others down with it
        $rec = $(try { [IO.File]::ReadAllText((Join-Path $run.dir 'helper.json')) | ConvertFrom-Json } catch { $null })
        $stalls = @(try { if (Test-Path -LiteralPath (Join-Path $run.dir 'pollsstalls')) { [IO.File]::ReadAllLines((Join-Path $run.dir 'pollsstalls')) } } catch { 'the stall evidence could not be read' })
        if ($null -eq $rec) { $out[$run.mode] = [ordered]@{ exit = $run.h.ExitCode; record = $false; stalls = $stalls }; continue }
        if ($scenarios.($run.mode).catThrow) { $out[$run.mode] = [ordered]@{ exit = $run.h.ExitCode; record = $true; errors = @($rec.errors); stalls = $stalls }; continue }
        # CORE-PARTITION-PREDECESSOR-CLOCK-STEP-1: the runner's window is the one a runner reports: launched 0.2 s before the app's start (the first 5000
        # recorded; the launch +1 s when none is) and its exit stamped when the job wrote the stop, the stop enumeration's stamp (none: no end, which the
        # verdict refuses as measured-window-unknown)
        $fa = @(@($rec.instances) | Where-Object { $null -ne $_ -and $_.pid -eq 5000 })
        $start = $(if ($fa.Count -gt 0) { [int64]$fa[0].startUtcTicks } else { ([DateTime]::new($run.launch, [DateTimeKind]::Utc)).AddSeconds(1).Ticks }) - 2000000
        $end = [int64]@([IO.File]::ReadAllLines((Join-Path $run.dir 'polls')))[$(if ($scenarios.($run.mode).stopAt) { [int]$scenarios.($run.mode).stopAt } else { 8 }) - 1]
        $v = Test-CorePartitionMeasuredApp $rec 5000 $start $end 0
        $s = Get-CorePartitionScalars $rec ([ordered]@{ reasons = [ordered]@{} }) 4095 ([int64]$rec.helperAffinityObserved) $run.threads @{ value = 1; why = $null } $null $false -MeasuredPid 5000 -MeasuredStartTicks $start -MeasuredEndTicks $end
        $named = @(@($rec.instances) + @($rec.others) | Where-Object { $null -ne $_ -and $null -eq $_.unidentified })
        $by = [ordered]@{}
        foreach ($i in $named) { $by[[string]$i.pid] = [ordered]@{ start = [int64]$i.startUtcTicks; first = [int64]$i.firstSeenUtcTicks; last = [int64]$i.lastSeenUtcTicks; firstMs = $i.firstMs; aliveMs = $i.aliveMs; goneMs = $i.goneMs; loadSec = $i.loadSec; loadJoined = $i.loadJoined } }
        $out[$run.mode] = [ordered]@{ exit = $run.h.ExitCode; endedBy = $rec.endedBy; app = $rec.app.pid; launch = $run.launch
            instances = @(@($rec.instances) | Where-Object { $null -ne $_ } | ForEach-Object { $_.pid })
            others = @(@($rec.others) | Where-Object { $null -ne $_ -and $null -eq $_.unidentified } | ForEach-Object { $_.pid })
            unidentified = @(@($rec.others) | Where-Object { $null -ne $_ -and $null -ne $_.unidentified } | ForEach-Object { $_.pid })
            by = $by; sessions = $rec.load.sessions; loadSec = $rec.load.seconds; vwhy = [string]$v.why; bench = $s.benchAffinityApplied; why = [string]$s.corePartitionNullReasons; skew = $rec.clockSkewMaxMs
            stalls = $stalls
            polls = @([IO.File]::ReadAllLines((Join-Path $run.dir 'polls')) | ForEach-Object { [int64]$_ })
            pollsMs = @([IO.File]::ReadAllLines((Join-Path $run.dir 'pollsms')) | ForEach-Object { [int64]$_ })
            appSampleMs = @(@($rec.samples) | Where-Object { $null -ne $_ -and $_.app } | ForEach-Object { [int64]$_.m })
            firstApp = @(@($rec.instances) | Where-Object { $null -ne $_ -and $_.pid -eq 5000 } | ForEach-Object { [ordered]@{ start = [int64]$_.startUtcTicks; aliveMs = $_.aliveMs; goneMs = $_.goneMs; pinned = $_.pinned } })[0] }
    }
}
$out | ConvertTo-Json -Compress -Depth 6
"""
LATE_READ_DRIVER = "$scenarios = @'\n" + json.dumps(LATE_READ_SCENARIOS) + "\n'@ | ConvertFrom-Json\n" + _LATE_READ_DRIVER_BODY

# The same defect with nothing doubled but the counter category: a real process (a copy of PING.EXE, never MLVApp) held by CREATE_SUSPENDED, so its
# loader has not run and MainModule cannot read it, exactly the state a poll can catch a just-launched process in. The driver orders itself on the
# helper's enumeration count, not on time: the process is resumed only after two whole enumerations listed it suspended.
REAL_SUSPENDED_DRIVER = HELPER_SOURCE + r"""
$cat = "[Diagnostics.PerformanceCounterCategory]::new('Processor Information')"
if (-not $hb.Contains($cat)) { throw 'the helper no longer reads the Processor Information category (the stub anchor)' }
$hb = $hb.Replace($cat, '$cpFakeCat')
$prelude = @'
$cpFakeCat = [pscustomobject]@{}; $cpFakeCat | Add-Member -MemberType ScriptMethod -Name ReadCategory -Value { @{} }
$global:cpPoll = 0
function Get-Process { [CmdletBinding()] param([string]$Name, [int]$Id)
    if ($PSBoundParameters.ContainsKey('Id')) { return (Microsoft.PowerShell.Management\Get-Process -Id $Id -ErrorAction SilentlyContinue) }
    $global:cpPoll++
    [IO.File]::WriteAllText($env:CP_POLLS, [string]$global:cpPoll)
    Microsoft.PowerShell.Management\Get-Process -Name $Name -ErrorAction SilentlyContinue }
'@
$src = $prelude + "`n" + ((@('Format-CorePartitionMask', 'Get-CorePartitionTopology', 'Test-CorePartitionMaskClass') | ForEach-Object { $fn[$_] }) -join "`n") + "`n" + $hb
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class CpSuspended {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct SI { public int cb; public string r; public string d; public string t; public int x, y, xs, ys, xc, yc, fa, fl; public short sw, c2; public IntPtr r2, i, o, e; }
    [StructLayout(LayoutKind.Sequential)]
    public struct PI { public IntPtr hp, ht; public int pid, tid; }
    [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool CreateProcessW(string app, System.Text.StringBuilder cmd, IntPtr pa, IntPtr ta, bool inherit, uint flags, IntPtr env, string cwd, ref SI si, out PI pi);
    [DllImport("kernel32", SetLastError = true)] public static extern uint ResumeThread(IntPtr t);
    public static PI Start(string exe, string args) {
        SI si = new SI(); si.cb = Marshal.SizeOf(si); PI pi;
        if (!CreateProcessW(exe, new System.Text.StringBuilder("\"" + exe + "\" " + args), IntPtr.Zero, IntPtr.Zero, false, 0x08000004u, IntPtr.Zero, null, ref si, out pi)) { throw new System.ComponentModel.Win32Exception(); }
        return pi;
    }
}
"@
$dir = $env:CP_DIR
$exe = Join-Path $dir 'mlvfake.exe'
Copy-Item -LiteralPath 'C:\Windows\System32\PING.EXE' -Destination $exe
$hp = Join-Path $dir 'helper.ps1'; [IO.File]::WriteAllText($hp, $src)
$pf = Join-Path $dir 'polls'
$launch = [DateTime]::UtcNow.Ticks
[IO.File]::WriteAllText((Join-Path $dir 'launch'), [string]$launch)
$psi = [Diagnostics.ProcessStartInfo]::new("$env:ProgramFiles\PowerShell\7\pwsh.exe", "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File `"$hp`"")
$psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
$psi.Environment['CP_POLLS'] = $pf
$psi.Environment['MLV_CP_EXE'] = $exe
$psi.Environment['MLV_CP_STOP'] = Join-Path $dir 'stop'
$psi.Environment['MLV_CP_READY'] = Join-Path $dir 'ready'
$psi.Environment['MLV_CP_OUT'] = Join-Path $dir 'helper.json'
$psi.Environment['MLV_CP_LAUNCH'] = Join-Path $dir 'launch'
$psi.Environment['MLV_CP_MEASURED'] = Join-Path $dir 'measured'
$psi.Environment['MLV_CP_BENCH'] = '4095'; $psi.Environment['MLV_CP_LOAD'] = '0'; $psi.Environment['MLV_CP_HELPER'] = '1'; $psi.Environment['MLV_CP_THREADS'] = '0'
$psi.Environment['MLV_CP_NONCE'] = 'real-suspended'; $psi.Environment['MLV_CP_DEADLINE_MS'] = '180000'
$h = [Diagnostics.Process]::Start($psi)
# Opened shared for writing: a plain ReadAllText here makes the helper's WriteAllText throw a sharing violation inside its loop, which ends the helper early. A read that
# still fails gives the last count, never 0, so 'the next N enumerations' cannot be satisfied at once.
$global:cpLastPolls = 0
function Get-CpPolls {
    try {
        $s = [IO.FileStream]::new($pf, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)
        try { $t = [IO.StreamReader]::new($s).ReadToEnd() } finally { $s.Dispose() }
        if ($t) { $global:cpLastPolls = [int]$t }
    } catch { }
    $global:cpLastPolls
}
function Wait-CpPolls([int]$N) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ((Get-CpPolls) -lt $N) { if ($h.HasExited -or $sw.ElapsedMilliseconds -gt 120000) { throw "the helper reached only enumeration $(Get-CpPolls) of $N (exited=$($h.HasExited))" }; Start-Sleep -Milliseconds 20 }
}
$held = $null
try {
    Wait-CpPolls 1
    $info = [CpSuspended]::Start($exe, '-n 3 127.0.0.1')
    $held = [Diagnostics.Process]::GetProcessById($info.pid)
    # the first enumeration counted after the process exists lists it; the helper starts the next one only after it has read that one, and so on
    Wait-CpPolls ((Get-CpPolls) + 3)
    $pathWhileSuspended = [string](Microsoft.PowerShell.Management\Get-Process -Id $info.pid).Path
    $resumeTicks = [DateTime]::UtcNow.Ticks
    [void][CpSuspended]::ResumeThread($info.ht)
    [void]$held.WaitForExit(60000)
    $end = [DateTime]::UtcNow.Ticks
    # two more enumerations, so a pass has seen it gone before the stop arrives
    Wait-CpPolls ((Get-CpPolls) + 2)
    [IO.File]::WriteAllText((Join-Path $dir 'measured'), [string]$info.pid)
    [IO.File]::WriteAllText((Join-Path $dir 'stop'), 'stop')
    if (-not $h.WaitForExit(60000)) { $h.Kill(); throw 'the helper did not end' }
    $rec = [IO.File]::ReadAllText((Join-Path $dir 'helper.json')) | ConvertFrom-Json
    $app = $rec.app
    $v = $(if ($null -ne $app) { Test-CorePartitionMeasuredApp $rec $info.pid ([int64]$app.startUtcTicks - 5000000) $end 0 } else { Test-CorePartitionMeasuredApp $rec $info.pid ($launch - 5000000) $end 0 })
    [ordered]@{ measuredPid = $info.pid; pathWhileSuspended = $pathWhileSuspended; app = $app.pid; instances = @(@($rec.instances) | Where-Object { $null -ne $_ } | ForEach-Object { $_.pid })
        unidentified = @(@($rec.others) | Where-Object { $null -ne $_ -and $null -ne $_.unidentified } | ForEach-Object { $_.pid }); vwhy = [string]$v.why; endedBy = $rec.endedBy
        launch = $launch; resume = $resumeTicks; start = $app.startUtcTicks; first = $app.firstSeenUtcTicks; last = $app.lastSeenUtcTicks; firstMs = $app.firstMs; aliveMs = $app.aliveMs; goneMs = $app.goneMs } | ConvertTo-Json -Compress
} finally {
    if ($null -ne $held -and -not $held.HasExited) { $held.Kill() }
    if (-not $h.HasExited) { $h.Kill() }
}
"""


@requires_windows_pwsh
class CorePartitionR10Tests(unittest.TestCase):
    """r10 (sol r9 B1-B4 on 8cf7e883): the literals against the generator's own consumers, readers, helper body and load class."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="core-partition-r10-")
        cls.addClassCleanup(cls._tmp.cleanup)
        cls.tmp = Path(cls._tmp.name)
        script = cls.tmp / "r10.ps1"
        script.write_text(LIFT + R10_PURE, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def drive(self, name: str, body: str, lift: bool, env_more: dict | None = None) -> dict:
        work = self.tmp / name
        work.mkdir()
        driver = self.tmp / f"{name}.ps1"
        driver.write_text((LIFT if lift else "") + body, encoding="utf-8")
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": str(work), **(env_more or {})})
        self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        if "Add-CpDone" in body:  # a B1 driver: every declared injection has its witness in every mode, and no other has one (sol r2 on 18762e90, B2)
            for mode, case in got.items():
                if faults := injection_faults(env_more or {}, case["injected"]):
                    self.fail(f"{name}/{mode} did not perform the injections it declares: {faults}")
        return got

    def test_b1_a_helper_descheduled_after_its_alive_query_reports_the_real_observation_gap(self) -> None:
        """B1 (sol r9 B1 = adversary r9 8cf7e883 A1), the real helper body: the alive stamp is taken before the liveness query, so a helper stalled
        1500 ms after the query that saw the app alive (the app exiting 100 ms into the stall) reports the whole alive-to-gone gap and the run is
        refused coverage-endpoint-gap; on 8cf7e883 the late stamp shrinks the gap to one poll and bench and load are accepted. Control: a tight poll."""
        self.check_b1(self.drive("b1", B1_DRIVER, True))

    def test_b1_a_slow_helper_setup_does_not_pre_empt_the_endpoint_gap_reason(self) -> None:
        """CORE-PARTITION-B1-RECUR-1 (merge_group runs 43971516626 and 44015460397, run 42740532903): on a slow hosted runner the helper's own setup
        (Add-Type compile, topology read) before its first poll took over 1.5 s, the double's birth stamp was taken before it, and the first sighting
        then read as past the runner-launch tolerance (measured-app-seen-after-runner-launch), which the verdict applies before the endpoint gap, so
        the reason the B1 test pins was never written. 3000 ms of injected setup time must change nothing: the fixture's birth stamp is taken when
        the helper first enumerates the process, never earlier."""
        self.check_b1(self.drive("b1-slow-setup", B1_DRIVER, True, {"CP_SETUP_DELAY_MS": "3000"}))

    def test_b1_a_pause_between_the_enumeration_and_the_first_sighting_does_not_pre_empt_the_endpoint_gap_reason(self) -> None:
        """CORE-PARTITION-B1-RECUR-1 r3 (sol r1 on 1706fb2d, blocker): the r1 fix stamped the double's birth inside Get-Process, so a pause between that
        enumeration and the helper's first-sighting stamp (the helper reads Handle, Path and StartTime in between) still pushed the first sighting past
        the runner-launch tolerance. 2000 ms injected right after the enumeration must change nothing: the birth is stamped at the last read the helper
        makes before it stamps first sight (the StartTime getter)."""
        self.check_b1(self.drive("b1-enum-pause", B1_DRIVER, True, {"CP_ENUM_DELAY_MS": "2000"}))

    def test_the_b1_doubles_exit_path_does_no_io_beyond_the_jobs_own_two_writes(self) -> None:
        """CORE-PARTITION-R14B-A1A-TIMING-1 (adversary 6006172f A1, major): the double's HasExited getter runs before the helper stamps the app gone,
        so every write in it delays that stamp. The exit path writes what the job's stop writes (the measured pid and the stop file, which carries the
        runner's end) and nothing else; only a row that declares a gone-read pause also writes that pause's witness, after the pause."""
        m = re.search(r"-Name HasExited -Value \{(.*?)\n    \$e \}", B1_DRIVER, re.S)
        self.assertIsNotNone(m, "the B1 double's HasExited getter changed shape")
        self.assertEqual(m.group(1).count("WriteAllText"), 2, f"the double's exit path writes more than the job's measured pid and stop file: {m.group(1)}")

    def check_b1(self, got: dict) -> None:
        """The stamps are counted, not timed (CORE-PARTITION-R10-B1-ENDPOINT-GAP-1): the tight gap is the helper's own poll sleep and the delayed one is
        that plus the whole 1500 ms stall, on any host."""
        delayed, tight = got["delayed"], got["tight"]
        for case in (delayed, tight):
            self.assertEqual(case["endedBy"], "stop-file", got)
            self.assertEqual(case["exit"], 0, got)
        self.assertGreater(delayed["goneMs"] - delayed["aliveMs"], 1000, f"the alive stamp hid the stall: {delayed}")
        self.assertEqual([delayed["bench"], delayed["load"]], [False, False], f"a stalled helper's understated endpoint was accepted: {delayed}")
        self.assertIn("appAffinityObserved=coverage-endpoint-gap", delayed["why"])
        self.assertIn("partitionLoadGBps=coverage-endpoint-gap", delayed["why"])
        self.assertLessEqual(tight["endpointMs"], 1000, tight)
        self.assertEqual((delayed["goneMs"] - delayed["aliveMs"]) - (tight["goneMs"] - tight["aliveMs"]), 1500, f"the endpoint gap is not the counted stall, or host time is in it: {got}")
        self.assertEqual([tight["bench"], tight["load"]], [True, True], f"a tight-poll exit was refused: {tight}")

    def test_r14b_a1_a_same_name_process_the_helper_cannot_identify_refuses_the_overlap_verdict(self) -> None:
        """adversary r14b (c05dc76b) A1, the real helper body: a same-name process alive across the whole run whose Path (or, on the app's path,
        StartTime) read throws was dropped from the helper's enumeration, so the overlap check never saw it and bench was accepted. It is now
        recorded unidentified and the run is refused same-path-instance-unidentified. Control: no second process, accepted as before."""
        self.check_r14b_a1(self.drive("r14b-a1", R14B_UNIDENTIFIED_DRIVER, True))

    def test_r14b_a1_a_slow_helper_teardown_does_not_read_as_the_measured_app_gone_before_the_runners_exit(self) -> None:
        """CORE-PARTITION-R14B-A1A-TIMING-1 (merge_group run 47604600930, PR 990 head c1c040c3, heavy shard 4/23): the control read
        [0, 'measured-app-gone-before-runner-exit', False, False] instead of [0, '', True, True]. The driver stamped the runner's end after the
        helper's process had ended; a loaded host took over 2 s between the helper's sighting of the app's exit and that stamp, so the app read as
        gone more than 2 s before the runner's exit. 3000 ms injected between the helper's stop and the driver's end read must change nothing: the
        end is the measured app's own exit, which precedes the helper's sighting of it. Every assertion of the base test, unchanged."""
        self.check_r14b_a1(self.drive("r14b-a1-slow-teardown", R14B_UNIDENTIFIED_DRIVER, True, {"CP_TEARDOWN_DELAY_MS": "3000"}))

    def test_b1_a_slow_helper_teardown_does_not_read_as_the_measured_app_gone_before_the_runners_exit(self) -> None:
        """CORE-PARTITION-R14B-A1A-TIMING-1, the B1 driver the r14b one is built on: the same 3000 ms between the helper's stop and the driver's end
        read must leave the delayed and tight cases exactly as check_b1 pins them."""
        self.check_b1(self.drive("b1-slow-teardown", B1_DRIVER, True, {"CP_TEARDOWN_DELAY_MS": "3000"}))

    def test_r14b_a1_a_starved_load_worker_does_not_read_as_the_load_not_applied(self) -> None:
        """CORE-PARTITION-R14B-A1A-TIMING-1 r2 (50x loop of r1, 1 failure in 50: the control read [0, '', True, False]): the helper's one load worker runs at
        BelowNormal and adds to its byte total only after a full pass, so a host that gives it no CPU for the double's whole 2.5 s life leaves loadBytes 0
        and partitionLoadApplied false, with no reason on the record. The double now stays alive until the worker's bytes have been read at an alive poll.
        6000 ms injected before the worker's first pass (a starved worker, deterministic) must change nothing. Every assertion of the base test, unchanged."""
        self.check_r14b_a1(self.drive("r14b-a1-starved-load", R14B_UNIDENTIFIED_DRIVER, True, {"CP_LOAD_STARVE_MS": "6000"}))

    def test_b1_a_starved_load_worker_does_not_read_as_the_load_not_applied(self) -> None:
        """CORE-PARTITION-R14B-A1A-TIMING-1 r2, the B1 driver the r14b one is built on: the same 6000 ms before the worker's first pass must leave the delayed
        and tight cases exactly as check_b1 pins them (the delayed case is refused for its endpoint gap whether or not the load ran)."""
        self.check_b1(self.drive("b1-starved-load", B1_DRIVER, True, {"CP_LOAD_STARVE_MS": "6000"}))

    def test_b1_a_host_pause_between_the_last_alive_read_and_the_gone_read_is_not_the_helpers_endpoint_gap(self) -> None:
        """CORE-PARTITION-R10-B1-ENDPOINT-GAP-1 (merge_group run 46856620660, heavy shard 4/23: endpointMs 7493, aliveMs 4993, goneMs 12486): a 7493 ms
        gap was observed between the tight control's last alive poll and the poll that saw it gone, its cause was not isolated, and the helper,
        correctly, refused the gap it had measured on the host's clock. 7000 ms of host time injected there must change nothing."""
        self.check_b1(self.drive("b1-host-pause", B1_DRIVER, True, {"CP_HOST_PAUSE": "alive-read=7000"}))

    def test_b1_a_host_pause_at_any_other_read_of_the_double_changes_nothing(self) -> None:
        """CORE-PARTITION-R10-B1-ENDPOINT-GAP-1, the class: 2500 ms of host time (over every tolerance the verdict applies) at each other read of the
        double (its enumeration, its birth, its exit), and a load worker the host does not let end for 6000 ms after the stop flag."""
        self.check_b1(self.drive("b1-host-pause-elsewhere", B1_DRIVER, True, {"CP_HOST_PAUSE": "enum=2500,birth=2500,gone-read=2500", "CP_LOAD_JOIN_HOLD_MS": "6000"}))

    def test_r14b_a1_a_host_pause_is_not_the_helpers_endpoint_gap(self) -> None:
        """CORE-PARTITION-R10-B1-ENDPOINT-GAP-1, the driver built on the B1 one: its control is refused for the same host pause."""
        self.check_r14b_a1(self.drive("r14b-a1-host-pause", R14B_UNIDENTIFIED_DRIVER, True, {"CP_HOST_PAUSE": "birth=2500,alive-read=2500"}))

    def test_b1_rejects_an_uncounted_wait_in_the_helper_body(self) -> None:
        """CORE-PARTITION-R10-B1-ENDPOINT-GAP-1 r2 (sol r1 blocker, catalogue 'explicit helper wait bypasses counted time'; adversary 27cdb2ef A1-A3 and
        ea7fcedd A1, A3): a wait the counted clock does not count, a second real clock, the poll sleep run more than once a poll or cut short by a lone
        CR, or a changed spliced function would let B1 accept a tight case that master catches. The driver's own guard block, sliced out of B1_DRIVER,
        judges each in one process with no helper launched; the unchanged text, first, is the control it must accept."""
        start = "$cpCounted = $true\n"
        end = "# The load worker is a real thread."
        self.assertEqual((B1_DRIVER.count(start), B1_DRIVER.count(end)), (1, 1), "B1_DRIVER changed shape around its guard block")
        head, tail = B1_DRIVER.split(start)
        judge = r"""
$base = $hb; $baseFns = $fn.Clone()
foreach ($m in ([IO.File]::ReadAllText($env:CP_MUTANTS) | ConvertFrom-Json)) {
    $hb = $base; $fn = $baseFns.Clone()
    if ($m.at) {
        $text = if ($m.target) { [string]$fn[$m.target] } else { $hb }
        if ([regex]::Matches($text, [regex]::Escape($m.at)).Count -ne 1) { throw "the wait-mutant anchor changed: $($m.at)" }
        $text = $text.Replace($m.at, $m.becomes)
        if ($m.target) { $fn[$m.target] = $text } else { $hb = $text }
    }
    try {
""" + start + tail.split(end)[0] + r"""
        'accepted'
    } catch { ([string]$_.Exception.Message -split "`n")[0] }
}
"""
        script = self.tmp / "b1-uncounted-wait.ps1"
        script.write_text(LIFT + head + judge, encoding="utf-8")
        gone = "$q.r.goneUtcTicks = & $clk"
        waits = (
            "[Threading.Thread]::Sleep(1200); ",
            "[System.Threading.Thread]::Sleep(1200); ",
            "[Threading.Tasks.Task]::Delay(1200).Wait(); ",
            "[Threading.Thread]::SpinWait(1000); ",
            "[Threading.Thread]::CurrentThread.Join(1200); ",
            "[void][System.Threading.Thread]::CurrentThread.'Join'(1200); ",
            "[void][System.Threading.Thread]::CurrentThread.$('Jo'+'in')(1200); ",
            "foreach ($unused in 1..3000000) { }; ",
            "Start-Sleep -Milliseconds 1200; ",
            "\n        Start-Sleep -m 200\n        ",
        )
        clock = "$cw = [Diagnostics.Stopwatch]::StartNew(); $ms = { $cw.ElapsedMilliseconds }"
        second = "$cw = [Diagnostics.Stopwatch]::StartNew(); $other = [Diagnostics.Stopwatch]::new(); $other.Start(); $ms = { $other.ElapsedMilliseconds }"
        poll = "Start-Sleep -m 200"
        mutants = [(gone, wait + gone) for wait in waits]
        mutants.append((clock, second))
        mutants += [(poll, f"foreach ($unused in 1..{n}) {{\n            {poll}\n        }}") for n in range(2, 7)]
        mutants.append((poll, "Start-Sleep -m 999"))
        # a lone CR at every position of the poll statement: PowerShell ends the line there
        mutants += [(poll, poll[:at] + "\r" + poll[at:]) for at in range(len(poll))]
        rows = [{"at": "", "becomes": "", "target": ""}] + [{"at": at, "becomes": becomes, "target": ""} for at, becomes in mutants]
        for name in ("Format-CorePartitionMask", "Get-CorePartitionTopology", "Test-CorePartitionMaskClass"):
            rows.append({"at": f"function {name}", "becomes": f"[Threading.Thread]::Sleep(1200); function {name}", "target": name})
        override = "function global:Start-Sleep([int]$Milliseconds) { [Threading.Thread]::Sleep($Milliseconds + 1200) }\n"
        rows.append({"at": "function Get-CorePartitionTopology", "becomes": override + "function Get-CorePartitionTopology", "target": "Get-CorePartitionTopology"})
        listed = self.tmp / "b1-uncounted-wait.json"
        listed.write_text(json.dumps(rows), encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": str(self.tmp), "CP_MUTANTS": str(listed)})
        said = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
        self.assertEqual((proc.returncode, len(said)), (0, len(rows)), f"the guard did not judge every row: {proc.stdout[-1500:]}{proc.stderr[-1500:]}")
        self.assertEqual(said[0], "accepted", "the unchanged helper text was refused")
        for row, verdict in zip(rows[1:], said[1:]):
            with self.subTest(target=row["target"] or "body", becomes=row["becomes"].strip()):
                self.assertTrue(verdict.startswith("the helper body is not the pinned one"), f"uncounted wait was not refused by the pin: {verdict}")

    def test_the_b1_doubles_exit_waits_for_the_load_worker_across_every_worker_delay_and_poll_phase(self) -> None:
        """CORE-PARTITION-R14B-A1A-TIMING-1 r2, TIMING_SWEEP over the double's exit gate on a fake clock: the worker's first-pass delay 0..36000 ms (500 ms
        steps, both sides of the 2500 ms minimum life and the 30000 ms cap) against four poll phases. At every point the double lives at least 2500 ms
        (the endpoint rows read its life), is read gone within the gate's own bound (the larger of 2500 ms and the worker's first byte, capped at 30000 ms,
        plus three polls), and keeps a non-zero byte count whenever the worker's first pass lands inside the cap with two polls to spare."""
        m = re.search(r"\$prelude = @'\n(.*?)\n'@", B1_DRIVER, re.S)
        self.assertIsNotNone(m, "the B1 driver's prelude changed shape")
        prelude = self.tmp / "b1-sweep-prelude.ps1"
        prelude.write_text(m.group(1), encoding="utf-8")
        rows = self.drive("b1-exit-sweep", B1_EXIT_SWEEP_DRIVER, False, {"CP_PRELUDE": str(prelude)})
        self.assertEqual(len(rows), 4 * 73, "every point of the sweep reported")
        pass_ms, poll_ms, minimum, cap = 20, 200, 2500, 30000
        bad = []
        for phase, starve, gone_at, kept in rows:
            first_byte = starve + pass_ms
            bound = min(max(minimum, first_byte), cap) + 3 * poll_ms
            if gone_at is None or gone_at < minimum or gone_at > bound or (first_byte + 2 * poll_ms <= cap and kept <= 0):
                bad.append((phase, starve, gone_at, kept, bound))
        self.assertEqual(bad, [], f"{len(bad)} of {len(rows)} points left the gate's bound or kept no load bytes (phase, worker delay, gone at, bytes kept, bound): {bad[:12]}")

    def test_no_inherited_fixture_knob_reaches_a_run_that_did_not_ask_for_it(self) -> None:
        """CORE-PARTITION-R10-B1-ENDPOINT-GAP-1 r3 (sol r2 blocker, catalogue 'inherited host pause reaches fake-clock exit sweep'): a CP_HOST_PAUSE or
        CP_SETUP_DELAY_MS already in the caller's environment reached the sweep, which re-runs the prelude at each of its 292 points, so one 2500 ms pause
        became 730 s of real sleeps against a 600 s subprocess timeout. Every knob is set here the way a shell would leave it behind: a run that asks for
        none sees none, and a run that asks for one sees that one and no other. The names (CP_*_MS, CP_*_UTC, CP_HOST_PAUSE) are read from this file, so a new
        knob of those shapes that FIXTURE_KNOBS misses fails here."""
        source = Path(__file__).read_text(encoding="utf-8")
        knobs = sorted(set(re.findall(r"\$env:(CP_(?:[A-Z0-9_]*_(?:MS|UTC)|HOST_PAUSE))\b", source)))
        self.assertIn("CP_HOST_PAUSE", knobs, "the knob scan no longer finds the host pause")
        self.assertGreaterEqual(len(knobs), 8, knobs)
        echo = "$o = [ordered]@{}\nforeach ($n in ($env:CP_KNOB_NAMES -split ',')) { $o[$n] = [string][Environment]::GetEnvironmentVariable($n) }\n$o | ConvertTo-Json -Compress\n"
        names = {"CP_KNOB_NAMES": ",".join(knobs)}
        with mock.patch.dict(os.environ, {k: f"inherited-{k}" for k in knobs}):
            self.assertEqual(self.drive("knobs-none", echo, False, names), dict.fromkeys(knobs, ""))
            for i, knob in enumerate(knobs):
                with self.subTest(asked=knob):
                    self.assertEqual(self.drive(f"knobs-{i}", echo, False, {**names, knob: "7"}), {**dict.fromkeys(knobs, ""), knob: "7"})

    def check_r14b_a1(self, got: dict) -> None:
        for mode in ("unreadable-path", "unreadable-start", "tight"):
            self.assertEqual([got[mode]["endedBy"], got[mode]["exit"]], ["stop-file", 0], got)
        for mode in ("unreadable-path", "unreadable-start"):
            with self.subTest(mode=mode):
                case = got[mode]
                self.assertEqual(case["unidentified"], 1, f"the helper dropped a process it could not identify: {case}")
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
                self.assertFalse(case["bench"], f"an unidentified same-name process escaped the overlap refusal: {case}")
                self.assertIn("appAffinityObserved=same-path-instance-unidentified", case["why"])
        tight = got["tight"]
        self.assertEqual([tight["unidentified"], tight["vwhy"], tight["bench"], tight["load"]], [0, "", True, True], f"the control was refused: {tight}")

    # CORE-PARTITION-SAME-PATH-HANDOVER-RACE-1. Merge_group run 42007264913 and #755 run 41985844336, and Bachelor receipts 695cf45e and b3937729: the
    # measured process itself was recorded unidentified, because one failed read at first sight settled it for the whole run.
    _late_read_result: dict | None = None
    # A scheduler stall over 1000 ms between the app's last two polls refuses on coverage-endpoint-gap. That rule is not under test here; identity is. (On the
    # late-read driver's counted clock no host stall is in that gap, so there it can only be the helper's own; the real-suspended row runs on the host's clocks.)
    ACCEPTED = ("", "coverage-endpoint-gap")

    def late_read(self, mode: str) -> dict:
        cls = type(self)
        if cls._late_read_result is None:
            cls._late_read_result = self.drive("late-read", LATE_READ_DRIVER, True)
        case = cls._late_read_result[mode]
        self.assertEqual([case["endedBy"], case["exit"]], ["stop-file", 0], case)
        self.assertEqual(stall_faults(LATE_READ_SCENARIOS[mode], case["stalls"], sessions_of(case)), [], f"{mode} did not perform the stall it declares: {case}")
        return case

    def test_handover_a_failed_read_at_first_sight_does_not_settle_the_process(self) -> None:
        """A failed Path read, in the shape a real process before its loader has run gives (empty) and as a throw, with its start read at first sight. It fails
        for the first three enumerations and then reads: the app is classed as the instance it is, and the run is not refused for it. A start unread at first
        sight refuses instead (r3, test_handover_a_start_unread_at_first_sight_refuses_even_when_it_reads_later)."""
        for mode in ("path-empty-late", "path-throw-late"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual(case["unidentified"], [], f"a read that later succeeded left the process on the record as unidentified: {case}")
                self.assertEqual(case["instances"], [5000], f"the process was never classed: {case}")
                self.assertEqual(case["app"], 5000, case)
                self.assertIn(case["vwhy"], self.ACCEPTED, case)

    def test_host_time_between_the_first_listing_and_the_first_sight_is_not_the_apps_age(self) -> None:
        """CI-FLAKE-CORE-PARTITION-PID-REUSE-R2-FRESH-IDENTITY-1 (jobs 164205061279 and 162583995620, windows heavy 12/23): the app double is born 1 s before
        enumeration 1, and the host took 0.95 s and 2.03 s from that enumeration's stamp to the helper's first sight, so the verdict was
        measured-app-seen-after-runner-launch. A host stall at any point between the two must change nothing, in both failures' shapes; and a start unread at
        first sight still refuses for that reason."""
        for at in HOST_STALL_POINTS:
            for ms in HOST_STALLS_MS:
                with self.subTest(at=at, ms=ms):
                    case = self.late_read(f"host-stall-{at}-{ms}")
                    self.assertEqual([case["app"], case["instances"], case["unidentified"], case["vwhy"]], [5000, [5000], [], ""], case)
        for what in ("path", "start"):
            with self.subTest(unread=what):
                case = self.late_read(f"host-stall-id-{what}-unread-pinned")
                self.assertEqual([case["app"], case["instances"], case["unidentified"], case["vwhy"]], [5000, [5000], [], ""], case)
                self.assertIs(case["firstApp"]["pinned"], True, case)
                self.assertGreaterEqual(case["firstApp"]["aliveMs"], case["pollsMs"][8], case)
        late = self.late_read("host-stall-start-late")
        self.assertEqual([late["app"], late["instances"], late["unidentified"], late["vwhy"]], [5000, [5000], [5000], "same-path-instance-unidentified"], late)

    def test_the_launch_bound_on_the_first_sight_is_exact_on_both_sides(self) -> None:
        """CI-FLAKE-CORE-PARTITION-PID-REUSE-R2-FRESH-IDENTITY-1, the sweep across the job's 2000 ms from the runner's launch to the first sight: the birth's age
        at the first listing, and the helper's own time after it (_APP is 1000 ms old there). In the bound is accepted; 1 ms past it is refused, for that reason."""
        points = [(f"birth-age-{ms}", "") for ms in BIRTH_AGES_IN_BOUND_MS] + [(f"helper-stall-{ms}", "") for ms in HELPER_STALLS_IN_BOUND_MS]
        points += [(f"birth-age-{ms}", "measured-app-seen-after-runner-launch") for ms in BIRTH_AGES_PAST_BOUND_MS]
        points += [(f"helper-stall-{ms}", "measured-app-seen-after-runner-launch") for ms in HELPER_STALLS_PAST_BOUND_MS]
        for mode, why in points:
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual([case["app"], case["instances"], case["unidentified"], case["vwhy"]], [5000, [5000], [], why], case)

    def test_the_helpers_wait_for_its_load_worker_is_still_in_the_endpoint_gap(self) -> None:
        """Adversary A1 on 815060ee: the helper joins its load worker before it stamps the app gone, so a worker that takes 1500 ms to end is 1500 ms of the
        helper's own time in the gap from the last alive poll, over the job's 1000 ms, and is refused. The counted clock counts that wait too."""
        case = self.late_read("load-join-held")
        rec = case["by"]["5000"]
        self.assertGreaterEqual(rec["goneMs"] - rec["aliveMs"], 1500, f"the join is not in the endpoint gap: {case}")
        self.assertEqual([case["app"], case["unidentified"], case["vwhy"]], [5000, [], "coverage-endpoint-gap"], case)

    def test_the_helpers_load_join_counts_the_planned_hold_and_no_host_time(self) -> None:
        """sol r1 on 913dd0fe (B1), the sweep across the job's 1000 ms endpoint bound at the helper's join of its load worker: the gap from the last alive poll
        is one 20 ms poll plus exactly the hold the scenario plans. A host stall after the join returns is in neither."""
        for mode, hold in (("load-join-979", 979), ("load-join-980", 980), ("load-join-981", 981), ("load-join-held", 1500), ("host-stall-join-900", 0),
                           ("host-stall-join-2500", 0), ("host-stall-join-at-bound", 980), ("load-join-descheduled", 980)):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                rec = case["by"]["5000"]
                why = "coverage-endpoint-gap" if 20 + hold > 1000 else ""
                self.assertEqual([rec["goneMs"] - rec["aliveMs"], case["vwhy"]], [20 + hold, why], case)
                self.assertIs(rec["loadJoined"], True, case)

    def test_a_declared_stall_the_helper_never_performed_is_reported(self) -> None:
        """sol r1 on 913dd0fe (B2): a named stall control can pass only if the stall happened. late_read asserts stall_faults for every scenario; here a declared
        stall the helper cannot reach is reported, and a performed one, short by more than a tenth, is too."""
        self.late_read("control")
        spec, case = LATE_READ_SCENARIOS["join-stall-never-reached"], type(self)._late_read_result["join-stall-never-reached"]
        self.assertEqual(stall_faults(spec, case["stalls"]), ["join: 900 ms declared, none performed"], case)
        self.assertEqual(stall_faults({"joinHoldMs": 1000, "helperStallMs": 800}, ["join-held 899", "helper 800"]), ["join-held: 1000 ms declared, 899 performed"])
        self.assertEqual(stall_faults({"hostStall": {"at": "enum", "ms": 1}}, []), ["enum: 1 ms declared, none performed"])
        # adversary A7 on 11cc1fec: the tenth is exact, never floored
        self.assertEqual(stall_faults({"hostStall": {"at": "enum", "ms": 1}}, ["enum 0"]), ["enum: 1 ms declared, 0 performed"])
        for ms in range(1, 2001):
            for got in (ms * 9 // 10 - 1, ms * 9 // 10, ms * 9 // 10 + 1):
                self.assertEqual(bool(stall_faults({"joinHoldMs": ms}, [f"join-held {got}"])), Fraction(got, ms) < Fraction(9, 10), (ms, got))

    def test_every_declared_stall_of_the_late_read_batch_was_performed(self) -> None:
        """Adversary A3 on 11cc1fec: a test that reads a scenario's raw result (a helper that fails early) skips late_read's check, so the whole batch is judged
        here. Only the two negative controls may report a stall that was not performed."""
        self.late_read("control")
        result = type(self)._late_read_result
        faults = {mode: found for mode, spec in LATE_READ_SCENARIOS.items()
                  if (found := stall_faults(spec, result[mode].get("stalls", []), sessions_of(result[mode])))}
        self.assertEqual(faults, {"join-stall-never-reached": ["join: 900 ms declared, none performed"],
                                  "join-hold-lost-to-an-early-failure": ["join-held: 980 ms declared, none performed"]})

    def test_the_late_read_join_records_a_hold_only_when_the_join_succeeded(self) -> None:
        """Adversary A1 on 11cc1fec: a worker not scheduled for Halt()'s 5000 ms never ran its hold, yet 'join-held 5000' passed as the proof. The driver's own
        prelude, sliced out of it, judges a load whose Halt() returns each answer; A8: evidence that cannot be written must not throw into the helper."""
        m = re.search(r"\$prelude = @'\n(.*?)\n'@", LATE_READ_DRIVER, re.S)
        self.assertIsNotNone(m, "the late-read driver's prelude changed shape")
        prelude, script = self.tmp / "late-read-join-prelude.ps1", self.tmp / "late-read-join.ps1"
        prelude.write_text(m.group(1), encoding="utf-8")
        script.write_text("""$env:CP_SPEC = '{"joinHoldMs":980,"procs":[]}'; $env:CP_LAUNCH_TICKS = '0'
. ([scriptblock]::Create([IO.File]::ReadAllText($env:CP_PRELUDE)))
$rec = @{ load = @{ sessions = 3 } }
$out = [ordered]@{}
foreach ($answer in 'joined', 'timedOut', 'unwritable') {
    $env:CP_POLLS = Join-Path $env:CP_DIR $(if ($answer -eq 'unwritable') { 'no-such-directory\\polls' } else { $answer })
    $load = [pscustomobject]@{ answer = $answer -ne 'timedOut'; cpHeld = 980 }; $load | Add-Member -MemberType ScriptMethod -Name Halt -Value { $this.answer }
    $threw = $false; $got = $null; try { $got = Stop-CpLoad $load } catch { $threw = $true }
    $file = "$($env:CP_POLLS)stalls"
    $out[$answer] = [ordered]@{ threw = $threw; joined = $got; recorded = @(if (Test-Path -LiteralPath $file) { [IO.File]::ReadAllLines($file) | ForEach-Object { ($_ -split ' ')[0] } }) }
    # sol r2 on 18762e90 (B1): what the counted clock is charged, for every planned hold across the 980 ms endpoint bound and the cap; a failed join is none
    $charged = @(foreach ($hold in 1, 979, 980, 981, 1500, 4000) { $global:cpSpec.joinHoldMs = $hold; $at = $global:cpMs; try { $null = Stop-CpLoad $load } catch { }; $global:cpMs - $at })
    $global:cpSpec.joinHoldMs = 980
    $out[$answer].charged = $charged
}
$out | ConvertTo-Json -Compress -Depth 4
""", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_PRELUDE": str(prelude), "CP_DIR": str(self.tmp)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-1500:] + proc.stderr[-1500:])
        holds = [1, 979, 980, 981, 1500, 4000]
        self.assertEqual(json.loads(proc.stdout.strip().splitlines()[-1]),
                         {"joined": {"threw": False, "joined": True, "recorded": ["join-held#3"], "charged": holds},
                          "timedOut": {"threw": False, "joined": False, "recorded": ["join-timed-out"], "charged": [0] * len(holds)},
                          "unwritable": {"threw": False, "joined": True, "recorded": [], "charged": holds}})

    def test_the_stall_check_takes_no_proof_from_another_join_or_an_unreadable_line(self) -> None:
        """Adversary pass 3 on 7a0af9b9. A1: a line carries no load session, so one session's hold passed for another's whose join timed out; any timed-out join
        or any short hold is a fault. A3: a blank or torn line, or evidence the driver cannot open, is a fault of that scenario and never stops the batch."""
        spec = {"joinHoldMs": 980}
        self.assertEqual(stall_faults(spec, ["join-held 980", "join-held 981"]), [])
        for performed in (["join-held 980", "join-timed-out 5000"], ["join-held 100", "join-held 980"], ["join-held 980", "join-held 100"],
                          ["join-held 980", ""], ["join-held 980", "join-held"], ["join-held 980", "join-held x"]):
            with self.subTest(performed=performed):
                self.assertEqual(len(stall_faults(spec, performed)), 1, stall_faults(spec, performed))
        line = [text.strip() for text in LATE_READ_DRIVER.splitlines() if text.strip().startswith("$stalls = @(")]
        self.assertEqual(len(line), 1, "the late-read driver changed shape around its evidence read")
        script = self.tmp / "late-read-locked.ps1"
        script.write_text("$ErrorActionPreference = 'Stop'\n$run = @{ dir = $env:CP_DIR }; $held = Join-Path $env:CP_DIR 'pollsstalls'\n"
                          "[IO.File]::WriteAllText($held, 'enum 900'); $h = [IO.File]::Open($held, 'Open', 'Read', 'None')\n" + line[0] + "\n"
                          "ConvertTo-Json -Compress -InputObject $stalls\n", encoding="utf-8")
        locked = self.tmp / "late-read-locked"
        locked.mkdir()
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_DIR": str(locked)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-1500:] + proc.stderr[-1500:])
        said = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(len(stall_faults({"hostStall": {"at": "enum", "ms": 900}}, said)), 2, said)  # the unreadable line, and the stall with no proof

    def test_the_stall_check_faults_a_label_it_does_not_declare_an_unbounded_number_and_a_lost_join(self) -> None:
        """sol r2 on 18762e90 (B1, B3): a misspelled timeout was an unknown kind the check ignored, 4301 digits raised out of int() and stopped the batch,
        and a second session whose line was lost passed on the first's."""
        spec = {"joinHoldMs": 980}
        for performed, sessions in ((["join-held 980", "j0in-timed-out 5000"], None), (["join-held 980", "enum 900"], None), (["join-held " + "9" * 4301], None),
                                    (["join-held \u0669\u0668\u0660"], None), (["join-held 980", None], None), (["join-held 980"], 2),
                                    (["join-held 980", "join-held 980"], 1)):
            with self.subTest(performed=repr(performed)[:80], sessions=sessions):
                self.assertTrue(stall_faults(spec, performed, sessions=sessions), "accepted as proof")
        self.assertEqual(stall_faults(spec, ["join-held#1 980", "join-held#2 981"], sessions=2), [])

    def test_a_proof_names_its_own_injection_and_no_witness_trouble_raises(self) -> None:
        """adversary pass on 64c54bcd. A2: two lines of one join passed for two sessions. A4: an unreadable witness raised out of the scan. A5: a declared
        clock step or poll sleep had no witness. A7: a delay of '1.5' ms was run by PowerShell and raised here."""
        for performed in (["join-held 980", "join-held 980"], ["join-held#1 980", "join-held#1 980"], ["join-held#2 980", "join-held#2 980"],
                          ["join-held#1 980", "join-held#3 980"]):
            with self.subTest(performed=performed):
                self.assertTrue(stall_faults({"joinHoldMs": 980}, performed, sessions=2), "one join's proof covered another's")
        for key, kind in (("stepMs", "step"), ("sleepMs", "sleep")):
            with self.subTest(injection=key):
                self.assertEqual(stall_faults({key: 400}, [f"{kind} 400"]), [])
                self.assertTrue(stall_faults({key: 400}, []))
                self.assertTrue(stall_faults({key: 400}, [f"{kind} 0"]))
        for knobs in ({"CP_SETUP_DELAY_MS": "1.5"}, {"CP_HOST_PAUSE": "enum"}, {"CP_ENUM_DELAY_MS": "9" * 4301}):
            with self.subTest(knobs=repr(knobs)[:60]):
                self.assertIn("unreadable declaration", " ".join(injection_faults(knobs, [])))
        for case, content in (("bytes", b"\xff"), ("directory", None)):
            mark = self.tmp / "witness" / case / "injected.CP_WALL_STALL_MS"
            mark.parent.mkdir(parents=True)
            mark.mkdir() if content is None else mark.write_bytes(content)
        self.assertEqual(len(wall_stall_faults(self.tmp / "witness", ["bytes", "directory"], 600)), 4)  # per case: unreadable, and unproven
        m = re.search(r"\$prelude = @'\n(.*?)\n'@", B1_DRIVER, re.S)
        prelude, script = self.tmp / "witness-prelude.ps1", self.tmp / "witness-write.ps1"
        prelude.write_text(m.group(1), encoding="utf-8")
        script.write_text("$ErrorActionPreference = 'Stop'\n. ([scriptblock]::Create([IO.File]::ReadAllText($env:CP_PRELUDE)))\n"
                          "$env:MLV_CP_OUT = Join-Path $env:CP_DIR 'no-such-directory\\helper.json'\n"
                          "try { Add-CpDone 'CP_SETUP_DELAY_MS' 1; 'wrote' } catch { 'threw' }\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_PRELUDE": str(prelude), "CP_DIR": str(self.tmp)})
        self.assertEqual([proc.returncode, proc.stdout.strip()], [0, "wrote"], proc.stderr[-1500:])
        # adversary pass on bc6ab562. A1: a string duration raised. A3: one aggregate time passed for a hold and a lag. A4: a record with no whole number of
        # sessions skipped the session check. A5: a directory that cannot be listed ended the driver.
        for key in ("stepMs", "sleepMs", "joinHoldMs"):
            with self.subTest(declared=key):
                self.assertIn("unreadable declaration", " ".join(stall_faults({key: "500"}, ["step 500", "sleep 500", "join-held#1 500"], sessions=1)))
        both = {"joinHoldMs": 980, "joinLagMs": 10000}
        self.assertTrue(stall_faults(both, ["join-held#1 10000"], sessions=1))
        self.assertTrue(stall_faults(both, ["join-held#1 0", "join-lag#1 10000"], sessions=1))
        self.assertEqual(stall_faults(both, ["join-held#1 980", "join-lag#1 10000"], sessions=1), [])
        for case in ({}, {"sessions": "1"}, {"sessions": True}, {"sessions": -1}, {"sessions": 10**18}):
            with self.subTest(case=repr(case)):
                self.assertTrue(stall_faults({"joinHoldMs": 980}, ["join-held#2 980"], sessions_of(case)))
        line = [text.strip() for text in B1_DRIVER.splitlines() if text.strip().startswith("$injected = @(")]
        self.assertEqual(len(line), 1, "the B1 driver changed shape around its witness scan")
        script.write_text("$ErrorActionPreference = 'Stop'\n$dir = Join-Path $env:CP_DIR 'no-such-directory'\n" + line[0] + "\nConvertTo-Json -Compress -InputObject $injected\n",
                          encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_DIR": str(self.tmp)})
        self.assertEqual([proc.returncode, proc.stdout.strip()], [0, '["the witnesses could not be listed"]'], proc.stderr[-1500:])

    def test_the_stall_check_agrees_with_an_exact_reading_of_generated_evidence(self) -> None:
        """The differential row for the evidence parser: a line is proof only as '<declared kind> <1 to 9 ASCII digits>'; anything else, a timed-out join, a
        line short of nine tenths or a wrong number of lines is a fault, and no line ever raises."""
        rng = random.Random(1262)
        kinds = ("join-held", "join-held", "join-held#1", "join-held#2", "join-held#0", "join-held#x", "join-held#", "join-timed-out", "j0in-timed-out",
                 "enum", "enum#1", "join-held\u00ad", "", "join")
        numbers = ("0", "881", "882", "883", "980", "5000", "999999999", "1000000000", "9" * 4301, "", "-1", "+980", "9_80", "980 ", "\u0669\u0668\u0660", "1.5")
        for _ in range(3000):
            performed = [f"{rng.choice(kinds)}{rng.choice((' ', ' ', ' ', '', '  '))}{rng.choice(numbers)}" for _ in range(rng.randint(0, 3))]
            sessions = rng.choice((None, 1, 2))
            proof, ids, readable = [], [], True
            for line in performed:
                label, space, number = line.partition(" ")
                kind, mark, session = label.partition("#")
                digits = all(1 <= len(one) <= 9 and set(one) <= set("0123456789") for one in ([number, session] if mark else [number]))
                if space and kind in ("join-held", "join-timed-out") and digits:
                    proof.append((kind, int(number)))
                    ids += [int(session or 0)] if kind == "join-held" else []
                else:
                    readable = False
            held = [ms for kind, ms in proof if kind == "join-held"]
            clean = (readable and len(held) == len(proof) and bool(held) and all(Fraction(ms, 980) >= Fraction(9, 10) for ms in held)
                     and (sessions is None or sorted(ids) == list(range(1, sessions + 1))))
            self.assertEqual(not stall_faults({"joinHoldMs": 980}, performed, sessions=sessions), clean, (repr(performed)[:200], sessions))

    def test_a_b1_injection_that_was_not_performed_turns_its_row_red(self) -> None:
        """sol r2 on 18762e90 (B2): with the pause's sleep gone, the declaration was still accepted and the outcome assertions still passed, so every
        host-pause and delay row could pass having injected nothing. Every injection sleep of the driver is removed here and every knob declared."""
        mutant = B1_DRIVER
        for sleep, without in (("[Threading.Thread]::Sleep([int]$v)", "$null = [int]$v"),
                               ("Start-Sleep -Milliseconds ([int]$env:CP_SETUP_DELAY_MS)", "$null = 0"),
                               ("Start-Sleep -Milliseconds ([int]$env:CP_ENUM_DELAY_MS)", "$null = 0"),
                               ("Start-Sleep -Milliseconds ([int]$env:CP_TEARDOWN_DELAY_MS)", "$null = 0"),
                               ("System.Threading.Thread.Sleep(5); }", "}"),
                               ("System.Threading.Thread.Sleep($([int]$env:CP_LOAD_JOIN_HOLD_MS));", ";")):
            self.assertEqual(mutant.count(sleep), 1, f"B1_DRIVER changed shape near {sleep!r}")
            mutant = mutant.replace(sleep, without)
        knobs = {"CP_HOST_PAUSE": "enum=2500,birth=2500,alive-read=2500,gone-read=2500", "CP_SETUP_DELAY_MS": "3000", "CP_ENUM_DELAY_MS": "2000",
                 "CP_TEARDOWN_DELAY_MS": "3000", "CP_LOAD_STARVE_MS": "6000", "CP_LOAD_JOIN_HOLD_MS": "6000"}
        with self.assertRaises(AssertionError) as red:
            self.check_b1(self.drive("b1-unperformed", mutant, True, knobs))
        for name in ("pause-enum", "pause-birth", "pause-alive-read", "pause-gone-read", "CP_SETUP_DELAY_MS", "CP_ENUM_DELAY_MS", "CP_TEARDOWN_DELAY_MS",
                     "CP_LOAD_STARVE_MS", "CP_LOAD_JOIN_HOLD_MS"):
            with self.subTest(injection=name):
                self.assertIn(name, str(red.exception))

    def test_the_late_read_sleep_and_helper_witnesses_are_not_the_number_asked_for(self) -> None:
        """sol r3 on cbdeaa6c (B1): with the poll's real sleep removed, the witness still said 'sleep 250'; the helper stall's witness was the declared number
        too. The driver's own prelude leaves a proof of both as it is, and of neither with the sleep and the counted stall removed. Long sleeps only (adversary
        A2 on 3bcefd6f): a short one is within a timer tick or a short deschedule of the reading, either way."""
        m = re.search(r"\$prelude = @'\n(.*?)\n'@", LATE_READ_DRIVER, re.S)
        self.assertIsNotNone(m, "the late-read driver's prelude changed shape")
        mutant = m.group(1)
        for text, without in (("[Threading.Thread]::Sleep($z)", "$null = $z"), ("$global:cpMs += [int]$global:cpSpec.helperStallMs", "$null = 0")):
            self.assertEqual(mutant.count(text), 1, f"the late-read prelude changed shape near {text!r}")
            mutant = mutant.replace(text, without)
        (self.tmp / "witness-real.ps1").write_text(m.group(1), encoding="utf-8")
        (self.tmp / "witness-removed.ps1").write_text(mutant, encoding="utf-8")
        script, sleeps = self.tmp / "witness-sleeps.ps1", (250, 1000)
        script.write_text("""$ErrorActionPreference = 'Stop'; $env:CP_LAUNCH_TICKS = '0'
$out = [ordered]@{}
foreach ($kind in 'real', 'removed') { foreach ($ms in ($env:CP_SLEEPS -split ',')) {
    $env:CP_SPEC = "{`"sleepMs`":$ms,`"helperStallMs`":300,`"procs`":[]}"; $env:CP_POLLS = Join-Path $env:CP_DIR "w-$kind-$ms-"
    . ([scriptblock]::Create([IO.File]::ReadAllText((Join-Path $env:CP_DIR "witness-$kind.ps1"))))
    $global:cpSlept = $false; $cw = New-CpWatch; $null = Get-Process; Start-Sleep -Milliseconds 0
    $out["$kind-$ms"] = @([IO.File]::ReadAllLines("$($env:CP_POLLS)stalls"))
} }
$out | ConvertTo-Json -Compress
""", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_DIR": str(self.tmp), "CP_SLEEPS": ",".join(map(str, sleeps))})
        self.assertEqual(proc.returncode, 0, proc.stdout[-1500:] + proc.stderr[-1500:])
        said = json.loads(proc.stdout.strip().splitlines()[-1])
        for ms in sleeps:
            with self.subTest(sleepMs=ms):
                spec = {"sleepMs": ms, "helperStallMs": 300}
                self.assertEqual(stall_faults(spec, said[f"real-{ms}"]), [], said[f"real-{ms}"])
                self.assertEqual(len(stall_faults(spec, said[f"removed-{ms}"])), 2, f"a removed injection left a proof: {said[f'removed-{ms}']}")

    def test_b1_a_mode_folder_that_cannot_be_read_is_one_fault_and_the_other_mode_is_collected(self) -> None:
        """sol r3 on cbdeaa6c (B5): the witness scan caught the missing folder, and the read of the stop file after it threw before the other mode ran. The
        whole driver, with the delayed mode's folder pointed away once its helper has ended."""
        ended = "    if (-not $h.WaitForExit(90000)) { $h.Kill(); throw \"the $mode helper did not end\" }\n"
        self.assertEqual(B1_DRIVER.count(ended), 1, "the B1 driver changed shape around its helper wait")
        work, script = self.tmp / "b1-gone", self.tmp / "b1-gone.ps1"
        work.mkdir()
        script.write_text(LIFT + B1_DRIVER.replace(ended, ended + "    if ($mode -eq 'delayed') { $dir = \"$dir.gone\" }\n"), encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": str(work)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(len(injection_faults({}, got["delayed"]["injected"])), 1, got)
        self.assertEqual([injection_faults({}, got["tight"]["injected"]), got["tight"]["endedBy"], got["tight"]["bench"], got["tight"]["load"]],
                         [[], "stop-file", True, True], got)

    def test_the_late_read_driver_refuses_a_stall_it_would_not_perform(self) -> None:
        """sol r1 on 913dd0fe (B2): a declared stall with no duration slept 0 ms and passed as the ordinary outcome, and 2147483648 failed only at its cast. The
        driver's own check, sliced out of it, judges generated declarations against the exact rule: a JSON integer from 1 to the field's cap."""
        start, end = "# a stall this driver would skip", "for ($b = 0; $b -lt $names.Count; $b += 4) {"
        self.assertEqual((LATE_READ_DRIVER.count(start), LATE_READ_DRIVER.count(end)), (1, 1), "the late-read driver changed shape around its stall check")
        block = LATE_READ_DRIVER.split(start)[1].split(end)[0]
        judge = ("foreach ($row in ([IO.File]::ReadAllText($env:CP_ROWS) | ConvertFrom-Json)) {\n    $scenarios = $row; $names = @($row.PSObject.Properties.Name)\n"
                 "    try {\n#" + block + "\n        'accepted'\n    } catch { 'refused' }\n}\n")
        caps = {"hostStall": 10000, "helperStallMs": 10000, "joinHoldMs": 4000, "joinLagMs": 10000, "stepMs": 10000, "sleepMs": 1000, "stopAt": 100,
                "stepFrom": 100, "threads": 8, "catThrow": 1}  # adversary A1, A2, A6 on bc6ab562: each top-level number the driver caps
        rng, rows, want = random.Random(913), [], []
        for field, cap in caps.items():
            values = [-(2**63) - 1, -(2**31) - 1, -1, 0, 1, 2, cap - 1, cap, cap + 1, 2**31 - 1, 2**31, 2**32, 2**63 - 1, 2**63, 10**30, 0.5, 1.0, 1.5, 900.0,
                      "900", "", True, False, None, [], [900], [1, 2], {}]
            values += [rng.randint(-cap, 2 * cap) for _ in range(40)] + [rng.randint(-(2**70), 2**70) for _ in range(10)]
            for v in values:
                declared = {"at": rng.choice(("enum", "path", "start", "join")), "ms": v} if field == "hostStall" else v
                rows.append({"row": {"procs": [], field: declared}})
                want.append("accepted" if type(v) is int and 1 <= v <= cap else "refused")
        bad_shapes = [{"hostStall": {"at": at}} for at in ("enum", "path", "start", "join")]
        bad_shapes += [{"hostStall": h} for h in (None, {}, [], 0, False, {"ms": 900}, {"at": "START", "ms": 900}, {"at": "poll", "ms": 900})]
        bad_shapes += [{"hostStal": {"at": "enum", "ms": 900}}, {"helperStall": 900}, {"joinHold": 900}]
        # adversary A2 and A4 on 11cc1fec: a culture comparison ignores a soft hyphen or a zero-width character, so every key and point is tried with one inside
        # it; a one-element list projects its member's properties and passed as the object
        for ignorable in ("\u00ad", "\u200b", "\u200d", "\ufeff"):
            for key in caps:
                at = rng.randint(1, len(key) - 1)
                value = {"at": "path", "ms": 900} if key == "hostStall" else 900
                bad_shapes.append({key[:at] + ignorable + key[at:]: value})
            for point in ("enum", "path", "start", "join"):
                at = rng.randint(1, len(point) - 1)
                bad_shapes.append({"hostStall": {"at": point[:at] + ignorable + point[at:], "ms": 900}})
        bad_shapes += [{"hostStall": [{"at": "path", "ms": 900}]}, {"hostStall": {"at": ["path"], "ms": 900}}]
        # adversary pass 3 A2: PowerShell reads .at and .ms whatever their case, so the object's own two names are checked too
        bad_shapes += [{"hostStall": h} for h in ({"AT": "path", "MS": 900}, {"At": "path", "ms": 900}, {"at": "path", "Ms": 900},
                                                  {"at": "path", "ms": 900, "extra": True}, {"at": "path", "ms": 900, "m\u00ads": 900})]
        rows += [{"row": {"procs": [], **shape}} for shape in bad_shapes]
        want += ["refused"] * len(bad_shapes)
        # adversary A1 on 64c54bcd: real stalls across the 60000 ms that fit the helper's 120 s kill, by the number of doubles that can each join
        for procs in (0, 1, 4, 5, 8, 10):
            for hold, lag, host in ((4000, 10000, 0), (1000, 5000, 0), (2000, 5500, 0), (980, 5001, 10000), (1, 5999, 0), (1, 6000, 0)):
                spec = {"procs": [_APP] * procs, "joinHoldMs": hold, "joinLagMs": lag, **({"hostStall": {"at": "join", "ms": host}} if host else {})}
                rows.append({"row": spec})
                want.append("accepted" if (hold + lag) * max(1, procs) + host + 20 * 8 <= 60000 else "refused")  # 8 polls of 20 ms by default
        for sleep, stop in ((1000, 60), (1000, 61), (600, 100), (601, 100), (250, 12)):
            rows.append({"row": {"procs": [], "sleepMs": sleep, "stopAt": stop}})
            want.append("accepted" if sleep * stop <= 60000 else "refused")
        # sol r3 on cbdeaa6c (B3): a poll sleeps at least 20 ms whatever sleepMs says. The sum at 60000 and 60001 across that floor, and sol's literal row
        for sleep in (None, 1, 19, 20, 21, 250):
            for stop in (1, 8, 99, 100):
                for total in (60000, 60001):
                    rest = total - max(20, sleep or 0) * stop
                    join = min(14000, (rest - 1) // 4)
                    hold = min(4000, join - 1)
                    rows.append({"row": {"procs": [_APP] * 4, "joinHoldMs": hold, "joinLagMs": join - hold, "hostStall": {"at": "join", "ms": rest - 4 * join},
                                         "stopAt": stop, **({"sleepMs": sleep} if sleep else {})}})
                    want.append("accepted" if total == 60000 else "refused")
        rows.append({"row": {"procs": [_APP] * 4, "joinHoldMs": 4000, "joinLagMs": 10000, "hostStall": {"at": "join", "ms": 3900}, "sleepMs": 1, "stopAt": 100}})
        want.append("refused")
        # adversary A1 on 3bcefd6f: a recycled double has two start keys, so it can own and join two load sessions. Three of them at 60000 and 60001 ms
        for host, verdict in ((5840, "accepted"), (5841, "refused")):
            rows.append({"row": {"procs": [{**_APP, "recycleAt": 2}] * 3, "joinHoldMs": 4000, "joinLagMs": 5000, "hostStall": {"at": "join", "ms": host}}})
            want.append(verdict)
        # sol r3 on cbdeaa6c (B4): a double's id, from, to, goneAt and startSec are each absent or a whole number from -100000 to 100000
        for name in ("id", "from", "to", "goneAt", "startSec"):
            for v in (-(2**70), -100001, -100000, -5, 0, 100000, 100001, 2147483648, 2**70, 1.5, "5", "", True, [], [1], {}):
                rows.append({"row": {"procs": [_APP, {name: v}]}})
                want.append("accepted" if type(v) is int and -100000 <= v <= 100000 else "refused")
        rows += [{name: spec} for name, spec in LATE_READ_SCENARIOS.items()]  # the control: every scenario the driver runs
        want += ["accepted"] * len(LATE_READ_SCENARIOS)
        script, listed = self.tmp / "late-read-stalls.ps1", self.tmp / "late-read-stalls.json"
        script.write_text(judge, encoding="utf-8")
        listed.write_text(json.dumps(rows), encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_ROWS": str(listed)})
        said = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
        self.assertEqual((proc.returncode, len(said)), (0, len(rows)), f"the check did not judge every row: {proc.stdout[-1500:]}{proc.stderr[-1500:]}")
        wrong = [(row, got) for row, got, expected in zip(rows, said, want) if got != expected]
        self.assertEqual(wrong, [], f"{len(wrong)} of {len(rows)} declarations judged wrongly: {wrong[:12]}")

    def test_the_late_read_driver_refuses_an_uncounted_clock_or_wait_in_the_helper(self) -> None:
        """sol r1 on 913dd0fe (B3): the late-read driver's own guard took a stopwatch made with ::new() and .Start(), and a Thread sleep. The guard, sliced out of
        the driver, judges the unchanged helper (accepted) and each mutant (refused by the helper pin)."""
        end = "# joinHoldMs: the load worker ends"
        self.assertEqual((_LATE_READ_DRIVER_BODY.count(HELPER_SOURCE), _LATE_READ_DRIVER_BODY.count(end)), (1, 1), "the late-read driver changed shape around its guard")
        guard = _LATE_READ_DRIVER_BODY.split(HELPER_SOURCE)[1].split(end)[0]
        judge = r"""
$base = $hb; $baseFns = $fn.Clone()
foreach ($m in ([IO.File]::ReadAllText($env:CP_MUTANTS) | ConvertFrom-Json)) {
    $hb = $base; $fn = $baseFns.Clone()
    if ($m.at) {
        if ([regex]::Matches($hb, [regex]::Escape($m.at)).Count -ne 1) { throw "the wait-mutant anchor changed: $($m.at)" }
        $hb = $hb.Replace($m.at, $m.becomes)
    }
    try {
""" + guard + r"""
        'accepted'
    } catch { ([string]$_.Exception.Message -split "`n")[0] }
}
"""
        gone, poll = "$q.r.goneUtcTicks = & $clk", "Start-Sleep -m 200"
        mutants = [(gone, added + gone) for added in ("$x = [Diagnostics.Stopwatch]::new(); $x.Start(); $null = $x.ElapsedMilliseconds; ",
                                                      "[Threading.Thread]::Sleep(1500); ", "$null = [DateTimeOffset]::Now.Ticks; ", "Start-Sleep -m 1200; ")]
        mutants.append((poll, "Start-Sleep -m 1200"))
        rows = [{"at": "", "becomes": ""}] + [{"at": at, "becomes": becomes} for at, becomes in mutants]
        script, listed = self.tmp / "late-read-guard.ps1", self.tmp / "late-read-guard.json"
        script.write_text(LIFT + HELPER_SOURCE + judge, encoding="utf-8")
        listed.write_text(json.dumps(rows), encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": str(self.tmp), "CP_MUTANTS": str(listed)})
        said = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
        self.assertEqual((proc.returncode, len(said)), (0, len(rows)), f"the guard did not judge every row: {proc.stdout[-1500:]}{proc.stderr[-1500:]}")
        self.assertEqual(said[0], "accepted", "the unchanged helper text was refused")
        for row, verdict in zip(rows[1:], said[1:]):
            with self.subTest(becomes=row["becomes"]):
                self.assertTrue(verdict.startswith("the helper body is not the pinned one"), f"an uncounted clock or wait was not refused by the pin: {verdict}")

    def test_the_b1_fixture_refuses_a_host_pause_it_would_not_perform(self) -> None:
        """The same class in B1_DRIVER's CP_HOST_PAUSE knob: a point it does not have, or a pause with no duration, was no pause at all."""
        m = re.search(r"\$prelude = @'\n(.*?)\n'@", B1_DRIVER, re.S)
        self.assertIsNotNone(m, "the B1 driver's prelude changed shape")
        good = ["", "alive-read=7000", "enum=2500,birth=2500,gone-read=2500", "birth=2500,alive-read=2500"]
        bad = ["enum", "enum=", "enum=0", "enum=-1", "enum=1.5", "enm=2500", "join=2500", "enum=2147483648", "enum=2500;birth=2500", "enum=2500,birth"]
        # adversary A5 and A6 on 11cc1fec: a point named twice pauses once, and pauses adding to more than 30000 ms do not fit the driver's 90 s kill
        bad += ["enum=1,enum=2500", "enum=99999", "enum=50000,birth=50000", "enum=15000,birth=15001"]
        good += ["enum=30000", "enum=15000,birth=15000"]
        bad += [",", "enum=1,", ",enum=1"]  # adversary pass 3 A5: an empty entry was dropped before the check, so ',' was a run with no pause
        rng, points = random.Random(1105), ("enum", "birth", "alive-read", "gone-read")
        for _ in range(60):
            pairs = [(rng.choice(points), rng.choice((1, 2500, 15000, 15001, 30000, 30001, rng.randint(1, 40000)))) for _ in range(rng.randint(1, 4))]
            row = ",".join(f"{point}={ms}" for point, ms in pairs)
            performed = len({point for point, _ in pairs}) == len(pairs) and sum(ms for _, ms in pairs) <= 30000
            (good if performed else bad).append(row)
        good, bad = list(dict.fromkeys(good)), list(dict.fromkeys(bad))
        prelude, listed, script = (self.tmp / f"b1-pause{ext}" for ext in ("-prelude.ps1", ".json", ".ps1"))
        prelude.write_text(m.group(1), encoding="utf-8")
        listed.write_text(json.dumps(good + bad), encoding="utf-8")
        script.write_text("$prelude = [IO.File]::ReadAllText($env:CP_PRELUDE)\nforeach ($row in ([IO.File]::ReadAllText($env:CP_ROWS) | ConvertFrom-Json)) {\n"
                          "    $env:CP_HOST_PAUSE = [string]$row\n    try { & ([scriptblock]::Create($prelude)); 'accepted' } catch { 'refused' }\n}\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_PRELUDE": str(prelude), "CP_ROWS": str(listed)})
        said = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
        self.assertEqual((proc.returncode, len(said)), (0, len(good + bad)), f"{proc.stdout[-1500:]}{proc.stderr[-1500:]}")
        self.assertEqual(dict(zip(good + bad, said)), {**dict.fromkeys(good, "accepted"), **dict.fromkeys(bad, "refused")})

    def test_handover_a_late_classed_process_keeps_its_real_first_sight(self) -> None:
        """The job orders start, first sight and exit from these. The first sight is the enumeration that first listed the process, which is before the
        one that could read it, and its last-alive stamp comes from the poll that classed it or a later one. Control: a process read at once."""
        for mode in ("path-empty-late", "path-throw-late"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                rec, polls = case["by"]["5000"], case["polls"]
                self.assertGreaterEqual(rec["first"], polls[0], case)
                self.assertLess(rec["first"], polls[1], f"the first sight was moved to a later poll: {case}")
                self.assertGreaterEqual(rec["last"], polls[3], f"the alive stamp is older than the poll that classed the process: {case}")
                self.assertLessEqual(rec["start"], rec["first"], case)
                self.assertLessEqual(rec["firstMs"], rec["aliveMs"], case)
                self.assertLessEqual(rec["aliveMs"], rec["goneMs"], case)
        control = self.late_read("control")
        self.assertEqual([control["app"], control["unidentified"], control["instances"]], [5000, [], [5000]], control)
        self.assertIn(control["vwhy"], self.ACCEPTED, control)
        self.assertLess(control["by"]["5000"]["first"], control["polls"][1], control)

    def test_handover_a_process_never_identified_is_still_refused_whenever_it_ends(self) -> None:
        """The fail-closed rule, for the case the retry creates: unreadable for its whole life, it stays on the record as unidentified and refuses the
        verdict, whether it exits between two polls or is still there when the helper stops."""
        for mode in ("lifelong-path-exits", "lifelong-start-exits", "lifelong-both-exits", "lifelong-path-to-stop", "lifelong-start-to-stop"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual(case["unidentified"], [200], f"the helper dropped a process it never identified: {case}")
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
                self.assertFalse(case["bench"], f"an unidentified same-name process escaped the refusal: {case}")
                self.assertIn("appAffinityObserved=same-path-instance-unidentified", case["why"])
                self.assertEqual(case["app"], 5000, case)

    def test_handover_a_pre_launch_process_read_late_lands_in_others_by_its_real_start(self) -> None:
        """The launch-instant rule: classed late, a process that started before the launch is still in others, is never an instance and starts no load
        session, and being alive beside the app refuses the overlap. With its start unread at first sight it refuses unidentified instead (r3)."""
        for mode in ("prelaunch-late",):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual(case["unidentified"], [], case)
                self.assertEqual(case["instances"], [5000], f"a pre-launch process read late was classed as an instance: {case}")
                self.assertEqual(case["others"], [200], case)
                self.assertLess(case["by"]["200"]["start"], case["launch"], case)
                self.assertEqual(case["vwhy"], "same-path-instance-overlap", case)
        self.assertEqual(self.late_read("prelaunch-late")["sessions"], 1, "a pre-launch process read late started a load session")
        self.assertEqual(self.late_read("prelaunch-late")["by"]["200"]["loadSec"], 0.0)

    def test_handover_a_late_read_does_not_move_the_load_session(self) -> None:
        """The instance that owns the load keeps it when another is classed late; a late-classed app that does own it is charged only from its classing."""
        kept = self.late_read("owner-keeps-its-load")
        self.assertEqual(kept["instances"], [5000, 300], f"the late process was not classed beside the owner: {kept}")
        self.assertEqual(kept["sessions"], 1, f"a late read started a second load session: {kept}")
        self.assertEqual(kept["by"]["300"]["loadSec"], 0.0, f"a late read moved the load onto another process: {kept}")
        self.assertIsNone(kept["by"]["300"]["loadJoined"], kept)
        self.assertTrue(kept["by"]["5000"]["loadJoined"], kept)
        self.assertEqual(kept["vwhy"], "same-path-instance-overlap", kept)
        late = self.late_read("late-app-owns-from-its-classing")
        self.assertEqual([late["app"], late["sessions"], late["unidentified"]], [5000, 1, []], late)
        span = late["by"]["5000"]["aliveMs"] - late["by"]["5000"]["firstMs"]
        self.assertLessEqual(late["loadSec"] * 1000, span, f"load seconds were charged from before the process was classed: {late}")
        self.assertTrue(late["by"]["5000"]["loadJoined"], late)

    def test_handover_a_tracked_process_whose_reads_fail_is_still_the_tracked_process(self) -> None:
        """Both reads failing on a tracked pid cannot be told from a successor that took the pid, whichever way the pass's liveness query went, so nothing settles it there
        (adversary A1 on 6b63c057, A2 on c49e90b6). Since r4 (hub ruling 1 of HUB-TICK 20261106T0752Z, adversary pass 6 A1 on 0a40778b) the tracked process's own key
        reading again recovers nothing either: a successor can get that exact key, so the pid refuses, as on the base, even when the reads fail only once. A successor
        unread both ways in a pass that saw the old process alive is the input that rules out a guard."""
        for mode in ("reads-fail-once-while-tracked", "reads-and-liveness-fail-once-while-tracked"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual(case["unidentified"], [5000], f"a read of a seen key resolved a pid whose reads had failed: {case}")
                self.assertEqual([case["app"], case["instances"]], [5000, [5000]], case)
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
        for mode in ("reads-fail-while-tracked", "reads-fail-as-seen-gone"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual([case["app"], case["instances"], case["unidentified"], case["vwhy"]], [5000, [5000], [5000], "same-path-instance-unidentified"], case)
        successor = self.late_read("recycled-over-alive-both-unread")
        self.assertEqual([successor["unidentified"], successor["vwhy"]], [[300], "same-path-instance-unidentified"], f"a successor unread both ways left no record: {successor}")

    def test_exited_pinned_app_still_listed_is_the_same_instance_not_a_competitor(self) -> None:
        """CORE-PARTITION-EXITED-PINNED-APP-LISTING-1, Bachelor leg 48d488e0 (others = [{unidentified, pid 103580}], the measured pid itself; FAIL
        appAffinityObserved). The helper holds the app's handle, so its pid cannot be reused (ruled), and a listing on that pid after the held handle reported
        the exit is the app being torn down. RED on 37aa1916: recorded unidentified. With no handle held the pid can be reused, so each -unpinned twin still
        refuses (fail-closed)."""
        for what in ("path-unread", "both-unread", "readable"):
            with self.subTest(what=what):
                case = self.late_read(f"exited-still-listed-{what}")
                self.assertEqual(case["unidentified"], [], f"the exited app's own listing was recorded as a competitor: {case}")
                self.assertEqual([case["app"], case["instances"]], [5000, [5000]], case)
                self.assertIn(case["vwhy"], self.ACCEPTED, case)
                self.assertNotIn("same-path-instance-unidentified", case["why"], case)
                unpinned = self.late_read(f"exited-still-listed-{what}-unpinned")
                self.assertEqual([unpinned["unidentified"], unpinned["vwhy"]], [[5000], "same-path-instance-unidentified"], f"an unpinned pid was trusted: {unpinned}")

    def test_no_fake_reuses_a_pid_whose_exit_a_held_handle_reported(self) -> None:
        """CORE-PARTITION-EXITED-PINNED-APP-LISTING-1 ruling: while the helper holds a process's handle its pid is not reused. A double the helper tracks at
        first sight with its handle held (no handleFail, both reads good on its first listing) and whose held handle reports its exit (goneAt) keeps that
        handle to the helper's end, so no later double may take its pid; a scenario that needs a successor on the pid models the predecessor unpinned."""
        def fails_at(p: dict, read: str, n: int) -> bool:
            up, frm, at = p.get(f"{read}Fail"), p.get(f"{read}FailFrom"), p.get(f"{read}FailAt")
            return up == -1 or (up is not None and n <= up) or (frm is not None and n >= frm) or at == n
        bad = []
        for name, spec in LATE_READ_SCENARIOS.items():
            procs = spec["procs"]
            for i, p in enumerate(procs):
                tracked_pinned = not p.get("handleFail") and p["from"] <= p.get("to", 0) and not fails_at(p, "path", p["from"]) and not fails_at(p, "start", p["from"])
                if tracked_pinned and p.get("goneAt", 999) < 999 and p.get("exitedNullAt") is None and any(q["id"] == p["id"] for q in procs[i + 1:]):
                    bad.append(name)
        self.assertEqual(bad, [], "these fakes model pid reuse while the helper holds the handle")

    def test_handover_a_successor_reading_a_gone_tracked_key_never_resolves_its_unread_first_sight(self) -> None:
        """Adversary pass 6 A1 on 0a40778b, closed by hub ruling 1 of HUB-TICK 20261106T0752Z. P0 on pid 300 is tracked and gone, and a successor on that pid gets P0's
        exact start. Unread at first sight, it went pending; its next read gave P0's seen key, which cleared the entry, so it left no record. A seen key now refuses the
        pending entry on its pid: a start unread at first sight is never resolved by a later read on that pid."""
        for mode in ("successor-on-gone-key-both-unread", "successor-on-gone-key-start-unread"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual(case["unidentified"], [300], f"a successor unread at first sight was cleared by a gone process's seen key: {case}")
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
                self.assertFalse(case["bench"], case)

    def test_handover_a_successor_first_read_on_a_gone_tracked_key_with_its_path_unread_is_recorded(self) -> None:
        """r5 (sol r4 blocker, adversary pass 7 A1 on 00e5f732, hub ruling 1 of HUB-TICK 20261106T1439Z). P0 on pid 300 is tracked and gone; a successor's first read
        gives P0's exact start and no Path, with nothing pending on the pid. It was skipped at the seen key and never recorded, so the run passed. It is now recorded
        unidentified, once however many polls list it. Control: the tracked process itself, still live, with its Path unread once, is not newly unidentified."""
        for mode in ("successor-on-gone-key-path-unread", "successor-on-gone-key-path-unread-once", "successor-on-gone-key-path-throws",
                     "successor-on-gone-key-path-unread-unopenable"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual(case["unidentified"], [300], f"a successor unread on a gone tracked key was dropped, or recorded more than once: {case}")
                self.assertEqual([case["app"], case["instances"]], [5000, [5000, 300]], f"the tracked P0 or the app left the instances: {case}")
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
                self.assertFalse(case["bench"], case)
        live =self.late_read("path-unread-once-while-tracked")
        self.assertEqual([live["app"], live["instances"], live["unidentified"]], [5000, [5000], []], f"a live tracked process with an unread Path became unidentified: {live}")
        self.assertIn(live["vwhy"], self.ACCEPTED, live)

    def test_handover_a_process_identified_at_another_path_is_dropped_once_readable(self) -> None:
        """Identified is identified: readable at another path, it is no competing instance, so it is off the record and refuses nothing."""
        case = self.late_read("other-path-once-readable")
        self.assertEqual([case["unidentified"], case["others"], case["instances"]], [[], [], [5000]], case)
        self.assertIn(case["vwhy"], self.ACCEPTED, case)

    def test_handover_a_recycled_pid_does_not_inherit_the_unread_process(self) -> None:
        """A start read later than the enumeration that first listed the pid is another process on a recycled pid. The one first listed ended unread, so
        it refuses; the new one is classed with its own first sight, never the earlier one's."""
        for mode in ("recycled-start-unread", "recycled-path-unread"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual(case["unidentified"], [300], case)
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
                self.assertEqual(case["instances"], [5000, 300], case)
                self.assertGreaterEqual(case["by"]["300"]["first"], case["polls"][2], f"the recycled pid inherited the earlier first sight: {case}")

    def test_handover_a_process_on_a_recycled_tracked_pid_is_never_dropped(self) -> None:
        """Opus key3 on e048ccc6: P1 on pid 300 is tracked, and P2 is listed on that pid with Path empty and a readable new start. A readable start that no
        process has held is not P1 exiting, so a pid-only guard must not swallow it. P2 unread for its whole life is recorded and refuses the run: when it is gone by
        the next pass, and when P1 is never seen gone because HasExited, which opens by pid, reads P2 (master refuses in both). When this user cannot open P2 at all,
        both reads fail and HasExited gives nothing, which proves neither that P1 is alive nor that it is gone: P1 is held to no pid, its exit stays unobserved, and P2 is
        on the record. Adversary A1 on 6b63c057: a pass that saw P1 gone holds nothing either, so P2 unread both ways and listed only in that pass still refuses."""
        for mode in ("recycled-over-tracked-gone-next-pass", "recycled-over-tracked-never-seen-gone", "recycled-over-tracked-unopenable", "recycled-over-tracked-both-unread-one-pass"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual(case["unidentified"], [300], f"a process on a recycled pid that was never identified left no record: {case}")
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
                self.assertFalse(case["bench"], case)
        p1 = self.late_read("recycled-over-tracked-unopenable")["by"]["300"]
        self.assertIsNone(p1["goneMs"], f"a HasExited that gave nothing was recorded as an observed exit: {p1}")
        self.assertLess(p1["aliveMs"], self.late_read("recycled-over-tracked-unopenable")["by"]["5000"]["aliveMs"], f"a HasExited that gave nothing stamped the process alive: {p1}")

    def test_handover_a_failed_liveness_query_is_no_observed_exit(self) -> None:
        """Adversary A3 on 6b63c057, and its sibling at the catch: a liveness query that fails once on the measured app, alive throughout, records no exit. The seen
        key stops a later enumeration from tracking it again, so a false exit would stand and end its coverage early, and it would be accepted."""
        for mode in ("liveness-null-once", "liveness-throw-once"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                rec, polls = case["by"]["5000"], case["polls"]
                self.assertEqual([case["app"], case["instances"], case["unidentified"]], [5000, [5000], []], case)
                self.assertGreaterEqual(rec["last"], polls[4], f"a failed liveness query ended the tracking of a live process: {case}")
                self.assertIsNotNone(rec["goneMs"], case)
                self.assertIn(case["vwhy"], self.ACCEPTED, case)

    def test_pid_reuse_a_pid_reused_after_the_handle_is_released_ends_the_instance_at_the_reuse(self) -> None:
        """CORE-PARTITION-HELPER-PID-REUSE-1 (adversary A1 on 74c7d7d3, #696 r14b; Dot pr-696 comment 6470100169), the real helper body. The measured app is
        tracked with no handle held on it, so its liveness poll opens the pid. The runner releases its handle, the app's pid is reused before the helper's next
        poll, and the new process holds it for five polls before the pid is free. On the base the poll reads the new process and stamps the measured app alive
        through all five, with its samples, and the job ACCEPTS the record (the native acceptance trace: release, reuse before the exit is seen, false-alive
        samples, then gone evidence before the helper ends, so no coverage guard refuses it). Now every poll re-checks the birth identity (start time and image
        path) on the pid, and the first poll that reads another process ends the instance there: nothing after it is credited. The record says the app was
        not pinned by a held handle, and the job refuses it (adversary A1 on aa71dd11: a successor with the same start and path would read as the app)."""
        for mode in ("pid-reused-by-another-image", "pid-reused-by-the-same-image"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                app, ms = case["firstApp"], case["pollsMs"]
                # the app exits at enumeration 4 (pollsMs[3]); the first liveness poll after that runs before enumeration 5 (pollsMs[4])
                self.assertLessEqual(app["aliveMs"], ms[3], f"a poll that read the pid's new process stamped the measured app alive: {case}")
                self.assertIsNotNone(app["goneMs"], case)
                self.assertGreaterEqual(app["goneMs"], ms[3], case)
                self.assertLessEqual(app["goneMs"], ms[4], f"the measured app did not end at the first poll after its pid was reused: {case}")
                self.assertEqual([m for m in case["appSampleMs"] if m > ms[3]], [], f"samples taken after the reuse were credited to the measured app: {case}")
        trace = self.late_read("pid-reused-by-another-image")
        self.assertEqual([trace["app"], trace["instances"], trace["unidentified"]], [5000, [5000], []], trace)
        self.assertIs(trace["firstApp"]["pinned"], False, trace)
        self.assertEqual(trace["vwhy"], "measured-app-identity-unpinned", trace)
        self.assertFalse(trace["bench"], trace)

    def test_pid_reuse_a1_a_successor_with_the_same_start_and_path_on_an_unpinned_pid_refuses_the_run(self) -> None:
        """CORE-PARTITION-HELPER-PID-REUSE-1, adversary A1 on aa71dd11 (introduced): the process that takes the unpinned app's pid has the app's exact start
        ticks (an unsampled clock step) and its path, so every poll's identity re-read matches and its enumeration carries the app's seen key. On aa71dd11
        the app stays alive through the successor's life and the run is accepted. Now a measured app with no held handle refuses."""
        case = self.late_read("pid-reused-with-the-same-start-and-path")
        self.assertEqual(case["app"], 5000, case)
        self.assertEqual(case["vwhy"], "measured-app-identity-unpinned", f"a measured app whose pid a held handle never pinned was accepted: {case}")
        self.assertFalse(case["bench"], case)
        self.assertIn("appAffinityObserved=measured-app-identity-unpinned", case["why"])
        self.assertIs(case["firstApp"]["pinned"], False, case)

    def test_pid_reuse_a_listing_that_carries_a_gone_key_at_the_exe_is_recorded(self) -> None:
        """CORE-PARTITION-HELPER-PID-REUSE-1, adversary A1 on 4fdc1512 (introduced): an unpinned P0 is retired when another image takes its pid; a same-path
        process then listed with P0's exact start and a readable Path carries P0's gone key. An exited process is never listed, so it is a successor alive
        now; on 4fdc1512 the seen key skipped it and no overlap could see it. It is recorded unidentified and refuses. Control: the same successor at
        another exe is no same-path process and is skipped."""
        case = self.late_read("gone-key-relisted-readable")
        self.assertEqual(case["unidentified"], [300], f"a same-path process carrying a gone key was dropped: {case}")
        self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
        self.assertIsNotNone(case["by"]["300"]["goneMs"], f"the identity re-read did not retire P0: {case}")
        control = self.late_read("gone-key-relisted-other-exe")
        self.assertEqual(control["unidentified"], [], control)
        self.assertIsNotNone(control["by"]["300"]["goneMs"], control)

    def test_pid_reuse_the_pinned_flag_is_a_json_flag_and_only_false_refuses(self) -> None:
        """CORE-PARTITION-HELPER-PID-REUSE-1: the job's verdict on the measured app's pinned flag. false refuses (measured-app-identity-unpinned); true and
        absent are accepted as before; a number or a string (which -eq would read as a flag) is a malformed record."""
        body = r"""
$L = 639286128000000000
function New-PinRec([string]$Pinned) {
    $i = '{"pid":5000,"startUtcTicks":' + ($L + 30000000) + ',"firstSeenUtcTicks":' + ($L + 31000000) + ',"firstMs":3100,"lastSeenUtcTicks":' + ($L + 229500000) +
        ',"goneUtcTicks":' + ($L + 230500000) + ',"aliveMs":22950,"goneMs":23050,"affinityFirst":4095,"affinityLast":4095' + $Pinned + '}'
    ('{"schema":"mlv-app/core-partition-helper/v1","pid":4242,"app":' + $i + ',"instances":[' + $i + '],"others":[],"samples":[],"clockSkewMaxMs":0,"monoBaseMs":0,"endedBy":"stop-file"}') | ConvertFrom-Json
}
$out = [ordered]@{}
$cases = [ordered]@{ absent = ''; true = ',"pinned":true'; false = ',"pinned":false'; zero = ',"pinned":0'; text = ',"pinned":"yes"' }
foreach ($k in $cases.Keys) { $out[$k] = [string](Test-CorePartitionMeasuredApp (New-PinRec $cases[$k]) 5000 ($L + 29000000) ($L + 230000000) 0).why }
$out | ConvertTo-Json -Compress
"""
        got = self.drive("pinned-flag", body, True)
        self.assertEqual(got, {"absent": "", "true": "", "false": "measured-app-identity-unpinned", "zero": "helper-record-malformed", "text": "helper-record-malformed"}, got)

    def test_pid_reuse_control_the_same_identity_on_every_poll_keeps_the_instance_alive(self) -> None:
        """CORE-PARTITION-HELPER-PID-REUSE-1 control (passes on the base and with the fix): the same no-handle app, whose pid holds the same process on every
        poll, is alive through enumeration 9 with its samples credited, and is seen gone at the first poll after it exits. Its pinned twin (a held handle)
        is the same and is accepted."""
        for mode in ("pid-same-identity-control", "pid-pinned-control"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                app, ms = case["firstApp"], case["pollsMs"]
                self.assertEqual([case["app"], case["instances"], case["unidentified"]], [5000, [5000], []], case)
                self.assertGreaterEqual(app["aliveMs"], ms[8], f"a poll whose identity matched did not stamp the app alive: {case}")
                self.assertGreaterEqual(app["goneMs"], ms[9], case)
                self.assertLessEqual(app["goneMs"], ms[10], case)
                self.assertTrue([m for m in case["appSampleMs"] if m > ms[3]], f"the live app's samples were not credited: {case}")
        self.assertIn(self.late_read("pid-pinned-control")["vwhy"], self.ACCEPTED)

    def test_pid_reuse_r2_a_successor_with_the_same_start_at_another_path_ends_the_instance_at_the_reuse(self) -> None:
        """r2 (Dot pr-777 I1, hub ACK 6724631958): the path branch of the identity re-read on its own. The process that takes the unpinned app's pid at
        enumeration 4 has the app's exact start ticks but another image path, so the start read matches and only the Path read differs. The first poll after
        the reuse must end the instance there, as in the other-image case; without the path comparison it stays alive through the successor's life."""
        case = self.late_read("pid-reused-same-start-other-path")
        app, ms = case["firstApp"], case["pollsMs"]
        self.assertEqual([case["app"], case["instances"], case["unidentified"]], [5000, [5000], []], case)
        self.assertLessEqual(app["aliveMs"], ms[3], f"a poll that read another path on the pid (same start) stamped the measured app alive: {case}")
        self.assertIsNotNone(app["goneMs"], case)
        self.assertGreaterEqual(app["goneMs"], ms[3], case)
        self.assertLessEqual(app["goneMs"], ms[4], f"the measured app did not end at the first poll that read another path on its pid: {case}")
        self.assertEqual([m for m in case["appSampleMs"] if m > ms[3]], [], f"samples taken after the reuse were credited to the measured app: {case}")
        self.assertIs(app["pinned"], False, case)
        self.assertEqual(case["vwhy"], "measured-app-identity-unpinned", case)

    def test_pid_reuse_r2_a_partial_fresh_identity_read_after_hasexited_false_keeps_a_pinned_app_alive(self) -> None:
        """r2 (Dot pr-777 I1): the pinned fallback. HasExited reads false on every poll; from enumeration 4 on, one fresh identity read (the Path, or the start)
        fails and the other reads and matches. A held handle keeps the pid from being reused, so the process is still the app: every poll stamps it alive
        through enumeration 9, it is seen gone at the first poll after it exits, and the run is accepted. Without the pinned fallback no poll after
        enumeration 3 would stamp it alive."""
        for mode in ("id-path-unread-pinned", "id-start-unread-pinned"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                app, ms = case["firstApp"], case["pollsMs"]
                self.assertEqual([case["app"], case["instances"], case["unidentified"]], [5000, [5000], []], case)
                self.assertIs(app["pinned"], True, case)
                self.assertGreaterEqual(app["aliveMs"], ms[8], f"a pinned app whose fresh identity read failed once per poll was not stamped alive: {case}")
                self.assertGreaterEqual(app["goneMs"], ms[9], case)
                self.assertLessEqual(app["goneMs"], ms[10], case)
                self.assertTrue([m for m in case["appSampleMs"] if m > ms[3]], f"the pinned live app's samples were not credited: {case}")
                self.assertIn(case["vwhy"], self.ACCEPTED, case)

    def test_pid_reuse_r2_a_partial_fresh_identity_read_after_hasexited_false_gives_an_unpinned_app_no_new_alive_stamp(self) -> None:
        """r2 (Dot pr-777 I1): the unpinned branch. The same polls on an app with no held handle: HasExited (which opens the pid) reads false, but one fresh
        identity read fails, so nothing says the pid's occupant is still the app. The poll is unknown: no new alive stamp (aliveMs stays at the last poll
        before enumeration 4, and no sample after it is credited) and no exit either (the instance stays tracked until the pid is free, then it is gone)."""
        for mode in ("id-path-unread-unpinned", "id-start-unread-unpinned"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                app, ms = case["firstApp"], case["pollsMs"]
                self.assertEqual([case["app"], case["instances"], case["unidentified"]], [5000, [5000], []], case)
                self.assertIs(app["pinned"], False, case)
                self.assertLessEqual(app["aliveMs"], ms[3], f"an unpinned app whose fresh identity read failed was stamped alive: {case}")
                self.assertEqual([m for m in case["appSampleMs"] if m > ms[3]], [], f"samples taken while the unpinned app's identity was unread were credited: {case}")
                self.assertGreaterEqual(app["goneMs"], ms[9], f"a failed identity read on an unpinned app was recorded as its exit: {case}")
                self.assertLessEqual(app["goneMs"], ms[10], case)
                self.assertEqual(case["vwhy"], "measured-app-identity-unpinned", case)

    def test_pid_reuse_r2_a1_a_path_equal_to_the_exe_only_under_culture_comparison_is_another_exe(self) -> None:
        """r2, adversary A1 on f82e5037 (introduced at the seen-key rule; siblings the identity re-read and the listing's two path tests). PowerShell's -ieq /
        -ine compare culture-sensitively and ignore U+00AD, so a process at the app's path with a soft hyphen in its file name (another file) read as the app's
        path. The seen-key rule then recorded a successor at that other exe unidentified and refused a valid run; the identity re-read kept an unpinned app
        alive on a successor at that path; the listing tracked such a process as a same-path instance, or held it pending and then unidentified. Every path the
        helper compares with the exe's is now compared ordinally, case-insensitive (as Test-PresentMonIdentityText does), so each is another exe."""
        with self.subTest(mode="gone-key-relisted-culture-equal-exe"):
            relisted = self.late_read("gone-key-relisted-culture-equal-exe")
            self.assertEqual(relisted["unidentified"], [], f"a gone key relisted at a culture-equal other exe was recorded unidentified: {relisted}")
            self.assertIsNotNone(relisted["by"]["300"]["goneMs"], relisted)
        with self.subTest(mode="pid-reused-same-start-culture-equal-path"):
            reused = self.late_read("pid-reused-same-start-culture-equal-path")
            app, ms = reused["firstApp"], reused["pollsMs"]
            self.assertLessEqual(app["aliveMs"], ms[3], f"a successor at a culture-equal other path (same start) stamped the measured app alive: {reused}")
            self.assertIsNotNone(app["goneMs"], reused)
            self.assertLessEqual(app["goneMs"], ms[4], f"the measured app did not end at the first poll that read a culture-equal other path on its pid: {reused}")
        for mode in ("culture-equal-path-listed", "culture-equal-path-start-unread"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual([case["unidentified"], case["others"], case["instances"]], [[], [], [5000]], f"a process at a culture-equal other exe was classed as the app's path: {case}")
                self.assertIn(case["vwhy"], self.ACCEPTED, case)

    def test_pid_reuse_r3_i3_an_equal_length_culture_equal_path_is_another_exe_at_each_site(self) -> None:
        """r3 (Dot pr-777 I3, hub chat ruling 2026-11-08T19:23:06Z). The soft-hyphen cases above change the path's length, so the length guard alone tells
        them apart and they cannot say whether the comparison is ordinal. Here the app's exe is named with U+00C5 and the compared path has U+212B ANGSTROM
        SIGN in its place: the same length, equal under culture comparison (-ieq, CurrentCultureIgnoreCase), another file under OrdinalIgnoreCase. At each of
        the four sites it must be another exe, with the outcome of the soft-hyphen case at that site."""
        with self.subTest(mode="gone-key-relisted-angstrom"):
            relisted = self.late_read("gone-key-relisted-angstrom")
            self.assertEqual(relisted["unidentified"], [], f"the seen-key rule read a culture-equal equal-length other exe as the exe's: {relisted}")
            self.assertIsNotNone(relisted["by"]["300"]["goneMs"], relisted)
        with self.subTest(mode="pid-reused-same-start-angstrom"):
            reused = self.late_read("pid-reused-same-start-angstrom")
            app, ms = reused["firstApp"], reused["pollsMs"]
            self.assertLessEqual(app["aliveMs"], ms[3], f"the identity re-read read a culture-equal equal-length other path (same start) as the app's: {reused}")
            self.assertIsNotNone(app["goneMs"], reused)
            self.assertLessEqual(app["goneMs"], ms[4], f"the measured app did not end at the first poll that read a culture-equal equal-length other path: {reused}")
        for mode in ("path-start-unread-angstrom", "path-listed-angstrom"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual([case["unidentified"], case["others"], case["instances"]], [[], [], [5000]], f"the listing classed a culture-equal equal-length other exe as the app's path: {case}")
                self.assertIn(case["vwhy"], self.ACCEPTED, case)

    def test_pid_reuse_r3_i3_control_the_same_path_in_another_ascii_case_is_the_exe_at_each_site(self) -> None:
        """r3 (Dot pr-777 I3) control: the same four sites with the compared path the exe's own, every ASCII letter upper-cased (the U+00C5 kept). Windows paths
        are case-insensitive, so it is the exe at every site, with the outcome of the exact path there: a gone key carried at the exe is recorded unidentified;
        a same-start successor at the exe passes the identity re-read on every poll (only the missing pin refuses it); a same-path process whose start never
        reads is recorded unidentified; one whose start reads is tracked as a same-path instance. A case-sensitive comparison fails each."""
        with self.subTest(mode="gone-key-relisted-case"):
            relisted = self.late_read("gone-key-relisted-case")
            self.assertEqual(relisted["unidentified"], [300], f"the seen-key rule read the exe's path in another case as another exe: {relisted}")
            self.assertEqual(relisted["vwhy"], "same-path-instance-unidentified", relisted)
            self.assertIsNotNone(relisted["by"]["300"]["goneMs"], relisted)
        with self.subTest(mode="pid-reused-same-start-case"):
            reused = self.late_read("pid-reused-same-start-case")
            app, ms = reused["firstApp"], reused["pollsMs"]
            self.assertGreaterEqual(app["aliveMs"], ms[8], f"the identity re-read read the exe's path in another case as another process: {reused}")
            self.assertGreaterEqual(app["goneMs"], ms[9], reused)
            self.assertLessEqual(app["goneMs"], ms[10], reused)
            self.assertIs(app["pinned"], False, reused)
            self.assertEqual(reused["vwhy"], "measured-app-identity-unpinned", reused)
        with self.subTest(mode="path-start-unread-case"):
            case = self.late_read("path-start-unread-case")
            self.assertEqual(case["unidentified"], [400], f"the listing did not hold the exe's path in another case (start unread) as a same-path process: {case}")
            self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
        with self.subTest(mode="path-listed-case"):
            case = self.late_read("path-listed-case")
            self.assertEqual([case["unidentified"], case["others"], case["instances"]], [[], [], [5000, 400]], f"the listing did not track the exe's path in another case as a same-path instance: {case}")

    def test_handover_a_process_on_a_recycled_tracked_pid_keeps_its_real_first_sight(self) -> None:
        """The same P2 alive and readable from enumeration 6: its first sight is enumeration 4, the pass that first listed it, not one pass late."""
        case = self.late_read("recycled-over-tracked-read-later")
        self.assertEqual(case["unidentified"], [], case)
        self.assertEqual(case["instances"], [5000, 300, 300], f"P1 and P2 are two instances: {case}")
        rec, polls = case["by"]["300"], case["polls"]
        self.assertGreaterEqual(rec["first"], polls[3], case)
        self.assertLess(rec["first"], polls[4], f"the first sight of a process on a recycled tracked pid is a pass late: {case}")

    def test_handover_an_unread_process_is_not_dropped_on_a_read_that_cannot_tell_it_from_its_successor(self) -> None:
        """Sibling at the pending removal: P1 is unread, and the pid then reads at another path with its start unread. The recycle check cannot run without a start, so
        that read cannot say P1 was identified and its entry stays: refused when nothing ever tells them apart. Control: with no unread process on that
        pid, another-path with a failed start read refuses nothing, as on master."""
        case = self.late_read("recycled-other-path-start-unread")
        self.assertEqual(case["unidentified"], [300], f"an unread process was removed by a read that could not identify it: {case}")
        self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
        control = self.late_read("other-path-start-unread-from-the-first")
        self.assertEqual([control["unidentified"], control["others"], control["instances"]], [[], [], [5000]], control)
        self.assertIn(control["vwhy"], self.ACCEPTED, control)

    def test_handover_a_start_read_at_first_sight_is_the_identity_the_later_read_is_held_to(self) -> None:
        """P1's start was read at first sight, so a different start on that pid is another process even when it is no later than the listing's stamp (a clock
        stepped back between them makes that possible). P1 refuses, and P2 gets its own first sight, never P1's."""
        case = self.late_read("recycled-start-not-later")
        self.assertEqual(case["unidentified"], [300], f"P2 inherited an unread P1 and P1 left no record: {case}")
        self.assertEqual(case["instances"], [5000, 300], case)
        self.assertGreaterEqual(case["by"]["300"]["first"], case["polls"][2], case)

    def test_handover_a_start_read_after_first_sight_refuses_and_then_holds_its_pid(self) -> None:
        """Adversary A2 on 6b63c057, kept under the r3 ruling: P1 is unread both ways at first sight, and its start reads on the next enumeration with its Path still
        empty. A start unread at first sight is never recovered, so that read refuses the entry (r3), and the pid goes pending again with the start it just read. P2
        then takes the pid with a start also before the first listing, and that saved start refuses it too: at another path P2 erases nothing, and at the app's path
        it does not inherit P1's first sight. Two records, one per refusal; the verdict is the same."""
        for mode, instances in (("start-recovered-then-recycled-other-path", [5000]), ("start-recovered-then-recycled-same-path", [5000, 300])):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual(case["unidentified"], [300, 300], f"a successor erased or inherited an unread process: {case}")
                self.assertEqual(case["instances"], instances, case)
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
        same = self.late_read("start-recovered-then-recycled-same-path")
        self.assertGreaterEqual(same["by"]["300"]["first"], same["polls"][2], f"the successor inherited the earlier first sight: {same}")

    def test_handover_a_backward_clock_step_within_tolerance_is_not_a_recycled_pid(self) -> None:
        """Sol on e048ccc6, catalogue row CP-CLOCK-REUSE: the process started before its first listing, but a backward step within the supported 1000 ms makes the
        listing's stamp the earlier one. Its start was read at first sight, so that start identifies it and no predecessor is invented. A step of 1000 ms plus the
        sampling noise can be past the job's tolerance, which is its own refusal and is not under test at that size."""
        for ms in CLOCK_STEPS_MS:
            with self.subTest(step=ms):
                case = self.late_read(f"clock-back-path-{ms}")
                # The gap reads short by the time between the helper's two clock zeros, which a loaded host can stretch, so only the larger steps are held to it.
                if ms >= 400:
                    self.assertGreaterEqual(case["skew"], ms * 0.5, f"the clock double did not reach the helper: {case}")
                self.assertGreater(case["by"]["5000"]["start"], case["polls"][0] - ms * 10000, f"the input no longer has the listing's stamp before the start: {case}")
                self.assertEqual(case["unidentified"], [], f"a backward step within tolerance invented an unidentified predecessor: {case}")
                self.assertEqual([case["app"], case["instances"]], [5000, [5000]], case)
                self.assertIn(case["vwhy"], self.ACCEPTED + (("clock-discontinuity",) if ms == 1000 else ()), case)

    def test_handover_with_no_start_read_a_clock_gap_is_doubt_and_doubt_refuses(self) -> None:
        """Adversary A1 on c49e90b6. With the start unread at first sight nothing can prove identity, so a successor inside a sampled clock gap must not erase or
        inherit P1. Since r3 any later start on that pid refuses, whatever the clock did; the same-process input refuses too, as on the base."""
        for mode, instances in (("recycled-inside-gap-other-path", [5000]), ("recycled-inside-gap-same-path", [5000, 300])):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertGreaterEqual(case["skew"], 250, f"the clock double did not reach the helper: {case}")
                self.assertEqual(case["unidentified"], [300], f"a successor inside the clock gap erased or inherited an unread process: {case}")
                self.assertEqual(case["instances"], instances, case)
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
        for ms in CLOCK_START_UNREAD_STEPS_MS:
            with self.subTest(step=ms):
                case = self.late_read(f"clock-back-start-{ms}")
                self.assertEqual([case["app"], case["instances"], case["unidentified"]], [5000, [5000], [5000]], case)
                self.assertIn(case["vwhy"], ("same-path-instance-unidentified", "clock-discontinuity") if ms == 1000 else ("same-path-instance-unidentified",), case)

    def test_handover_a_start_unread_at_first_sight_is_never_recovered(self) -> None:
        """Adversary A1 and A2 on 6180c3e7, closed by HUB RULING 2026-11-06 (r3). With P1's start unread at first sight, only the listing's stamp was left to tell
        P1 from a successor, and a start earlier than that stamp is no proof: P2 can start between the enumeration and its stamp (A1), or the clock can step back after
        the pass sampled the gap (A2). P2 then erased P1 (another path) or inherited P1's first sight (the app's path), and P1 left no record. Any later start read on
        that pid now refuses, as on the base."""
        for mode, instances in (("a1-recycled-before-stamp-other-path", [5000]), ("a1-recycled-before-stamp-same-path", [5000, 300]),
                                ("a2-step-after-gap-sample-other-path", [5000]), ("a2-step-after-gap-sample-same-path", [5000, 300])):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual(case["unidentified"], [300], f"a successor erased or inherited a process whose start was unread at first sight: {case}")
                self.assertEqual(case["instances"], instances, case)
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
                self.assertFalse(case["bench"], case)
        a1 = self.late_read("a1-recycled-before-stamp-same-path")
        self.assertLess(a1["by"]["300"]["start"], a1["polls"][0], f"the input no longer has the successor's start before the first listing: {a1}")
        self.assertGreaterEqual(a1["by"]["300"]["first"], a1["polls"][1], f"the successor inherited the unread process's first sight: {a1}")
        # the step is applied after the deciding pass sampled the gap, and is seen later
        self.assertGreaterEqual(self.late_read("a2-step-after-gap-sample-other-path")["skew"], 250, "the clock double did not reach the helper")

    def test_handover_a_recovery_needs_the_first_listed_process_alive_on_its_held_handle(self) -> None:
        """Adversary A1 and A2 on 203a5bb1 (pass 4): an equal start is no identity. The start read at first sight can be the successor's (the pid passed between
        the Path and StartTime reads, A1), or a successor can get the same start after a backward clock step (A2). Either way P2 erased P1 (another path) or inherited
        its first sight (the app's path), and P1 left no record. The handle is now opened before the first-sight reads and kept with the pending entry, and a later
        read recovers only while that held process has not exited: alive, it held the pid from before its first reads until now, so the later read is its own.
        P1 has exited here, so it refuses, as on the base, and P2 is held to its own handle and first sight. With no handle (a process this user cannot open)
        nothing recovers: it is recorded once at first sight and never tracked, exactly as on the base."""
        for mode, instances in (("p4a1-same-start-other-path", [5000]), ("p4a1-same-start-same-path", [5000, 300]), ("p4a2-same-start-after-step-same-path", [5000, 300])):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual(case["unidentified"], [300], f"a successor with the same start erased or inherited an unread process: {case}")
                self.assertEqual(case["instances"], instances, case)
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
        same = self.late_read("p4a1-same-start-same-path")
        self.assertGreaterEqual(same["by"]["300"]["first"], same["polls"][1], f"the successor inherited the unread process's first sight: {same}")
        unopened = self.late_read("path-late-handle-unopened")
        self.assertEqual([unopened["instances"], unopened["unidentified"]], [[], [5000]], unopened)
        self.assertFalse(unopened["bench"], unopened)

    def test_handover_a_failure_before_the_first_poll_still_publishes_the_record(self) -> None:
        """Adversary pass 5 A2 on 8ad00092: the first Processor Information read throws before the pending state exists. The stop-time sweep of pending pids ran
        on that missing state and threw inside finally, so no record was published; the base publishes the caught error. It is published again."""
        if type(self)._late_read_result is None:
            self.late_read("control")
        case = type(self)._late_read_result["counter-read-throws"]
        self.assertTrue(case["record"], f"a failure before the first poll left no helper record: {case}")
        self.assertTrue([e for e in case["errors"] if str(e).startswith("helper:")], case)

    def test_handover_a_start_unread_at_first_sight_refuses_even_when_it_reads_later(self) -> None:
        """The cost of that ruling, stated: a process whose StartTime fails at first sight and reads later cannot be told from a successor on its pid, so it refuses
        same-path-instance-unidentified, as on the base, whether or not its Path read too (r1's start-late, both-late and prelaunch-start-late, which recovered
        on e048ccc6 to 6180c3e7). Only a Path failure with the start read at first sight recovers, the one shape measured on a real process (CREATE_SUSPENDED)."""
        for mode in ("start-late", "both-late"):
            with self.subTest(mode=mode):
                case = self.late_read(mode)
                self.assertEqual([case["app"], case["instances"], case["unidentified"]], [5000, [5000], [5000]], case)
                self.assertEqual(case["vwhy"], "same-path-instance-unidentified", case)
                self.assertFalse(case["bench"], case)
        pre = self.late_read("prelaunch-start-late")
        self.assertEqual([pre["instances"], pre["others"], pre["unidentified"]], [[5000], [200], [200]], pre)
        self.assertEqual(pre["vwhy"], "same-path-instance-unidentified", pre)

    def test_handover_a_real_process_caught_before_its_loader_ran_is_classed_after_it_resumes(self) -> None:
        """Nothing doubled but the counter category: a real stand-in process held suspended through two whole enumerations. Its Path really is unreadable
        then (the driver checks), and StartTime is not. Once it runs it is the measured app, with its real first sight from before the resume. On the
        base this is the hosted failure: seen None, instances [], the measured pid unidentified."""
        got = self.drive("real-suspended", REAL_SUSPENDED_DRIVER, True)
        self.assertEqual(got["pathWhileSuspended"], "", f"this OS reads Path before the loader runs, so the test no longer reproduces the failed read: {got}")
        self.assertEqual(got["endedBy"], "stop-file", got)
        self.assertEqual(got["unidentified"], [], f"the measured process was settled unidentified by a failed first read: {got}")
        self.assertEqual(got["instances"], [got["measuredPid"]], got)
        self.assertEqual(got["app"], got["measuredPid"], got)
        self.assertIn(got["vwhy"], self.ACCEPTED, got)
        self.assertLess(got["first"], got["resume"], f"the first sight is not the real one, from before the process ran: {got}")
        self.assertGreater(got["last"], got["resume"], got)
        self.assertGreaterEqual(got["start"], got["launch"], f"the launch-instant rule: {got}")

    def test_b2_a_feed_read_completed_after_the_window_publishes_no_row(self) -> None:
        """B2 (sol r9 B2 = adversary r9 8cf7e883 A2, literal): an end read that completed 120 s (or 40 s) after the smoke end may hold rows written
        after the run, so none is published (feed-read-after-window), for a post-run 99 W row and for a stale one; the in-window control publishes."""
        for case in ("read-delayed-to-141000", "stale-row-read-at-141000", "read-delayed-40s"):
            with self.subTest(case=case):
                self.assertEqual(self.r["b2"][case], [None, None, None, "feed-read-after-window"], self.r["b2"])
        self.assertEqual(self.r["b2"]["in-window-control"], [1, 40.0, 61.0, ""], self.r["b2"])
        # the start mark's freshness span ends at its read's completion: 199 s is past the 120 s limit, 1.1 s is not
        self.assertEqual(self.r["b2Start"], [None, "feed-freshness-unverified", 30.0, ""], self.r["b2Start"])

    def test_b2_the_feed_readers_stamp_the_completion_of_their_read(self) -> None:
        """B2 siblings (Read-CorePartitionFeedMark / Read-CorePartitionFeedSince): a read delayed 1500 ms after its stamp carries doneMs >= 1500 ms
        after monoMs."""
        rd = self.r["b2Reader"]
        for mark in rd:
            self.assertTrue(mark[0], f"a feed mark has no completion time: {rd}")
            self.assertGreaterEqual(mark[1], 1500, rd)

    def test_b3_a_process_chronology_that_cannot_be_ordered_refuses_attribution(self) -> None:
        """B3 (sol r9 B3 = adversary r9 8cf7e883 A3, literal): a UTC step between two polls stamps PID 6000's start after its own first sighting, so
        the wall-clock overlap test misses it; the run is refused (process-chronology-inconsistent). A process the monotonic clock proves alive beside
        the app is an overlap whatever its wall stamps say; a record without first-sight times proves no order. Control: no step, no overlap."""
        expected = {"utc-step-hides-overlap": "process-chronology-inconsistent", "monotonic-concurrent-wall-disjoint": "same-path-instance-overlap",
                    "first-sight-unrecorded": "process-chronology-unverified"}
        for case, code in expected.items():
            with self.subTest(case=case):
                bench, load, why = self.r["b3"][case]
                self.assertEqual([bench, load], [False, False], f"{case}: {why}")
                self.assertIn(f"appAffinityObserved={code}", why)
        self.assertEqual(self.r["b3"]["no-step-no-overlap-control"][:2], [True, True], self.r["b3"])

    def test_b4_a_load_session_whose_worker_did_not_join_is_refused(self) -> None:
        """B4 (sol r9 B4): the measured app's load session counts only when Halt() joined every worker; not joined is load-worker-not-joined, an
        unrecorded outcome load-join-unverified; the joined control is accepted at 2.0 GB/s."""
        for case, code in (("not-joined", "load-worker-not-joined"), ("join-unrecorded", "load-join-unverified")):
            with self.subTest(case=case):
                bench, load, gbps, why = self.r["b4"][case]
                self.assertEqual([bench, load, gbps], [True, False, None], f"{case}: {why}")
                self.assertIn(f"partitionLoadGBps={code}", why)
        self.assertEqual(self.r["b4"]["joined-control"][:3], [True, True, 2.0], self.r["b4"])

    def test_b4_a_worker_held_past_its_join_never_enters_the_next_load_session(self) -> None:
        """B4 (sol r9 B4), the helper's own load class: a session-A worker parked past Halt()'s Join(5000) is released inside session B (8 workers,
        32 MiB). Halt() reports A as not joined; the released worker finishes its one pass and stops (it reads A's stop flag); B's bytes are exactly its
        own 8 workers' passes. On 8cf7e883 Begin resets the shared flag, so the old worker keeps running in B and its bytes are counted as B's."""
        got = self.drive("b4", B4_DRIVER, False)
        self.assertEqual(got["api"], "session", f"the load class is not one object per session: {got}")
        self.assertGreaterEqual(got["aEndMs"], 4500, f"the held worker was not held past Join: {got}")
        self.assertIs(got["aJoined"], False, got)
        self.assertIs(got["bJoined"], True, got)
        self.assertEqual(got["bWorkers"], 8, got)
        self.assertLessEqual(got["heldWorkerPassesInB"], 1, f"the old worker kept running inside session B: {got}")
        self.assertEqual(got["bBytes"], got["bOwnWorkersBytes"], f"session B's bytes are not its own workers': {got}")


# r11 B1 (sol r10 B1 = key3 r10 on d5233ef9, CP-FEED-END-ANCHOR): the job's own cleanup region (the body of the generator's $cpPost, lifted by AST; no
# job is generated, so the same driver runs against any generator) on a fake monotonic clock. The smoke call returned at mono 21000; 'entry' later
# than that is a stall before the region's first statement. The job's affinity restore stalls 'restore' ms (its setter advances the clock). The feed's
# 99 W / 99 C row was appended just before the end read, which completes 500 ms after it starts. The helper's signed record (accepted: this job's key,
# its launch pid, exit 0) puts the measured app's last alive poll at 'alive' and the poll that saw it gone at 'gone' on the job's monotonic base;
# 'gone' $null is a record without that base. adversary r11 (5f75e044) A1: a helper descheduled 40 s after the app exited sees it gone late.
# The wall clock runs with the fake monotonic one (the end stamp's wall read is "now"), so the measured-app verdict sees consistent clocks; the
# runner launched pid 5000 at mono 1500 and saw it exit at 20850; the recorded instance with that pid started at 'start' (adversary r11 4078c9a7 A1:
# a later instance reusing the pid, started after the runner's exit).
R11_CLEANUP = r"""
$asg = $ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -eq '$cpPost' }, $true) | Select-Object -First 1
if ($null -eq $asg) { throw 'the generator has no $cpPost cleanup region' }
$post = @($asg.Right.FindAll({ param($n) $n -is [System.Management.Automation.Language.StringConstantExpressionAst] -and $n.StringConstantType -eq 'SingleQuotedHereString' }, $true))[0].Value
function Write-JobTrace([string]$Message) { }
function Publish-AttrCudaText { param([string]$Path, [string]$Value) }
function New-AttrCudaDirectory { param([string]$Path) }
function Save-Json { param($Object, $Path) $global:cpSaved = $Object }
function Get-CorePartitionMonoMs { [double]$global:cpClk }
# r13 (CP-FEED-START-ANCHOR): the run log the result names; the R13 driver sets $global:cpLog per case ($null: the resolver throws, as the real one
# does for a result without a verified log)
# r13b (A2): like the real one, it returns the path and the sha256 it checked; $global:cpSwap, when set, is written over the file AFTER that
# check (a same-length rewrite between the resolver's check and the caller's read of .path)
function Resolve-AttrCudaSmokeRunLog { param($ResultJsonPath, $ContainingRoot) if (-not $global:cpLog) { throw 'run log unresolvable' }; $h = (Get-FileHash -LiteralPath $global:cpLog -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($null -ne $global:cpSwap) { [IO.File]::WriteAllText($global:cpLog, $global:cpSwap) }
    [pscustomobject]@{ path = $global:cpLog; sha256 = $h } }
# CORE-PARTITION-B1-STALL-TEST-FLAKE-1: the job's wall clock reads (Get-Date) follow the fake monotonic clock, so the job's measured wall/mono gap
# is 0 whatever real time the host spends between this driver's steps. Against the real clock that gap was the real time between $now (below)
# and the job's own read: over 250 ms on a loaded hosted runner it moved the start bound (the rows sit 500 ms past the playback start) and the
# case published feed-no-rows-in-window, or one row fewer, intermittently. CP_WALL_STALL_MS (below) injects exactly that real time.
function Get-Date { $L.AddMilliseconds($global:cpClk - 1000) }
__FIXTURE_ZONE_PS__
$row = "26.10.2026,12:01:00,x,99,99,Yes,Yes`n"
function Read-CorePartitionFeedSince($Path, $Offset, $Before) {
    $m = $global:cpClk; $global:cpClk += 500
    @{ exists = $true; length = 34 + $row.Length; monoMs = [int64]$m; doneMs = [int64]$global:cpClk; created = 123; fileId = 'same'; before = ''; window = $row; windowStartsMidRow = $false
        replaced = $false; truncated = $false; shortRead = $false; readUtcTicks = 0; lastWriteUtcTicks = 0 }
}
$cases = [ordered]@{
    'zero-delay-control' = @(21000, 0, 20900, 20750, 2000)
    'restore-stall-40s' = @(21000, 40000, 20900, 20750, 2000)
    'restore-stall-80s' = @(21000, 80000, 20900, 20750, 2000)
    'stall-before-the-end-stamp-40s' = @(61000, 0, 20900, 20750, 2000)
    'no-observed-exit' = @(21000, 0, $null, 20750, 2000)
    'helper-saw-the-exit-40s-late' = @(61000, 0, 61000, 20800, 2000)
    'a-later-instance-with-the-measured-pid' = @(61000, 0, 60200, 60000, 22000)
}
$u8 = [Text.Encoding]::UTF8
$out = [ordered]@{}
foreach ($k in $cases.Keys) {
  try {
    $c = $cases[$k]; $dir = Join-Path $env:CP_DIR $k; [void](New-Item -ItemType Directory -Path $dir)
    $global:cpClk = [double]$c[0]; $global:cpDelay = [double]$c[1]
    $corePartitionJob = [ordered]@{ affinityRequested = '0x00FFF'; affinityApplied = '0x00FFF'; affinityBefore = '0xFFFFF'; affinityRestored = $null }
    $corePartitionJobProc = [pscustomobject]@{}
    $corePartitionJobProc | Add-Member -MemberType ScriptProperty -Name ProcessorAffinity -Value { [int64]1048575 } -SecondValue { $global:cpClk += $global:cpDelay }
    $corePartitionJobProc | Add-Member -MemberType ScriptMethod -Name Refresh -Value { }
    # fixture-clock-DST (sol r1 B1, PR 783): CP_FIXTURE_NOW_UTC puts this driver's "now" at a chosen instant (the job's wall clock follows $L through
    # the Get-Date double below), so a test can drive the feed fixture through a repeated or skipped local hour without touching the host clock
    $now = $(if ($env:CP_FIXTURE_NOW_UTC) { [DateTime]::Parse($env:CP_FIXTURE_NOW_UTC, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AssumeUniversal -bor [Globalization.DateTimeStyles]::AdjustToUniversal) } else { [DateTime]::UtcNow })
    $L = $now.AddMilliseconds(1000 - $c[0])
    # sol r2 on 18762e90 (B2, the sibling): each declared injection is witnessed in its case's directory, out of the compared output. The forced "now" is read
    # back from the anchor the case uses; a witness that cannot be written is a missing one, never a case that throws
    if ($env:CP_FIXTURE_NOW_UTC) { try { [IO.File]::WriteAllText((Join-Path $dir 'injected.CP_FIXTURE_NOW_UTC'), $L.AddMilliseconds($c[0] - 1000).ToString('o')) } catch { } }
    if ($env:CP_WALL_STALL_MS) { $cpSlept = [Diagnostics.Stopwatch]::StartNew(); Start-Sleep -Milliseconds ([int]$env:CP_WALL_STALL_MS); try { [IO.File]::WriteAllText((Join-Path $dir 'injected.CP_WALL_STALL_MS'), [string]$cpSlept.ElapsedMilliseconds) } catch { } }
    $W = { param([double]$m) $L.AddMilliseconds($m - 1000).Ticks }
    # r13c (CP-FEED-START-ANCHOR, rule (a)): a feed row's HWiNFO stamp (local d.M.yyyy,H:mm:ss.fff) for monotonic $m; the window row is stamped
    # at 2000, after the measured session's playback start (1500)
    $H = { param([double]$m) Format-CpFixtureStamp ([DateTime]::new((& $W $m), [DateTimeKind]::Utc)) }
    $row = (& $H 2000) + ",x,99,99,Yes,Yes`n"
    $corePartitionMeasuredLaunchUtc = $L; $corePartitionPreHelperUtc = $L.AddSeconds(-1)
    $corePartitionClockPairs = [Collections.Generic.List[object]]::new(); $corePartitionClockPairs.Add(@($corePartitionMeasuredLaunchUtc.Ticks, [double]1000))
    $corePartitionMeasuredLaunchMonoMs = [double]1000
    # r13: the measured session's playback starts 500 ms after the start mark, inside the start slack, so the start bound passes these cases
    # r13b (A1): the session's summary at 20000, its stamp less the start's equal to its monotonic elapsed_ms
    $global:cpLog = Join-Path $dir 'run.log'; $global:cpSwap = $null
    $S = { param([double]$m) [DateTime]::new((& $W $m), [DateTimeKind]::Utc).ToString('yyyy-MM-ddTHH:mm:ss.fffZ') }
    [IO.File]::WriteAllText($global:cpLog, '[' + (& $S 1500) + "] [info] [0x1] playback_smoke.start session=1 position=0`n[" + (& $S 1600) + "] [info] [0x1] playback_smoke.measured_session id=1`n[" + (& $S 20000) + "] [info] [0x1] playback_smoke.summary session=1 reason=play-stop elapsed_ms=18500.000 presented_frames=1`n")
    $corePartitionFeedPath = Join-Path $dir 'feed.csv'
    $corePartitionFeedPreHelper = @{ exists = $true; length = 0; beforeOffset = 0; before = ''; shortRead = $false; monoMs = [int64]500; doneMs = [int64]500; created = 123; fileId = 'same'; readUtcTicks = 0; lastWriteUtcTicks = 0 }
    $corePartitionFeedStart = @{ exists = $true; length = 34; beforeOffset = 0; shortRead = $false; monoMs = [int64]1000; doneMs = [int64]1000; created = 123; fileId = 'same'
        before = "26.10.2026,12:00:00,x,30,10,No,No`n"; window = ''; windowStartsMidRow = $false; readUtcTicks = 0; lastWriteUtcTicks = 0 }
    $resultPath = Join-Path $dir 'result.json'
    [IO.File]::WriteAllText($resultPath, ([ordered]@{ process = [ordered]@{ id = 5000; startedAtUtc = [DateTime]::new((& $W 1500), [DateTimeKind]::Utc).ToString('o'); endedAtUtc = [DateTime]::new((& $W 20850), [DateTimeKind]::Utc).ToString('o') } } | ConvertTo-Json -Depth 3))
    $corePartitionHelper = [pscustomobject]@{ HasExited = $true; ExitCode = 0 }
    $corePartitionHelper | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { $true }
    $corePartitionHelper | Add-Member -MemberType ScriptMethod -Name Kill -Value { }
    $corePartitionHelperLaunch = [ordered]@{ pid = 4242; ready = $true }
    $corePartitionHelperNonce = 'r11-end-anchor'; $corePartitionHelperOut = Join-Path $dir 'helper.json'
    $corePartitionMeasuredFile = Join-Path $dir 'measured'; $corePartitionStopFile = Join-Path $dir 'stop'
    $mb = $(if ($null -ne $c[2]) { ',"monoBaseMs":800' } else { '' })
    $gone = $(if ($null -ne $c[2]) { $c[2] } else { 20900 })
    $inst = '{"pid":5000,"startUtcTicks":' + (& $W $c[4]) + ',"firstSeenUtcTicks":' + (& $W ($c[4] + 100)) + ',"firstMs":' + ($c[4] + 100 - 800) + ',"aliveMs":' + ($c[3] - 800) + ',"goneUtcTicks":' + (& $W $gone) + ',"goneMs":' + ($gone - 800) + '}'
    $rb = $u8.GetBytes('{"schema":"mlv-app/core-partition-helper/v1","pid":4242' + $mb + ',"app":' + $inst + ',"instances":[' + $inst + '],"others":[],"clockSkewMaxMs":0}')
    [IO.File]::WriteAllBytes($corePartitionHelperOut, $rb)
    [IO.File]::WriteAllText("$corePartitionHelperOut.mac", [Convert]::ToHexString([Security.Cryptography.HMACSHA256]::new($u8.GetBytes($corePartitionHelperNonce)).ComputeHash($rb)))
    $corePartitionHelperNotReady = $false; $corePartitionHelperWhy = $null; $corePartitionHelperExit = $null
    $corePartitionErrors = [Collections.Generic.List[string]]::new()
    $Pub = $dir; $CorePartitionBenchMask = [int64]4095; $CorePartitionLoadMask = [int64]1044480; $CorePartitionLoadThreads = 8; $CorePartitionHelperMask = [int64]1044480
    $global:cpSaved = $null
    . ([scriptblock]::Create($post))
    # r14 (sol r13d B1): the cleanup region only builds the record; the job publishes it once, after the snapshot comparison (the lifted
    # Publish-CorePartitionRecord). These cases read the run log once, so the later read is that same snapshot: the success path's matching control.
    if ($null -eq $global:cpSaved -and (Get-Command Publish-CorePartitionRecord -ea 0)) { [void](Publish-CorePartitionRecord $corePartitionRecord $corePartitionFeedSummary ([string]$cpRunLogText) ([string]$cpRunLogText) $Pub $corePartitionErrors) }
    $f = $corePartitionFeedSummary; $pf = $global:cpSaved.feed
    $out[$k] = [ordered]@{ end = $corePartitionSmokeEndMonoMs; endRead = @($corePartitionFeedEnd.monoMs, $corePartitionFeedEnd.doneMs); rows = $f.rows; watts = $f.pkgWattsMax; temp = $f.pkgTempCMax
        why = [string]$f.reasons['rows']; helperWhy = [string]$corePartitionHelperWhy; published = @($pf.windowEndMonoMs, $pf.endReadSlackMs, $pf.appLastAliveMonoMs, $pf.windowEndLagMs, $pf.endLagSlackMs) }
  } catch { $out[$k] = [ordered]@{ threw = [string]$_.Exception.Message + ' @ ' + [string]$_.InvocationInfo.PositionMessage } }
}
$out | ConvertTo-Json -Compress -Depth 5
"""


R11_CLEANUP = R11_CLEANUP.replace("__FIXTURE_ZONE_PS__", FIXTURE_ZONE_PS)


def _r11_helper_base_driver() -> str:
    """B1_DRIVER's real helper body and process double, tight poll only, reporting the helper's monoBaseMs beside the driver's own reads of the
    shared monotonic clock before the helper starts (t0) and after it exits (t1)."""
    d = B1_DRIVER
    for old, new in (("foreach ($mode in @('delayed', 'tight')) {", "foreach ($mode in @('tight')) {"),
                     ("$cpCounted = $true\n", "$cpCounted = $false\n"),  # the clock under test is the helper's real one
                     ("    $sw = [Diagnostics.Stopwatch]::StartNew()\n    $h = [Diagnostics.Process]::Start($psi)\n",
                      "    $t0 = [Diagnostics.Stopwatch]::GetTimestamp() / [double][Diagnostics.Stopwatch]::Frequency * 1000\n"
                      "    $sw = [Diagnostics.Stopwatch]::StartNew()\n    $h = [Diagnostics.Process]::Start($psi)\n"),
                     ("    $end = [DateTime]::UtcNow.Ticks\n",
                      "    $end = [DateTime]::UtcNow.Ticks\n    $t1 = [Diagnostics.Stopwatch]::GetTimestamp() / [double][Diagnostics.Stopwatch]::Frequency * 1000\n"),
                     ("    $out[$mode] = [ordered]@{ endedBy = $rec.endedBy;", "    $out[$mode] = [ordered]@{ t0 = $t0; t1 = $t1; monoBaseMs = $rec.monoBaseMs; endedBy = $rec.endedBy;")):
        if d.count(old) != 1:
            raise AssertionError(f"B1_DRIVER changed shape near {old!r}")
        d = d.replace(old, new)
    return d


R11_HELPER_BASE_DRIVER = _r11_helper_base_driver()


@requires_windows_pwsh
class CorePartitionR11Tests(unittest.TestCase):
    """r11 (sol r10 B1 = key3 r10 on d5233ef9, CP-FEED-END-ANCHOR): the feed window's end is bound independently of the job's cleanup."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="core-partition-r11-")
        cls.addClassCleanup(cls._tmp.cleanup)
        cls.tmp = Path(cls._tmp.name)
        work = cls.tmp / "cleanup"
        work.mkdir()
        script = cls.tmp / "r11-cleanup.ps1"
        script.write_text(LIFT + R11_CLEANUP, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": str(work)})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None
        # CORE-PARTITION-B1-STALL-TEST-FLAKE-1: the same driver with 600 ms of real time between its wall-clock anchor and the job's reads
        stalled = cls.tmp / "cleanup-stalled"
        stalled.mkdir()
        cls.raw_stalled = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": str(stalled), "CP_WALL_STALL_MS": "600"})
        cls.r_stalled = json.loads(cls.raw_stalled.stdout.strip().splitlines()[-1]) if cls.raw_stalled.returncode == 0 and cls.raw_stalled.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted cleanup region did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")
        for case, got in self.r.items():
            self.assertNotIn("threw", got, f"{case}: {got}")

    def test_host_time_between_the_drivers_steps_is_not_the_jobs_clock_skew(self) -> None:
        """CORE-PARTITION-B1-STALL-TEST-FLAKE-1 (CI run 40711418664, merge_group pr-708): the driver's fake monotonic clock is anchored on one
        wall read, and the job reads the wall clock again at its end stamp; real host time between the two was the job's wall/mono skew. Over
        250 ms (the control's rows sit 500 ms past the playback start, so the start bound's 2 x skew passes them) the control published
        feed-no-rows-in-window. With 600 ms injected between the anchor and the job's reads, every case must read exactly as it does unstalled,
        the control still publishing its in-window row and its published window boundary unmoved."""
        self.assertIsNotNone(self.r_stalled, f"the stalled run did not run: {self.raw_stalled.stdout[-3000:]}{self.raw_stalled.stderr[-3000:]}")
        for case, got in self.r_stalled.items():
            self.assertNotIn("threw", got, f"{case}: {got}")
        self.assertEqual(wall_stall_faults(self.tmp / "cleanup-stalled", self.r_stalled, 600), [])
        self.assertEqual(self.r_stalled, self.r, "600 ms of host time between the driver's steps changed a case's outcome")
        control = self.r_stalled["zero-delay-control"]
        self.assertEqual([control["rows"], control["watts"], control["temp"], control["why"]], [1, 99.0, 99.0, ""], control)

    def test_b1_a_stall_in_cleanup_after_the_smoke_returns_does_not_move_the_window_end(self) -> None:
        """B1 (sol r10 B1, literal): the smoke ends at 21000 and the job's affinity restore stalls 40 s (or 80 s); the 99 W / 99 C row appended
        after the run is in the end read, which completes 500 ms after the restore. On d5233ef9 the end is stamped after the restore (61000 or
        101000), the read passes the 2000 ms slack and the row is published (rows 1, 99 W, 99 C, no reason). The end is now stamped as the smoke
        call returns (21000), so the late read is feed-read-after-window. Control: no stall, the in-window row is published."""
        for case in ("restore-stall-40s", "restore-stall-80s"):
            with self.subTest(case=case):
                got = self.r[case]
                self.assertEqual([got["rows"], got["watts"], got["temp"], got["why"]], [None, None, None, "feed-read-after-window"], got)
                self.assertEqual(got["end"], 21000, f"a cleanup stall moved the window end: {got}")
        control = self.r["zero-delay-control"]
        self.assertEqual([control["rows"], control["watts"], control["temp"], control["why"]], [1, 99.0, 99.0, ""], control)
        self.assertEqual(control["end"], 21000, control)

    def test_b1_a_window_end_that_lags_the_apps_observed_exit_is_refused(self) -> None:
        """B1 (cross-check): a stall before the end stamp itself (the job resumes 40 s after the smoke returned) moves the end and the read
        together, so only independent evidence can catch it: the helper last saw the app alive at 20750, 40250 ms before that end, over the
        declared 10000 ms slack: feed-window-end-late. A record without the observed exit on the job's clock leaves the end unverifiable:
        feed-window-end-unverified. On d5233ef9 both publish the post-run row. adversary r11 (5f75e044) A1 (literal shape): the helper itself was
        descheduled after the exit and saw the app gone 40 s late, at the stalled end stamp; its last alive poll (20800) still bounds the exit,
        so the end is not bounded: the measured-app verdict refuses that gap (coverage-endpoint-gap) and the end is unverified. On 5f75e044 (the gone
        poll as the anchor) the row is published. adversary r11 (4078c9a7) A1 (literal shape): the helper recorded only a later instance reusing the
        runner's pid 5000 (started 22000, after the runner saw its app exit at 20850), alive at 60000; the verdict binds no instance
        (measured-app-not-observed), so its alive poll bounds nothing. On 4078c9a7 (the helper's pid-only app) the row is published."""
        for case, code in (("stall-before-the-end-stamp-40s", "feed-window-end-late"), ("no-observed-exit", "feed-window-end-unverified"),
                           ("helper-saw-the-exit-40s-late", "feed-window-end-unverified"), ("a-later-instance-with-the-measured-pid", "feed-window-end-unverified")):
            with self.subTest(case=case):
                got = self.r[case]
                self.assertEqual([got["rows"], got["watts"], got["temp"], got["why"]], [None, None, None, code], got)

    def test_the_feed_window_boundary_is_published(self) -> None:
        """CORE-PARTITION-FEED-WINDOW-PROVENANCE-1: core-partition.json carries the window end, the end read's slack, the app's last observed-alive
        poll, the lag between them and its slack (r10's PR body claimed the first two; d5233ef9 published neither)."""
        self.assertEqual(self.r["zero-delay-control"]["published"], [21000, 2000, 20750, 250, 10000], self.r["zero-delay-control"])
        self.assertEqual(self.r["no-observed-exit"]["published"], [21000, 2000, None, None, 10000], self.r["no-observed-exit"])

    def test_the_helper_records_its_stopwatch_origin_on_the_shared_monotonic_clock(self) -> None:
        """The real helper body (the B1 process double, a tight poll): monoBaseMs is read on the clock the job reads (Stopwatch.GetTimestamp), so
        the app's observed exit, monoBaseMs + goneMs, falls between the driver's own clock reads before the helper started and after it exited."""
        work = self.tmp / "helper-base"
        work.mkdir()
        driver = self.tmp / "helper-base.ps1"
        driver.write_text(LIFT + R11_HELPER_BASE_DRIVER, encoding="utf-8")
        proc = run_pwsh(["-File", str(driver)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": str(work)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])["tight"]
        self.assertEqual([got["endedBy"], got["exit"]], ["stop-file", 0], got)
        self.assertIsInstance(got["monoBaseMs"], (int, float), f"the helper's record carries no monotonic origin: {got}")
        self.assertLessEqual(got["t0"], got["monoBaseMs"], got)
        self.assertLessEqual(got["t0"], got["monoBaseMs"] + got["goneMs"], got)
        self.assertLessEqual(got["monoBaseMs"] + got["goneMs"], got["t1"], got)


# r13 (Dot 6452868627 = hub ruling HUB-TICK 20261027T2058Z, CP-FEED-START-ANCHOR): the same lifted cleanup region with a 90 s window whose rows
# are $c[6] idle rows (10 W / 30 C) then $c[7] playback rows (100 W / 80 C), and a run log whose measured session starts playback at monotonic
# $c[5] ($null: the log has no playback_smoke.start line; -1: the result names no resolvable log). The start mark is read at 1000.
# r13b: the session's summary is logged at 90500 with elapsed_ms = 90500 - $c[5] (the app's monotonic clock). $c[8], when set, is where the wall
# clock STAMPED the start line (adversary r13 A1: a backward step between two skew samples); $c[9] true rewrites the log after the resolver read it
# with both stamps 57000 ms earlier, same length and consistent with each other (adversary r13 A2: swap after validate).
def _r13_start_driver() -> str:
    d = R11_CLEANUP
    write_at = d.index("    [IO.File]::WriteAllText($global:cpLog, '[' + (& $S 1500)")
    write_line = d[write_at:d.index("\n", write_at) + 1]
    for old, new in (
            ("length = 34 + $row.Length", "length = 34 + $global:cpWindow.Length"),
            ("window = $row;", "window = $global:cpWindow;"),
            ("(& $W 20850)", "(& $W 90850)"),
            ("$global:cpLog = Join-Path $dir 'run.log'; $global:cpSwap = $null\n",
             "$global:cpLog = $(if ($c[5] -eq -1) { $null } else { Join-Path $dir 'run.log' }); $global:cpSwap = $null\n"
             "    $pbAt = $(if ($null -eq $c[5] -or $c[5] -eq -1) { 61000 } else { $c[5] })\n"
             "    $global:cpWindow = (@(for ($i = 0; $i -lt $c[6]; $i++) { (& $H (1500 + 1000 * $i)) + ',x,30,10,No,No' }) + @(for ($j = 0; $j -lt $c[7]; $j++) { (& $H ($pbAt + 500 + 1000 * $j)) + ',x,80,100,No,No' }) | ForEach-Object { $_ + \"`n\" }) -join ''\n"),
            (write_line,
             "    $Body = { param($ps, $pe) $(if ($null -eq $c[5]) { '' } else { '[' + (& $S $ps) + \"] [info] [0x1] playback_smoke.start session=1 position=0`n\" }) + '[' + (& $S 1600) + \"] [info] [0x1] playback_smoke.measured_session id=1`n\""
             " + $(if ($null -eq $c[5]) { '' } else { '[' + (& $S $pe) + \"] [info] [0x1] playback_smoke.summary session=1 reason=play-stop elapsed_ms=\" + (90500 - $c[5]).ToString('0.000', [Globalization.CultureInfo]::InvariantCulture) + \" presented_frames=1`n\" }) }\n"
             "    if ($null -ne $global:cpLog) {\n"
             "        [IO.File]::WriteAllText($global:cpLog, (& $Body $(if ($c.Count -gt 8 -and $null -ne $c[8]) { $c[8] } else { $c[5] }) 90500))\n"
             "        if ($c.Count -gt 9 -and $c[9]) { $global:cpSwap = & $Body ($c[5] - 57000) (90500 - 57000) }\n"
             "    }\n"),
            ("    $out[$k] = [ordered]@{ end = $corePartitionSmokeEndMonoMs;",
             "    $out[$k] = [ordered]@{ wattsMean = $f.pkgWattsMean; tempMean = $f.pkgTempCMean; start = @($pf.startGapMs, [string]$pf.startWhy, $pf.playbackSession, ($null -ne $pf.playbackStartUtcTicks)); start2 = @($pf.startStampDisagreeMs, $pf.startGapMonoMaxMs); excluded = $pf.startExcludedRows; slackPublished = $pf.Contains('startSlackMs'); publishedRows = $pf.summary.rows; errors = @($corePartitionErrors); swapped = $(if ($null -ne $global:cpLog) { [IO.File]::ReadAllText($global:cpLog) -eq $global:cpSwap } else { $false }); end = $corePartitionSmokeEndMonoMs;")):
        if d.count(old) != 1:
            raise AssertionError(f"R11_CLEANUP changed shape near {old!r}")
        d = d.replace(old, new)
    at = d.index("$cases = [ordered]@{")
    to = d.index("}\n", d.index("'a-later-instance-with-the-measured-pid'")) + 2
    return d[:at] + """$cases = [ordered]@{
    'dot-60s-idle-then-30s-playback' = @(91000, 0, 90900, 90750, 2000, 61000, 60, 30)
    'playback-within-slack-control' = @(91000, 0, 90900, 90750, 2000, 4000, 3, 87)
    'real-shape-first-line-to-start-23600' = @(91000, 0, 90900, 90750, 2000, 24600, 23, 66)
    'no-playback-start-line' = @(91000, 0, 90900, 90750, 2000, $null, 60, 30)
    'no-run-log' = @(91000, 0, 90900, 90750, 2000, -1, 60, 30)
    'adversary-r13-a1-utc-step-at-the-start-line' = @(91000, 0, 90900, 90750, 2000, 61000, 60, 30, 4000)
    'adversary-r13-a2-swap-after-validate' = @(91000, 0, 90900, 90750, 2000, 61000, 60, 30, $null, $true)
}
""" + d[to:]


R13_START_DRIVER = _r13_start_driver()

R13_PURE = r"""
__FIXTURE_ZONE_PS__
$L = [DateTime]::new(2026, 10, 27, 21, 0, 0, [DateTimeKind]::Utc)
function Ln([double]$AfterMs, [string]$Msg) { '[' + $L.AddMilliseconds($AfterMs).ToString('yyyy-MM-ddTHH:mm:ss.fffZ') + '] [info] [0x1a2b] ' + $Msg }
function Pick($v) { @([string]$v.why, $v.gapMs, $v.session) }
# r13b (A1): a session's summary line, stamped $At ms after L, carrying the app's monotonic elapsed_ms
function Sm([double]$At, [string]$Elapsed, [int]$Sid = 1) { Ln $At ('playback_smoke.summary session=' + $Sid + ' reason=play-stop elapsed_ms=' + $Elapsed + ' presented_frames=1') }
function Pick2($v) { @([string]$v.why, $v.gapMs, $v.stampDisagreeMs, $v.gapMonoMaxMs) }
$m1 = (Ln 9000 'playback_smoke.start session=1 position=0') + "`n" + (Ln 9100 'playback_smoke.measured_session id=1') + "`n" + (Sm 39000 '30000.000')
$r = [ordered]@{}
$r.withinSlackNoSkew = Pick (Get-CorePartitionPlaybackStart $m1 $L.Ticks 1000 1000 0 41000)
$r.skewCountsAgainstTheBound = Pick (Get-CorePartitionPlaybackStart $m1 $L.Ticks 1000 1000 1500 41000)
$r.startMarkReadBeforeTheLaunch = Pick (Get-CorePartitionPlaybackStart $m1 $L.Ticks 2500 1000 0 42500)
$r.beforeTheWindow = Pick (Get-CorePartitionPlaybackStart ((Ln -5000 'playback_smoke.start session=1 position=0') + "`n" + (Ln 100 'playback_smoke.measured_session id=1') + "`n" + (Sm 25000 '30000.000')) $L.Ticks 1000 1000 100 41000)
$r.warmupSessionIgnored = Pick (Get-CorePartitionPlaybackStart (@((Ln 1000 'playback_smoke.start session=1 position=0'), (Sm 29000 '28000.000' 1), (Ln 30000 'playback_smoke.start session=2 position=0'), (Ln 30100 'playback_smoke.measured_session id=2'), (Sm 60000 '30000.000' 2)) -join "`n") $L.Ticks 1000 1000 0 62000)
$r.sessionPrefixIsNotTheSession = Pick (Get-CorePartitionPlaybackStart (@((Ln 1000 'playback_smoke.start session=12 position=0'), (Ln 1100 'playback_smoke.measured_session id=1'), (Sm 31000 '30000.000')) -join "`r`n") $L.Ticks 1000 1000 0 41000)
$r.summaryFallback = Pick (Get-CorePartitionPlaybackStart (@((Ln 2000 'playback_smoke.start session=3 position=0'), (Sm 40000 '38000.000' 3)) -join "`n") $L.Ticks 1000 1000 0 42000)
$r.unknownSkew = Pick (Get-CorePartitionPlaybackStart $m1 $L.Ticks 1000 1000 $null 41000)
$r.noSinkStamp = Pick (Get-CorePartitionPlaybackStart "playback_smoke.start session=1 position=0`nplayback_smoke.measured_session id=1" $L.Ticks 1000 1000 0 41000)
$r.unparseableStamp = Pick (Get-CorePartitionPlaybackStart "[not-a-time] [info] [0x1] playback_smoke.start session=1 position=0`nplayback_smoke.measured_session id=1" $L.Ticks 1000 1000 0 41000)
$r.noSession = Pick (Get-CorePartitionPlaybackStart (Ln 1000 'playback_smoke.start session=1 position=0') $L.Ticks 1000 1000 0 41000)
$r.emptyLog = Pick (Get-CorePartitionPlaybackStart '' $L.Ticks 1000 1000 0 41000)
# HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r5 (Grok G5 sibling, r4 adversary pass 10 A1): a marker inside another record's text never selects the session
$r.embeddedMeasuredMarkerIsNotTheSession = Pick (Get-CorePartitionPlaybackStart (@((Ln 500 'interaction_trace event=automation.start note=playback_smoke.measured_session id=9'), (Ln 1000 'playback_smoke.start session=1 position=0'), (Ln 1100 'playback_smoke.measured_session id=1'), (Sm 31000 '30000.000')) -join "`n") $L.Ticks 1000 1000 0 41000)
$r.embeddedSummaryMarkerIsNotTheSession = Pick (Get-CorePartitionPlaybackStart (@((Ln 500 'interaction_trace event=automation.start note=playback_smoke.summary session=9 reason=x'), (Ln 2000 'playback_smoke.start session=3 position=0'), (Sm 40000 '38000.000' 3)) -join "`n") $L.Ticks 1000 1000 0 42000)
# HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r10 (sol r9 B1 class sweep, the job's :5043/:5044): a malformed id is no session, never its numeric
# prefix (before r10 id=1x anchored session 1 although a valid id=2 followed); the summary fallback reads the whole token the same way
$r.malformedMeasuredIdIsNoSession = @(foreach ($t in @('1x', '1.5', '1/old', '', '-1')) { ,(Pick (Get-CorePartitionPlaybackStart (@((Ln 1000 'playback_smoke.start session=1 position=0'), (Ln 1100 ('playback_smoke.measured_session id=' + $t)), (Sm 31000 '30000.000'), (Ln 31500 'playback_smoke.start session=2 position=0'), (Ln 31600 'playback_smoke.measured_session id=2'), (Sm 33000 '1000.000' 2)) -join "`n") $L.Ticks 1000 1000 0 41000)) })
# r11 (r10 adversary A1 sibling, the job's :5051/:5052): a first record that starts the marker (or the summary) but is not read whole as id=<n>
# (session=<n>) is no session; on 205a5b6c it was skipped and the later session 2 anchored
$r.r11IncompleteMarkerIsNoSession = @(foreach ($t in @('playback_smoke.measured_session', 'playback_smoke.measured_session id', 'playback_smoke.measured_session  id=1', 'playback_smoke.measured_session ID=1', 'playback_smoke.measured_session id=1 id=2')) { ,(Pick (Get-CorePartitionPlaybackStart (@((Ln 1000 'playback_smoke.start session=1 position=0'), (Ln 1100 $t), (Sm 31000 '30000.000'), (Ln 31500 'playback_smoke.start session=2 position=0'), (Ln 31600 'playback_smoke.measured_session id=2'), (Sm 33000 '1000.000' 2)) -join "`n") $L.Ticks 1000 1000 0 41000)) })
$r.r11IncompleteSummaryIsNoSession = @(foreach ($t in @('playback_smoke.summary', 'playback_smoke.summary session', 'playback_smoke.summary reason=play-stop session=3')) { ,(Pick (Get-CorePartitionPlaybackStart (@((Ln 2000 'playback_smoke.start session=3 position=0'), (Ln 30000 $t), (Ln 31500 'playback_smoke.start session=4 position=0'), (Sm 40000 '8000.000' 4)) -join "`n") $L.Ticks 1000 1000 0 42000)) })
$r.malformedSummarySessionIsNoSession = @(foreach ($t in @('3x', '3.5', '3/old', '', '-3')) { ,(Pick (Get-CorePartitionPlaybackStart (@((Ln 2000 'playback_smoke.start session=3 position=0'), (Ln 40000 ('playback_smoke.summary session=' + $t + ' reason=play-stop elapsed_ms=38000.000 presented_frames=1'))) -join "`n") $L.Ticks 1000 1000 0 42000)) })
# r13b (adversary r13 028f4619 A1): the stamp is trusted only when the app's monotonic elapsed_ms agrees with it, and the stamped gap is under the
# job's monotonic ceiling. The adversary's input: playback really starts at L+60000 (mono 61000); a backward step between two polls stamps it L+3000.
$a1 = @((Ln 3000 'playback_smoke.start session=1 position=0 worker_threads=8'), (Ln 3010 'playback_smoke.measured_session id=1'), (Sm 89500 '29500.000')) -join "`n"
$r.a1StepAtTheStartLine = Pick2 (Get-CorePartitionPlaybackStart $a1 $L.Ticks 1000 1000 0 91000)
$r.a1StepAtTheSummaryLine = Pick2 (Get-CorePartitionPlaybackStart (@((Ln 9000 'playback_smoke.start session=1 position=0'), (Ln 9100 'playback_smoke.measured_session id=1'), (Sm 20000 '30000.000')) -join "`n") $L.Ticks 1000 1000 0 41000)
$r.a1NoSummary = Pick2 (Get-CorePartitionPlaybackStart ((Ln 9000 'playback_smoke.start session=1 position=0') + "`n" + (Ln 9100 'playback_smoke.measured_session id=1')) $L.Ticks 1000 1000 0 41000)
$r.a1SummaryWithoutElapsed = Pick2 (Get-CorePartitionPlaybackStart ((Ln 9000 'playback_smoke.start session=1 position=0') + "`n" + (Ln 9100 'playback_smoke.measured_session id=1') + "`n" + (Ln 39000 'playback_smoke.summary session=1 reason=play-stop paced_elapsed_ms=30000.000')) $L.Ticks 1000 1000 0 41000)
$r.a1AnotherSessionsSummary = Pick2 (Get-CorePartitionPlaybackStart ((Ln 9000 'playback_smoke.start session=1 position=0') + "`n" + (Ln 9100 'playback_smoke.measured_session id=1') + "`n" + (Sm 39000 '30000.000' 2)) $L.Ticks 1000 1000 0 41000)
$r.a1WithinTolerance = Pick2 (Get-CorePartitionPlaybackStart ((Ln 9000 'playback_smoke.start session=1 position=0') + "`n" + (Ln 9100 'playback_smoke.measured_session id=1') + "`n" + (Sm 39000 '30200.000')) $L.Ticks 1000 1000 0 41000)
$r.a1PastTolerance = Pick2 (Get-CorePartitionPlaybackStart ((Ln 9000 'playback_smoke.start session=1 position=0') + "`n" + (Ln 9100 'playback_smoke.measured_session id=1') + "`n" + (Sm 39000 '30300.000')) $L.Ticks 1000 1000 0 41000)
$r.a1SkewWidensTolerance = Pick2 (Get-CorePartitionPlaybackStart ((Ln 9000 'playback_smoke.start session=1 position=0') + "`n" + (Ln 9100 'playback_smoke.measured_session id=1') + "`n" + (Sm 39000 '30300.000')) $L.Ticks 1000 1000 100 41000)
$r.a1NoWindowEnd = Pick2 (Get-CorePartitionPlaybackStart $m1 $L.Ticks 1000 1000 0 $null)
$r.a1StampPastTheMonotonicCeiling = Pick2 (Get-CorePartitionPlaybackStart $m1 $L.Ticks 1000 1000 0 35000)
$r.a1Consistent = Pick2 (Get-CorePartitionPlaybackStart $m1 $L.Ticks 1000 1000 0 41000)
# adversary r13b (82510ec1) A1, its exact input: a -60000 ms excursion covers BOTH stamps (start T+3000, summary T+23000, elapsed_ms 20000, so
# they agree); launch mono 100000, start mark 99990, the smoke returned at mono 185000. The ceiling (65010 ms) is past slack + teardown (30000).
$a1b = @((Ln 3000 'playback_smoke.start session=1 position=0'), (Ln 3010 'playback_smoke.measured_session id=1'), (Sm 23000 '20000.000')) -join "`n"
$r.a1bExcursionCoversBothStamps = Pick2 (Get-CorePartitionPlaybackStart $a1b $L.Ticks 100000 99990 0 185000)
$r.a1bNamedTeardownSlack = Pick2 (Get-CorePartitionPlaybackStart $a1b $L.Ticks 100000 99990 0 185000 250 70000)
# r13c (HUB RULING 20261028T0021Z, rule (a)): the real venue shape, playback 23600 ms after the start mark (the app's first log line to
# playback_smoke.start, 23.6 s in 95ccf29f), and the start anchor the window opens at (startMonoMs, on the job's clock)
$real = @((Ln 23600 'playback_smoke.start session=1 position=0'), (Ln 23610 'playback_smoke.measured_session id=1'), (Sm 53600 '30000.000')) -join "`n"
$rs = Get-CorePartitionPlaybackStart $real $L.Ticks 1000 1000 0 64000
$r.realShape = @([string]$rs.why, $rs.gapMs, $rs.gapMonoMaxMs, $rs.startMonoMs, $rs.Contains('slackMs'))
# r13c: a stamp-consistent start whose clock-proof ceiling exceeds the stamped gap by more than the teardown slack (an unsampled excursion over
# both stamps) is still unverified; within it, the start is trusted however late it is
$r.ceilingOverGapPastTeardown = Pick2 (Get-CorePartitionPlaybackStart $real $L.Ticks 1000 1000 0 86000)
$r.ceilingOverGapWithinTeardown = Pick2 (Get-CorePartitionPlaybackStart $real $L.Ticks 1000 1000 0 74000)
# r13c: Select-CorePartitionFeedRowsFromStart, pure. A row's HWiNFO stamp (local d.M.yyyy,H:mm:ss[.fff]) is placed on the job's monotonic clock at
# the measured launch's clock pair (launch UTC $L, mono 1000), as the playback start is; a row counts only at or after the anchor plus the skew
function Hw([double]$Mono) { Format-CpFixtureStamp $L.AddMilliseconds($Mono - 1000) }
$anchor = @{ startMonoMs = 24600.0; launchUtcTicks = $L.Ticks; launchMonoMs = 1000.0; skewMs = 0.0 }
$rows = @('Date,Time,Total CPU Usage [%],CPU Package [C],CPU Package Power [W],Core Thermal Throttling (avg) [Yes/No],Package/Ring Thermal Throttling [Yes/No]', ((Hw 24000) + ',5,30,10,No,No'), ((Hw 24600) + ',5,80,100,No,No'), ((Hw 25600) + ',5,81,101,No,No'), '')
function PickSel($v) { @([string]$v.why, $v.excluded, @($v.lines).Count) }
$r.selAtAndAfter = PickSel (Select-CorePartitionFeedRowsFromStart $rows $anchor 26000)
$sk = $anchor.Clone(); $sk.skewMs = 400.0
# adversary r13c (a8c04609) A2, its shape: skew 1000; the start stamp reads 1000 ms early (anchor 59000 for a real 60000) and a startup row
# sampled at 59500 is stamped 1000 ms late (60500): one skew of margin (60000) keeps it, twice the skew (61000) excludes it
$a2 = @{ startMonoMs = 59000.0; launchUtcTicks = $L.Ticks; launchMonoMs = 1000.0; skewMs = 1000.0 }
$r.selA2TwoStampsTwiceTheSkew = PickSel (Select-CorePartitionFeedRowsFromStart @(((Hw 60500) + ',5,30,10,No,No'), ((Hw 61000) + ',5,80,100,No,No')) $a2 82000)
# adversary r13c (b252e9a4) A1, on a 1 Hz feed: a +50000 ms excursion between two helper polls stamps the startup row sampled at 11500 as 61500,
# inside playback (anchor 61000); the next startup row (12500) is stamped earlier than it, so the order break refuses the window
$a1c = @{ startMonoMs = 61000.0; launchUtcTicks = $L.Ticks; launchMonoMs = 1000.0; skewMs = 0.0 }
$r.selA1cExcursionBreaksTheOrder = PickSel (Select-CorePartitionFeedRowsFromStart @(((Hw 10500) + ',5,30,10,No,No'), ((Hw 61500) + ',5,30,10,No,No'), ((Hw 12500) + ',5,30,10,No,No'), ((Hw 62000) + ',5,80,100,No,No')) $a1c 92000)
$r.selA1cInOrderControl = PickSel (Select-CorePartitionFeedRowsFromStart @(((Hw 10500) + ',5,30,10,No,No'), ((Hw 11500) + ',5,30,10,No,No'), ((Hw 12500) + ',5,30,10,No,No'), ((Hw 62000) + ',5,80,100,No,No')) $a1c 92000)
$r.selSkewExcludesTheBoundaryRow = PickSel (Select-CorePartitionFeedRowsFromStart $rows $sk 26000)
$r.selSecondsOnly = PickSel (Select-CorePartitionFeedRowsFromStart @((((Format-CpFixtureStamp $L.AddSeconds(-60)) -replace '\.\d{3}$', '') + ',5,30,10,No,No'), (((Format-CpFixtureStamp $L.AddSeconds(60)) -replace '\.\d{3}$', '') + ',5,80,100,No,No')) $anchor 62000)
$r.selUnparseableStamp = PickSel (Select-CorePartitionFeedRowsFromStart @('10/24/2026,08:00:02,5,80,100,No,No') $anchor 26000)
$r.selRowFromTheFuture = PickSel (Select-CorePartitionFeedRowsFromStart @(((Hw 24600) + ',5,80,100,No,No'), ((Hw 40000) + ',5,80,100,No,No')) $anchor 26000)
$r.selNoAnchor = PickSel (Select-CorePartitionFeedRowsFromStart $rows $null 26000)
$r.selNoReadEnd = PickSel (Select-CorePartitionFeedRowsFromStart $rows $anchor $null)
# adversary r13d (73da8085) A1, its exact input: Central time, launch 2026-11-01T07:04:30Z (mono 1000), playback start 07:05:00Z (mono 31000), skew 0,
# read done 62600. The row stamped 1:05:01 local was sampled at 06:05:01Z in the first of the two 1 o'clock hours, but the stamp also names
# 07:05:01Z in the second; on 73da8085 the zone's standard-time reading kept it as a playback row (rows 1, 10 W / 30 C). A stamp the zone marks
# ambiguous (fall back) or invalid (spring forward) is refused feed-row-stamp-ambiguous; the same row in a zone without DST is kept (control)
$cst = [TimeZoneInfo]::FindSystemTimeZoneById('Central Standard Time')
$dstL = [DateTime]::new(2026, 11, 1, 7, 4, 30, [DateTimeKind]::Utc)
$dstA = @{ startMonoMs = 31000.0; launchUtcTicks = $dstL.Ticks; launchMonoMs = 1000.0; skewMs = 0.0 }
$r.selA1dRepeatedHourRow = PickSel (Select-CorePartitionFeedRowsFromStart @('1.11.2026,1:05:01.000,5,30,10,No,No') $dstA 62600 1000 $cst)
$r.selA1dSpringForwardGapRow = PickSel (Select-CorePartitionFeedRowsFromStart @('8.3.2026,2:30:00.000,5,30,10,No,No') $dstA 62600 1000 $cst)
$r.selA1dUnambiguousControl = PickSel (Select-CorePartitionFeedRowsFromStart @('1.11.2026,7:05:01.000,5,30,10,No,No') $dstA 62600 1000 ([TimeZoneInfo]::Utc))
$feed =[ordered]@{ rows = 3; pkgWattsMean = 40.0; pkgWattsMax = 100.0; pkgTempCMean = 46.67; pkgTempCMax = 80.0; pkgThrottledRows = 0; pkgTempCAtStart = 30.0; reasons = [ordered]@{ pkgThrottledRows = 'feed-unparseable' } }
$late = Get-CorePartitionStartBoundFeed $feed @{ why = 'feed-window-start-unverified' }
$r.bound = @($late.rows, $late.pkgWattsMean, $late.pkgTempCMean, $late.pkgTempCAtStart, $late.reasons['rows'], $late.reasons['pkgTempCMean'], $late.reasons['pkgThrottledRows'], $late.reasons.Contains('pkgTempCAtStart'))
$r.boundTwice = @((Get-CorePartitionStartBoundFeed $late @{ why = 'feed-window-start-unverified' }).reasons['rows'])
$r.missingVerdict = @((Get-CorePartitionStartBoundFeed $feed $null).reasons['pkgWattsMean'])
$ok = Get-CorePartitionStartBoundFeed $feed @{ why = $null }
$r.passThrough = @($ok.rows, $ok.pkgWattsMean, $ok.reasons.Contains('rows'))
$r | ConvertTo-Json -Compress -Depth 5
"""
R13_PURE = R13_PURE.replace("__FIXTURE_ZONE_PS__", FIXTURE_ZONE_PS)


# r13c (hosted CI run 40605556724, windows shard 4/8): the feed readers' monoMs is the Stopwatch read taken BEFORE the read, so it can never be
# later than a clock read taken after the reader returns. 52282f47 rounds it to the nearest ms, up to 0.5 ms into the future; the measured
# launch's mono read right after the start mark then sits before it, and Get-CorePartitionPlaybackStart refuses ($LaunchMonoMs < $StartMarkMonoMs).
R13C_MONO_READ = r"""
$f = Join-Path $env:CP_DIR 'feed.csv'
[IO.File]::WriteAllText($f, "26.10.2026,12:00:00,x,30,10,No,No`n")
$n = 400; $markLate = 0; $sinceLate = 0
for ($i = 0; $i -lt $n; $i++) {
    $m = Read-CorePartitionFeedMark $f; $after = Get-CorePartitionMonoMs
    if ($m.monoMs -gt $after) { $markLate++ }
    $e = Read-CorePartitionFeedSince $f 0 ''; $after2 = Get-CorePartitionMonoMs
    if ($e.monoMs -gt $after2) { $sinceLate++ }
}
[ordered]@{ n = $n; markLate = $markLate; sinceLate = $sinceLate } | ConvertTo-Json -Compress
"""


@requires_windows_pwsh
class CorePartitionR13cMonoStampTests(unittest.TestCase):
    """r13c (Item 3): the red hosted shard 4/8 was this diff's own race, not a flake."""

    def test_r13c_a_feed_reads_monotonic_stamp_is_never_later_than_the_next_clock_read(self) -> None:
        """Run 40605556724 job 122544486886: the marker suite's good mode published feed-window-start-unverified on the hosted runner (errors
        empty). Read-CorePartitionFeedMark stamped monoMs with [int64] (round to nearest), so on a fast read the start mark landed up to 0.5 ms
        after the measured launch's mono read that follows it. 400 reads each: no reader's monoMs is ever past a clock read taken after it
        returns. RED on 52282f47."""
        with tempfile.TemporaryDirectory(prefix="core-partition-r13c-mono-") as tmp:
            script = Path(tmp) / "mono.ps1"
            script.write_text(LIFT + R13C_MONO_READ, encoding="utf-8")
            proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": tmp})
            self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
            got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual([got["markLate"], got["sinceLate"]], [0, 0], got)


# fixture-clock-DST (sol r1 B1, PR 783): the success fixture's own row, at a launch in the repeated local hour, through the job's real selector.
# 'old' is the stamp b8d9522a wrote under Central time (the host zone, ToLocalTime): the selector refuses it. 'new' is the fixture's stamp: the
# selector, with its -Zone pinned by the fixture as in every driver, keeps the row.
FIXTURE_DST_UNIT = r"""
$cst = [TimeZoneInfo]::FindSystemTimeZoneById('Central Standard Time')
__FIXTURE_ZONE_PS__
$L = [DateTime]::new(2026, 11, 1, 6, 30, 0, [DateTimeKind]::Utc)
$anchor = @{ startMonoMs = 1100.0; launchUtcTicks = $L.Ticks; launchMonoMs = 1000.0; skewMs = 0.0 }
$at = $L.AddMilliseconds(400)
$old = [TimeZoneInfo]::ConvertTimeFromUtc($at, $cst).ToString('d.M.yyyy,H:mm:ss.fff', [Globalization.CultureInfo]::InvariantCulture)
$new = Format-CpFixtureStamp $at
function PickSel($v) { @([string]$v.why, @($v.lines).Count) }
$r = [ordered]@{
    oldStamp = $old; newStamp = $new
    oldInCentral = PickSel (Select-CorePartitionFeedRowsFromStart @($old + ',x,70.0,45.0,No,No') $anchor 3000 1000 $cst)
    newInCentral = PickSel (Select-CorePartitionFeedRowsFromStart @($new + ',x,70.0,45.0,No,No') $anchor 3000 1000 $cst)
    newPinned = PickSel (Select-CorePartitionFeedRowsFromStart @($new + ',x,70.0,45.0,No,No') $anchor 3000)
    pinnedZoneId = [string]$cpFixtureZone.Id
}
$r | ConvertTo-Json -Compress -Depth 4
""".replace("__FIXTURE_ZONE_PS__", FIXTURE_ZONE_PS)


@requires_windows_pwsh
class CorePartitionFixtureClockDstTests(unittest.TestCase):
    """fixture-clock-DST (sol r1 B1 on b8d9522a, PR 783): the feed fixtures name their stamps in a zone they pin, never in the host's."""

    def test_the_success_fixtures_row_in_the_repeated_local_hour_is_kept_by_the_real_selector(self) -> None:
        """Sol's instant: launch 2026-11-01T06:30:00Z, row 400 ms later. Stamped in Central it reads 1:30:00.400 twice, and the real selector
        refuses it (feed-row-stamp-ambiguous, zero rows: the case sol reproduced); the fixture's own stamp, read in the zone the fixture pins,
        names one instant and the row is kept, however the host zone and date fall."""
        with tempfile.TemporaryDirectory(prefix="core-partition-fixture-dst-") as tmp:
            script = Path(tmp) / "dst.ps1"
            script.write_text(LIFT + FIXTURE_DST_UNIT, encoding="utf-8")
            proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": tmp})
            self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
            got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(got["oldStamp"], "1.11.2026,1:30:00.400", got)
        self.assertEqual(got["oldInCentral"], ["feed-row-stamp-ambiguous", 0], got)
        self.assertEqual(got["newStamp"], "1.11.2026,1:30:00.400", got)
        self.assertEqual(got["newInCentral"], ["feed-row-stamp-ambiguous", 0], got)
        self.assertEqual(got["pinnedZoneId"], "cp-fixture-m0500", got)
        self.assertEqual(got["newPinned"], ["", 1], got)

    def test_no_feed_fixture_stamps_in_the_hosts_zone(self) -> None:
        """The class: every PowerShell snippet constant in this file that touches a feed (derived, never listed: any upper-case str module
        constant that names a feed file, the feed env var, the feed selector or a feed stamp) is free of ToLocalTime(, and every one that
        BUILDS a stamp (the d.M.yyyy format or the pinned helper) uses the pinned-zone stamp and pins the selector's zone. ToLocalTime() in
        one of them brings the repeated-hour failure back for that snippet. No snippet is exempt: the stamp builders Hw and selSecondsOnly
        (R13_PURE) were the two the first three-driver guard missed (Grok G2 on aed96266)."""
        touches_feed = re.compile(r"corePartitionFeedPath|feed\.csv|HEAVY_SLOT_FEED|Select-CorePartitionFeedRowsFromStart|d\.M\.yyyy|Format-CpFixtureStamp")
        builds_stamp = re.compile(r"d\.M\.yyyy|Format-CpFixtureStamp")
        snippets = {n: v for n, v in globals().items() if n.isupper() and isinstance(v, str) and touches_feed.search(v)}
        stampers = {n for n, v in snippets.items() if builds_stamp.search(v)}
        # the derived sets can never shrink below what the narrower guard named (a refactor that stops matching would otherwise pass vacuously)
        self.assertLessEqual({"MARKER_DRIVER", "TERMINAL_CHILD_SETUP", "R11_CLEANUP", "R13_PURE", "R13_START_DRIVER"}, stampers)
        self.assertLessEqual(stampers, set(snippets))
        for name, text in snippets.items():
            # PowerShell is case-insensitive: .tolocaltime() is the same call (adversary A1 on 476fefe1)
            self.assertIsNone(re.search(r"(?i)tolocaltime", text), f"{name} builds a feed stamp in the host zone (ToLocalTime)")
            self.assertNotIn("__FIXTURE_ZONE_PS__", text, name)
        for name in sorted(stampers):
            text = snippets[name]
            self.assertIn("Format-CpFixtureStamp", text, name)
            self.assertIn("function Select-CorePartitionFeedRowsFromStart(", text, name)


# CORE-PARTITION-PKG-FEED-ROW-STAMP-1: REAL adapter bytes. Every Bachelor core-partition leg since r13c published its package fields null with
# feed-row-stamp-unparseable (M16-1457 drift r3-r5, 2026-11-22..24; BACHELOR-CORE-PARTITION-AB-1 legs 1981a61d and b08fc977, 2026-12-03). The
# fixture is 135 consecutive rows, byte for byte, of the same adapter's live feed (C:\temp\hwinfo-log-adapter.csv on the fleet host PC-MINI3, offsets
# 36348733..36354728 read 2026-12-03T09:07Z, plus that file's header line); the adapter writes the Time column with minutes and seconds NOT zero-padded
# ('3.12.2026,3:4:45.000', '3:5:1.000'). The stamps are that host's local time, Central, so the selector's zone is pinned to it.
FEED_REAL_FIXTURE = ROOT / "tools" / "repo_hygiene" / "fixtures" / "core-partition-feed" / "hwinfo-log-adapter-real-rows.csv"
FEED_REAL_ROWS_UNIT = r"""
$global:cpCst = [TimeZoneInfo]::FindSystemTimeZoneById('Central Standard Time')
if ($null -eq $global:cpRealSelReal) { $global:cpRealSelReal = ${function:Select-CorePartitionFeedRowsFromStart} }
function Select-CorePartitionFeedRowsFromStart([string[]]$Lines, $Anchor, $ReadDoneMs, [double]$StampResolutionMs = 1000, $Zone = $null) { & $global:cpRealSelReal $Lines $Anchor $ReadDoneMs $StampResolutionMs $global:cpCst }
$text = [IO.File]::ReadAllText($env:CP_FEED_FIXTURE)
# the bytes after the header line: what the job's end read returns (its window starts at a row boundary after the header)
$window = $text.Substring($text.IndexOf("`n") + 1)
# launch 09:02:30Z = 3:02:30 local, 7 s before the first row (3:2:37); the last row (3:7:6) is 276 s after the launch, mono 277000
$L = [DateTime]::new(2026, 12, 3, 9, 2, 30, [DateTimeKind]::Utc)
$anchor = @{ startMonoMs = 1000.0; launchUtcTicks = $L.Ticks; launchMonoMs = 1000.0; skewMs = 0.0 }
function PickSel($v) { @([string]$v.why, $v.excluded, @($v.lines).Count) }
$r = [ordered]@{}
$r.selected = PickSel (Select-CorePartitionFeedRowsFromStart (Split-CorePartitionFeedLines $window) $anchor 280000)
# a playback start 100 s after the launch: the rows before it are excluded, the rest kept
$late = $anchor.Clone(); $late.startMonoMs = 101000.0
$r.selectedFromLateStart = PickSel (Select-CorePartitionFeedRowsFromStart (Split-CorePartitionFeedLines $window) $late 280000)
$start = @{ exists = $true; length = 1000; created = 7; fileId = 'f1'; monoMs = 500; doneMs = 600; shortRead = $false; before = '' }
$end = @{ exists = $true; length = 1000 + $window.Length; created = 7; fileId = 'f1'; monoMs = 279000; doneMs = 280000; window = $window; windowStartsMidRow = $false; replaced = $false; truncated = $false; shortRead = $false }
$s = Get-CorePartitionFeedSummary $start $end 600 $null 279500 2000 279000 10000 $anchor
$r.summary = @($s.rows, $s.pkgWattsMean, $s.pkgWattsMax, $s.pkgTempCMean, $s.pkgTempCMax, $s.pkgThrottledRows, [string]$s.reasons['pkgWattsMean'])
# fail-closed: a stamp that still does not read (no seconds; minute 61; a US date) refuses the window, never a guessed time
$first = ($window -split "`r?`n")[0]
$r.noSeconds = PickSel (Select-CorePartitionFeedRowsFromStart @(($first -replace '^([^,]+),3:2:37\.000', '$1,3:2:.000')) $anchor 280000)
$r.minute61 = PickSel (Select-CorePartitionFeedRowsFromStart @(($first -replace '^([^,]+),3:2:37\.000', '$1,3:61:5.000')) $anchor 280000)
$r.usDate = PickSel (Select-CorePartitionFeedRowsFromStart @(($first -replace '^3\.12\.2026', '12/3/2026')) $anchor 280000)
$r | ConvertTo-Json -Compress -Depth 5
"""


@requires_windows_pwsh
class CorePartitionFeedRealRowStampTests(unittest.TestCase):
    """CORE-PARTITION-PKG-FEED-ROW-STAMP-1: the real adapter rows, through the job's own selector and feed summary."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="core-partition-feed-real-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "feed-real.ps1"
        script.write_text(LIFT + FEED_REAL_ROWS_UNIT, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_FEED_FIXTURE": str(FEED_REAL_FIXTURE)})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None
        # the expected values, read from the fixture here and never by the code under test
        rows = [ln.split(",") for ln in FEED_REAL_FIXTURE.read_text(encoding="ascii").splitlines()[1:] if ln]
        cls.rows = rows
        cls.watts = [float(c[4]) for c in rows]
        cls.temps = [float(c[3]) for c in rows]
        cls.throttled = sum(1 for c in rows if c[5].strip() == "Yes" or c[6].strip() == "Yes")

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_the_fixture_is_the_real_unpadded_shape(self) -> None:
        """Guards the fixture itself: 135 rows, every one with a single-digit minute, some with a single-digit second, CRLF or LF only."""
        self.assertEqual(len(self.rows), 135)
        self.assertTrue(all(re.fullmatch(r"\d{1,2}:\d:\d{1,2}\.\d{3}", c[1]) for c in self.rows), "a row lost the adapter's unpadded minute")
        self.assertTrue(any(re.fullmatch(r"\d{1,2}:\d{1,2}:\d\.\d{3}", c[1]) for c in self.rows), "no row with an unpadded second")

    def test_real_adapter_rows_are_selected_not_refused(self) -> None:
        """RED on 858a33ee: the first row (3:2:37.000) does not match H:mm:ss, so the whole window is feed-row-stamp-unparseable."""
        self.assertEqual(self.r["selected"], ["", 0, 135], self.r)
        why, excluded, kept = self.r["selectedFromLateStart"]
        self.assertEqual(why, "", self.r)
        self.assertEqual(excluded + kept, 135, self.r)
        self.assertGreater(excluded, 0, self.r)
        self.assertGreater(kept, 0, self.r)

    def test_real_adapter_rows_publish_the_package_fields(self) -> None:
        """RED on 858a33ee: pkgWattsMean/Max, pkgTempCMean/Max and pkgThrottledRows null with feed-row-stamp-unparseable."""
        rows, wmean, wmax, tmean, tmax, thr, why = self.r["summary"]
        self.assertEqual(why, "", self.r)
        self.assertEqual(rows, 135, self.r)
        self.assertAlmostEqual(wmean, round(sum(self.watts) / len(self.watts), 2), places=2)
        self.assertEqual(wmax, max(self.watts))
        self.assertAlmostEqual(tmean, round(sum(self.temps) / len(self.temps), 2), places=2)
        self.assertEqual(tmax, max(self.temps))
        self.assertEqual(thr, self.throttled)

    def test_a_stamp_that_still_does_not_read_is_refused(self) -> None:
        """Fail-closed stays: no seconds, minute 61 and a US-ordered date are each feed-row-stamp-unparseable with no row kept."""
        for case in ("noSeconds", "minute61", "usDate"):
            with self.subTest(case=case):
                self.assertEqual(self.r[case], ["feed-row-stamp-unparseable", None, 0], self.r)


@requires_windows_pwsh
class CorePartitionR13StartTests(unittest.TestCase):
    """r13 (Dot 6452868627, CP-FEED-START-ANCHOR): the feed window's start is bound to the measured session's playback start, or refused typed."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="core-partition-r13-")
        cls.addClassCleanup(cls._tmp.cleanup)
        cls.tmp = Path(cls._tmp.name)
        work = cls.tmp / "cleanup"
        work.mkdir()
        script = cls.tmp / "r13-cleanup.ps1"
        script.write_text(LIFT + R13_START_DRIVER, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": str(work)})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None
        # CORE-PARTITION-R13C-ROW-COUNT-FLAKE-1: the same driver with 600 ms of real time between its wall-clock anchor and the job's reads
        stalled = cls.tmp / "cleanup-stalled"
        stalled.mkdir()
        cls.raw_stalled = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": str(stalled), "CP_WALL_STALL_MS": "600"})
        cls.r_stalled = json.loads(cls.raw_stalled.stdout.strip().splitlines()[-1]) if cls.raw_stalled.returncode == 0 and cls.raw_stalled.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted cleanup region did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")
        for case, got in self.r.items():
            self.assertNotIn("threw", got, f"{case}: {got}")

    def test_host_time_between_the_drivers_steps_does_not_move_the_start_bound(self) -> None:
        """CORE-PARTITION-R13C-ROW-COUNT-FLAKE-1 (hosted run 40807694575, PR 709 shard 4/8: 29 != 30 and 65 != 66 rows): the same driver
        anchor as the r11 cases, so the same mechanism. The playback rows sit 500 ms past the playback start and the start bound is the start
        plus twice the job's wall/mono skew, so real host time between the driver's anchor and the job's wall read (over 250 ms) dropped the
        first playback row. With 600 ms injected between them, the dot counterexample and the real venue shape still publish 30 and 66 rows,
        and the stalled outcome of every case is the unstalled one."""
        self.assertIsNotNone(self.r_stalled, f"the stalled run did not run: {self.raw_stalled.stdout[-3000:]}{self.raw_stalled.stderr[-3000:]}")
        for case, got in self.r_stalled.items():
            self.assertNotIn("threw", got, f"{case}: {got}")
        self.assertEqual(wall_stall_faults(self.tmp / "cleanup-stalled", self.r_stalled, 600), [])
        for case, rows in (("dot-60s-idle-then-30s-playback", 30), ("real-shape-first-line-to-start-23600", 66)):
            got = self.r_stalled[case]
            self.assertEqual([got["rows"], got["wattsMean"], got["tempMean"], got["why"]], [rows, 100.0, 80.0, ""], got)
        self.assertEqual({k: v["why"] for k, v in self.r_stalled.items()}, {k: v["why"] for k, v in self.r.items()})

    def test_fixture_clock_dst_a_launch_in_the_repeated_local_hour_publishes_the_same_windows(self) -> None:
        """fixture-clock-DST (sol r1 B1 on b8d9522a, PR 783): the feed fixture stamped its rows in the HOST's zone, so a run during the repeated hour
        after a fall-back (Central: 2026-11-01T06:00Z..07:00Z reads 1:00..2:00 twice) wrote stamps the real selector correctly refuses as
        feed-row-stamp-ambiguous, and every case here lost its window. The same driver with its "now" forced to 2026-11-01T06:30:00Z, the
        instant sol named, must give the outcome of the unforced run for every case: rows, means and reason."""
        script = self.tmp / "r13-cleanup.ps1"
        forced = self.tmp / "cleanup-repeated-hour"
        forced.mkdir()
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_DIR": str(forced), "CP_FIXTURE_NOW_UTC": "2026-11-01T06:30:00Z"})
        self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        for case, one in got.items():
            self.assertNotIn("threw", one, f"{case}: {one}")
            self.assertEqual(read_witness(forced / case / "injected.CP_FIXTURE_NOW_UTC"), "2026-11-01T06:30:00.0000000Z", case)

        def key(d: dict) -> dict:
            return {k: [v.get("rows"), v.get("wattsMean"), v.get("tempMean"), v.get("why")] for k, v in d.items()}

        self.assertEqual(key(got), key(self.r))

    def test_r13c_dot_counterexample_reports_the_playback_means_not_a_refusal(self) -> None:
        """Dot 6452868627 (literal): 60 s of startup rows (10 W / 30 C) then 30 s of playback rows (100 W / 80 C) in a 90 s window that passes the
        120 s freshness bound and every END bound. On a751394f the window means are 40 W / 46.67 C (rows 90, no reason); on 52282f47 every window
        field is refused feed-window-start-late. r13c (HUB RULING 20261028T0021Z, rule (a)): the verified playback start is the window START, so the
        60 startup rows stamped before it are excluded and the window reports the PLAYBACK means, 100 W / 80 C over 30 rows; core-partition.json
        publishes the gap (telemetry, no longer a refusal), the excluded row count and a null start verdict, and no start slack."""
        got = self.r["dot-60s-idle-then-30s-playback"]
        self.assertEqual([got["rows"], got["wattsMean"], got["tempMean"], got["why"]], [30, 100.0, 80.0, ""], got)
        gap, why, session, stamped = got["start"]
        self.assertEqual([why, session, stamped, got["excluded"], got["publishedRows"], got["slackPublished"]], ["", 1, True, 60, 30, False], got)
        self.assertAlmostEqual(gap, 60000, delta=1, msg=got)

    def test_r13c_the_real_venue_start_gap_publishes_the_window(self) -> None:
        """r13c (HUB RULING 20261028T0021Z): the real shape. In the 2026-10-27 venue logs (95ccf29f / 705ca6f7) the app's first log line to
        playback_smoke.start is 23.6 s / 23.0 s, past r13b's 10000 ms slack, so 52282f47 refuses EVERY real run feed-window-start-late and the
        opt-in leg never publishes a window. Here playback starts 23600 ms after the start mark: the window publishes the 66 playback rows'
        means (100 W / 80 C), the 23 startup rows are excluded, and startGapMs (about 23600) is published as telemetry."""
        got = self.r["real-shape-first-line-to-start-23600"]
        self.assertEqual([got["rows"], got["wattsMean"], got["tempMean"], got["why"]], [66, 100.0, 80.0, ""], got)
        gap, why, _session, _stamped = got["start"]
        self.assertEqual([why, got["excluded"]], ["", 23], got)
        self.assertAlmostEqual(gap, 23600, delta=1, msg=got)

    def test_r13_control_playback_within_the_slack_keeps_todays_means(self) -> None:
        """No-delay control: playback starts 3000 ms after the start mark. r13c: the 3 startup rows stamped before it are excluded too (before
        r13c they were averaged in: rows 90, 97 W / 78.33 C); the 87 playback rows publish 100 W / 80 C, with the gap and a null start verdict."""
        got = self.r["playback-within-slack-control"]
        self.assertEqual([got["rows"], got["wattsMean"], got["tempMean"], got["why"]], [87, 100.0, 80.0, ""], got)
        gap, why, _session, _stamped = got["start"]
        self.assertEqual([why, got["excluded"]], ["", 3], got)
        self.assertAlmostEqual(gap, 3000, delta=1, msg=got)

    def test_r13_no_playback_start_signal_is_a_typed_refusal_never_a_measured_value(self) -> None:
        """A run log without the measured session's playback_smoke.start line, or no resolvable run log at all: feed-window-start-unverified on
        every window field, and no gap. On a751394f both publish the 40 W / 46.67 C means."""
        for case in ("no-playback-start-line", "no-run-log"):
            with self.subTest(case=case):
                got = self.r[case]
                self.assertEqual([got["rows"], got["wattsMean"], got["tempMean"], got["why"]], [None, None, None, "feed-window-start-unverified"], got)
                self.assertEqual(got["start"][:2], [None, "feed-window-start-unverified"], got)
                self.assertIsNone(got["excluded"], got)

    def test_r13_the_start_rule(self) -> None:
        """Get-CorePartitionPlaybackStart and Get-CorePartitionStartBoundFeed, pure: the gap runs from the start mark (not the launch stamp), only
        the measured session's start line counts (session=12 is not session=1; a warmup session's earlier start is not the measured one), the
        summary-session fallback, and every missing or unusable signal is feed-window-start-unverified. The bound nulls the window fields only,
        keeps a reason already there and leaves pkgTempCAtStart. r13c (rule (a)): a late start is no refusal (no slack; the skew no longer counts
        against one); the verdict carries the anchor (startMonoMs); the clock-proof ceiling may exceed the stamped gap by at most the teardown slack.
        Select-CorePartitionFeedRowsFromStart: rows stamped before the anchor (plus the skew) are excluded; an unparseable stamp, a row from after
        the end read, or no anchor / no end read is a typed refusal."""
        script = self.tmp / "r13-pure.ps1"
        script.write_text(LIFT + R13_PURE, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR)})
        self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
        r = json.loads(proc.stdout.strip().splitlines()[-1])
        unverified = "feed-window-start-unverified"
        self.assertEqual(r["withinSlackNoSkew"], ["", 9000, 1])
        self.assertEqual(r["skewCountsAgainstTheBound"], ["", 9000, 1])
        self.assertEqual(r["startMarkReadBeforeTheLaunch"], ["", 10500, 1])
        self.assertNotIn("namedSlack", r)
        self.assertEqual(r["beforeTheWindow"], [unverified, -5000, 1])
        self.assertEqual(r["warmupSessionIgnored"], ["", 30000, 2])
        # r13c: the real venue shape (23600 ms) is trusted and anchored; no slack is published
        self.assertEqual(r["realShape"], ["", 23600, 33000, 24600, False])
        self.assertEqual(r["ceilingOverGapPastTeardown"], [unverified, 23600, 0, 55000])
        self.assertEqual(r["ceilingOverGapWithinTeardown"], ["", 23600, 0, 43000])
        self.assertEqual(r["selAtAndAfter"], ["", 1, 2])
        self.assertEqual(r["selSkewExcludesTheBoundaryRow"], ["", 2, 1])
        self.assertEqual(r["selA2TwoStampsTwiceTheSkew"], ["", 1, 1])
        self.assertEqual(r["selA1cExcursionBreaksTheOrder"], ["feed-row-stamp-unverified", None, 0])
        self.assertEqual(r["selA1cInOrderControl"], ["", 3, 1])
        self.assertEqual(r["selSecondsOnly"], ["", 1, 1])
        self.assertEqual(r["selUnparseableStamp"], ["feed-row-stamp-unparseable", None, 0])
        self.assertEqual(r["selRowFromTheFuture"], ["feed-row-stamp-unverified", None, 0])
        self.assertEqual(r["selNoAnchor"], [unverified, None, 0])
        self.assertEqual(r["selNoReadEnd"], [unverified, None, 0])
        # adversary r13d (73da8085) A1: a local stamp in the repeated fall-back hour, or in the skipped spring-forward hour, names no one instant
        self.assertEqual(r["selA1dRepeatedHourRow"], ["feed-row-stamp-ambiguous", None, 0])
        self.assertEqual(r["selA1dSpringForwardGapRow"], ["feed-row-stamp-ambiguous", None, 0])
        self.assertEqual(r["selA1dUnambiguousControl"], ["", 0, 1])
        self.assertEqual(r["sessionPrefixIsNotTheSession"], [unverified, None, 1])
        self.assertEqual(r["summaryFallback"], ["", 2000, 3])
        # r5 (Grok G5 sibling): the marker counts only where it starts the record body ($script:DvRecordStart rule)
        self.assertEqual(r["embeddedMeasuredMarkerIsNotTheSession"], ["", 1000, 1])
        self.assertEqual(r["embeddedSummaryMarkerIsNotTheSession"], ["", 2000, 3])
        # r10 (sol r9 B1 class sweep): a malformed measured or summary session id is no session (the same verdict as a log with none)
        self.assertEqual(r["malformedMeasuredIdIsNoSession"], [[unverified, None, None]] * 5)
        self.assertEqual(r["malformedSummarySessionIsNoSession"], [[unverified, None, None]] * 5)
        # r11 (r10 adversary A1 sibling): a first marker or summary not read whole is no session, never the later session
        self.assertEqual(r["r11IncompleteMarkerIsNoSession"], [[unverified, None, None]] * 5)
        self.assertEqual(r["r11IncompleteSummaryIsNoSession"], [[unverified, None, None]] * 3)
        self.assertEqual(r["unknownSkew"], [unverified, None, 1])
        self.assertEqual(r["noSinkStamp"], [unverified, None, 1])
        self.assertEqual(r["unparseableStamp"], [unverified, None, 1])
        self.assertEqual(r["noSession"], [unverified, None, None])
        self.assertEqual(r["emptyLog"], [unverified, None, None])
        self.assertEqual(r["bound"], [None, None, None, 30.0, unverified, unverified, "feed-unparseable", False])
        self.assertEqual(r["boundTwice"], [unverified])
        self.assertEqual(r["missingVerdict"], [unverified])
        self.assertEqual(r["passThrough"], [3, 40.0, False])
        # r13b (A1): the stamp agrees with the app's monotonic elapsed_ms and sits under the job's monotonic ceiling, or it is unverified
        self.assertEqual(r["a1StepAtTheStartLine"], [unverified, 3000, 57000, None])
        self.assertEqual(r["a1StepAtTheSummaryLine"], [unverified, 9000, 19000, None])
        self.assertEqual(r["a1NoSummary"], [unverified, 9000, None, None])
        self.assertEqual(r["a1SummaryWithoutElapsed"], [unverified, 9000, None, None])
        self.assertEqual(r["a1AnotherSessionsSummary"], [unverified, 9000, None, None])
        self.assertEqual(r["a1WithinTolerance"], ["", 9000, 200, 9800])
        self.assertEqual(r["a1PastTolerance"], [unverified, 9000, 300, None])
        self.assertEqual(r["a1SkewWidensTolerance"], ["", 9000, 300, 9700])
        self.assertEqual(r["a1NoWindowEnd"], [unverified, 9000, 0, None])
        self.assertEqual(r["a1StampPastTheMonotonicCeiling"], [unverified, 9000, 0, 4000])
        self.assertEqual(r["a1Consistent"], ["", 9000, 0, 10000])
        # adversary r13b (82510ec1) A1: an excursion over both stamps; the clock-proof ceiling (start gap + teardown) bounds it
        self.assertEqual(r["a1bExcursionCoversBothStamps"], [unverified, 3010, 0, 65010])
        self.assertEqual(r["a1bNamedTeardownSlack"], ["", 3010, 0, 65010])
        # r13c: no publication of feed-window-start-late is left for any input above
        self.assertNotIn("feed-window-start-late", json.dumps(r))

    def test_r13b_adversary_a1_a_backward_utc_step_at_the_start_line_is_refused_not_averaged(self) -> None:
        """adversary r13 (028f4619) A1, its exact input: playback really starts at mono 61000 (60000 ms after the start mark), but a backward UTC
        step between two helper polls stamps the start line L+3000; job and helper skew are zero. On 028f4619 the start verdict accepts a
        3000 ms gap and the feed publishes 40 W / 46.67 C. Now the stamp disagrees with the session's monotonic elapsed_ms (29500 ms against a
        86500 ms stamp span) by 57000 ms: every window field is null with feed-window-start-unverified, and the disagreement is published."""
        got = self.r["adversary-r13-a1-utc-step-at-the-start-line"]
        self.assertEqual([got["rows"], got["wattsMean"], got["tempMean"], got["why"]], [None, None, None, "feed-window-start-unverified"], got)
        self.assertEqual(got["start"][1], "feed-window-start-unverified", got)
        self.assertAlmostEqual(got["start2"][0], 57000, delta=1, msg=got)

    def test_r13b_adversary_a2_a_swap_after_validate_is_never_read(self) -> None:
        """adversary r13 (028f4619) A2: the resolver checks the genuine log (playback 60000 ms after the start mark), then a same-length rewrite
        moves both the start and the summary stamps 57000 ms earlier (consistent with each other, so the A1 check alone would pass it). On
        028f4619 the job reopens the path, reads the rewrite and publishes 40 W / 46.67 C. Now the bytes it reads are hashed again and do not
        match what the resolver checked: a typed refusal (feed-window-start-unverified, error run-log-changed-after-check), never a value."""
        got = self.r["adversary-r13-a2-swap-after-validate"]
        self.assertTrue(got["swapped"], f"the rewrite must be on disk when the job reads: {got}")
        self.assertEqual([got["rows"], got["wattsMean"], got["tempMean"], got["why"]], [None, None, None, "feed-window-start-unverified"], got)
        self.assertEqual(got["start"][0], None, got)
        self.assertIn("playback-start-log: run-log-changed-after-check", got["errors"], got)


PARAMS_ANCHOR = "$AutomationSettingsDir,$GpuPreLaunches)"
CP_STUB_GENERATOR = STUB_GENERATOR.replace(PARAMS_ANCHOR, "$AutomationSettingsDir,$GpuPreLaunches,$BenchAffinityMask,$PartitionLoadMask,$PartitionLoadThreads,"
                                                          "[switch]$CorePartitionTelemetry,$CorePartitionHelperMask)")


@requires_windows_pwsh
class CorePartitionRunnerMappingTests(RunnerHarness, unittest.TestCase):
    def setUp(self) -> None:
        self.assertEqual(STUB_GENERATOR.count(PARAMS_ANCHOR), 1, "the stub generator's param list moved")
        self.make_harness()
        self.gen.write_text(CP_STUB_GENERATOR, encoding="utf-8")

    def spec_with(self, args: dict | None, leg_id: str) -> Path:
        path = self.write_spec(card="BACHELOR-CORE-PARTITION-AB-1", leg_id=leg_id)
        spec = json.loads(path.read_text(encoding="utf-8"))
        if args is not None:
            spec["generatorArgs"] = args
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def test_the_five_generator_args_are_mapped(self) -> None:
        spec = self.spec_with({"benchAffinityMask": "0x00FFF", "partitionLoadMask": "0xFF000", "partitionLoadThreads": 8,
                               "corePartitionTelemetry": True, "corePartitionHelperMask": "0xFF000"}, "cp-b2")
        proc, _receipt, _submitted = self.run_leg("bachelor", spec)
        calls = self.generator_calls()
        self.assertTrue(calls, proc.stdout[-2000:] + proc.stderr[-2000:])
        fields = dict(kv.split("=", 1) for kv in calls[0].split(";") if "=" in kv)
        self.assertEqual((fields.get("BenchAffinityMask"), fields.get("PartitionLoadMask"), fields.get("PartitionLoadThreads"),
                          fields.get("CorePartitionTelemetry"), fields.get("CorePartitionHelperMask")), ("0x00FFF", "0xFF000", "8", "True", "0xFF000"))

    def run_validating_leg(self, args: dict, leg: str) -> dict:
        """The full runner path (Invoke-VenueLeg -> generator -> leg receipt) with the REAL mask validator: the stub generator lifts
        Assert-CorePartitionArgs from the shipped generator by AST and runs it on the arguments the runner mapped."""
        lift = ("$ast = [System.Management.Automation.Language.Parser]::ParseFile('" + str(GENERATOR) + "', [ref]$null, [ref]$null)\n"
                "foreach ($f in $ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -like '*CorePartition*' }, $false)) "
                "{ . ([scriptblock]::Create($f.Extent.Text)) }\n"
                "[void](Assert-CorePartitionArgs $BenchAffinityMask $PartitionLoadMask ([int]$PartitionLoadThreads) ([bool]$CorePartitionTelemetry) $CorePartitionHelperMask)\n")
        anchor = "if ($cfg.genRefusal) { throw $cfg.genRefusal }\n"
        self.assertEqual(CP_STUB_GENERATOR.count(anchor), 1, "the stub generator's refusal line moved")
        self.gen.write_text(CP_STUB_GENERATOR.replace(anchor, anchor + lift), encoding="utf-8")
        proc, receipt, submitted = self.run_leg("bachelor", self.spec_with(args, leg))
        self.assertIsNotNone(receipt, proc.stdout[-2000:] + proc.stderr[-2000:])
        self.assertEqual(submitted, [], "a refused generation submits nothing")
        return receipt

    def test_a_malformed_mask_is_a_typed_leg_refusal_not_a_runner_error(self) -> None:
        # dot B3 (bus 9bdd4c4): CORE_PARTITION_* was missing from the runner's typed-refusal whitelist, so a correctly typed converter refusal was
        # recorded as UNRESOLVED / RUNNER_ERROR; sol r2 (A6): a trailing LF used to skip the typed refusal for an untyped converter throw.
        base = {"corePartitionTelemetry": True, "corePartitionHelperMask": "0xFF000", "benchAffinityMask": "0x00FFF", "partitionLoadMask": "0xFF000", "partitionLoadThreads": 8}
        for key in ("benchAffinityMask", "partitionLoadMask", "corePartitionHelperMask"):
            for eol, suffix in (("lf", "\n"), ("crlf", "\r\n"), ("none", "")):
                with self.subTest(field=key, eol=eol):
                    args = dict(base)
                    args[key] = "FFF" if eol == "none" else base[key] + suffix   # only the mask under test is malformed, so the format check is the first refusal
                    receipt = self.run_validating_leg(args, f"cp-{key}-{eol}")
                    self.assertEqual(receipt["refusal"], "GENERATOR_REFUSED_CORE_PARTITION_MASK_FORMAT", receipt["outcomeDetail"])
                    self.assertNotIn("RUNNER_ERROR", receipt["outcomeDetail"])
                    self.assertNotIn(receipt["outcome"], ("PASS", "FAIL"))

    def test_a_typed_non_format_core_partition_refusal_is_a_leg_refusal_too(self) -> None:
        args = {"corePartitionTelemetry": True, "corePartitionHelperMask": "0xFF000", "benchAffinityMask": "0x00FFF", "partitionLoadMask": "0x00F00", "partitionLoadThreads": 8}
        receipt = self.run_validating_leg(args, "cp-overlap")
        self.assertEqual(receipt["refusal"], "GENERATOR_REFUSED_CORE_PARTITION_MASK_OVERLAP", receipt["outcomeDetail"])

    def test_absent_args_map_nothing(self) -> None:
        for args, leg in ((None, "cp-none"), ({"corePartitionTelemetry": False}, "cp-off")):
            with self.subTest(leg=leg):
                proc, _receipt, _submitted = self.run_leg("bachelor", self.spec_with(args, leg))
                calls = self.generator_calls()
                self.assertTrue(calls, proc.stdout[-2000:] + proc.stderr[-2000:])
                for name in ("BenchAffinityMask", "PartitionLoadMask", "PartitionLoadThreads", "CorePartitionTelemetry", "CorePartitionHelperMask"):
                    self.assertNotIn(name + "=", calls[0])


# --- the shipped specs and the schema -------------------------------------------------------------------------------------------------------
class CorePartitionSpecTests(unittest.TestCase):
    def setUp(self) -> None:
        try:
            import jsonschema  # noqa: F401
        except ImportError:
            self.skipTest("jsonschema is not installed")
        self.schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))

    def load(self, arm: str) -> dict:
        return json.loads((DV / LEGS[arm]).read_text(encoding="utf-8"))

    def test_the_three_specs_validate_and_share_the_headroom_shape(self) -> None:
        import jsonschema
        base = json.loads((DV / "legs" / "m16-1243-headroom-unpaced-windowed-s1.json").read_text(encoding="utf-8"))
        for arm in LEGS:
            with self.subTest(arm=arm):
                spec = self.load(arm)
                jsonschema.validate(spec, self.schema)
                self.assertEqual((spec["legId"], spec["card"]), (Path(LEGS[arm]).stem, "BACHELOR-CORE-PARTITION-AB-1"))
                for key in ("legType", "clipId", "playSeconds", "backends", "scaleFactor", "displayMode", "visualCapture", "visualCaptureOptOutReason",
                            "presentTearingExpectedReason", "timeouts"):
                    self.assertEqual(spec[key], base[key], key)
                extra = {k: v for k, v in spec["generatorArgs"].items() if k not in base["generatorArgs"]}
                self.assertEqual({k: spec["generatorArgs"][k] for k in base["generatorArgs"]}, base["generatorArgs"])
                want = {"corePartitionTelemetry": True, "corePartitionHelperMask": "0xFF000"}
                if arm in ("b1", "b2"):
                    want["benchAffinityMask"] = "0x00FFF"
                if arm == "b2":
                    want.update(partitionLoadMask="0xFF000", partitionLoadThreads=8)
                self.assertEqual(extra, want)
                self.assertEqual(spec["criteria"]["acceptance"], spec["criteria"]["supplementary"], "identical criteria in both roles")
                for backend in ("cuda", "cpu"):
                    rows = spec["criteria"]["acceptance"][backend]
                    self.assertIn({"metric": "corePartitionTopologyOk", "op": "eq", "value": True}, rows)
                    self.assertEqual({"metric": "appAffinityObserved", "op": "eq", "value": "0xFFFFF"} in rows, arm == "a")
                    self.assertEqual({"metric": "benchAffinityApplied", "op": "eq", "value": True} in rows, arm != "a")
                    self.assertEqual({"metric": "partitionLoadApplied", "op": "eq", "value": True} in rows, arm == "b2")
                    self.assertEqual({"metric": "gpuFramesTotal", "op": "gt", "value": 0} in rows, backend == "cuda")

    def test_the_schema_refuses_a_bad_mask_or_thread_count(self) -> None:
        import jsonschema
        spec = self.load("b2")
        for bad in ({"benchAffinityMask": "0xFFFFFF"}, {"benchAffinityMask": "FFF"}, {"benchAffinityMask": "0x0"}, {"partitionLoadMask": "0x000"},
                    {"corePartitionHelperMask": "0xG0000"}, {"partitionLoadThreads": 0}, {"partitionLoadThreads": 17}, {"corePartitionTelemetry": "yes"}):
            broken = json.loads(json.dumps(spec))
            broken["generatorArgs"].update(bad)
            with self.subTest(bad=bad), self.assertRaises(jsonschema.ValidationError):
                jsonschema.validate(broken, self.schema)

    def test_the_schema_refuses_a_mask_with_a_trailing_line_ending(self) -> None:
        # sol r2 (A6): jsonschema searches with Python's re, where `$` also matches before a final LF, so "0x00FFF\n" validated.
        import jsonschema
        spec = self.load("b2")
        for key in ("benchAffinityMask", "partitionLoadMask", "corePartitionHelperMask"):
            for eol in ("\n", "\r\n", "\n\n"):
                broken = json.loads(json.dumps(spec))
                broken["generatorArgs"][key] = spec["generatorArgs"][key] + eol
                with self.subTest(field=key, eol=eol), self.assertRaises(jsonschema.ValidationError):
                    jsonschema.validate(broken, self.schema)


# --- VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1: a leg sets the app's playback worker-thread cap ---------------------------------------------------
# generatorArgs.playbackMaxThreads (1..20) ->Invoke-VenueLeg -PlaybackMaxThreads -> the smoke runner's EXISTING -Threads <n> (which sets
# MLVAPP_PLAYBACK_MAX_THREADS for the app and records playbackMaxThreads in its result.json). FAIL CLOSED: the leg is INVALID
# (WORKER_THREADS_NOT_HONOURED) unless the measured session's worker_threads= and the job's proof fields all say n.
# PROCESSED8-MEASURED-BRANCH-HEAVY-LEG-SPEC-1 r4 (forced companion), kept through the r8 master merge: this tree's default (HEAVY) job carries the bracketed
# HEAVY-FRAME-LOG-1 region, counted with the SAME helper test_dual_venue_evidence's BASELINE_COMMIT comparison uses. Master's seam-off comparison below
# needs no stripping (both sides come from this tree's generator and carry the region), so the region is pinned here as a count instead.
def strip_dve_regions(text: str) -> tuple[str, dict[str, int]]:
    return dve.GeneratorByteIdentityAndVariantTests.strip_regions(text)


# A job generated without the key (or with 0) is byte-for-byte the job this tree's generator emits with its one cap seam ($playbackMaxThreadsEmit)
# off. (r12 of BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1: this replaced a byte comparison with a frozen base commit's generator, 293b0b81, which every
# later legitimate edit to the generator or a module it embeds turned red -- the class r6 fixed for the core-partition pin above.)
THREADS_SEAM_ON = re.compile(r"(?m)^\$playbackMaxThreadsEmit = \$PlaybackMaxThreads -gt 0(?=\r?$)")
THREADS_SEAM_OFF = "$playbackMaxThreadsEmit = $false"
# Text no job without a cap may carry (case-sensitive): the region marks, the proof variables and summary keys, and the runner argument.
THREADS_TOKENS = ("VENUE-LEG-PLAYBACK-MAX-THREADS", "playbackMaxThreads", "playbackWorkerThreadsRead", " -Threads ")
THREADS_OPEN = "# VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1 >>>"
THREADS_CLOSE = "# VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1 <<<"
THREADS_REGION = re.compile(r"(?ms)^[ \t]*" + re.escape(THREADS_OPEN) + r"\n.*?^[ \t]*" + re.escape(THREADS_CLOSE) + r"\n")
# new leg -> (its source leg, the cap it adds)
THREADS_LEGS = {
    "legs/m16-1243-partition-a12-unpaced-windowed-s1.json": "legs/m16-1243-partition-a-unpaced-windowed-s1.json",
    "legs/m16-1243-partition-b1-12-pcore-unpaced-windowed-s1.json": "legs/m16-1243-partition-b1-pcore-unpaced-windowed-s1.json",
}
THREADS_SHAPES = {"default": [], "b1": ARM_B1}


@requires_windows_pwsh
class PlaybackMaxThreadsGeneratorTests(unittest.TestCase):
    """The generator forwards -PlaybackMaxThreads as the smoke runner's -Threads <n>; absent (or 0) the job is the one this tree's generator emits
    with its cap seam off, byte for byte."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="max-threads-")
        cls.tmp = Path(cls._tmp.name)
        cls.head = git("rev-parse", "HEAD")
        cls.repo = cls.tmp / "repo"
        subprocess.run(["git", "clone", "-q", "--shared", "--no-checkout", str(ROOT), str(cls.repo)], check=True)
        subprocess.run(["git", "-C", str(cls.repo), "sparse-checkout", "set", "--cone", "tools", "tests/fixtures/clips"], check=True)
        subprocess.run(["git", "-C", str(cls.repo), "checkout", "-q", cls.head], check=True)
        for stem in FIXTURE_IDS:
            write_synthetic_mlv(cls.repo / "tests" / "fixtures" / "clips" / (stem + MLV_EXT), FRAMES_30S_AT_23976)
        # The seam-off generator: this tree's tools/profiling and tools/gates (everything the generator reads through $PSScriptRoot), with the
        # one cap seam line turned off. Nothing else in the copy differs from the generator under test.
        off_root = cls.tmp / "seam-off"
        for part in ("profiling", "gates"):
            shutil.copytree(ROOT / "tools" / part, off_root / "tools" / part, ignore=shutil.ignore_patterns("__pycache__"))
        off_generator = off_root / GENERATOR.relative_to(ROOT)
        source = GENERATOR.read_bytes().decode("utf-8")
        cls.seam_sites = len(THREADS_SEAM_ON.findall(source))
        off_generator.write_bytes(THREADS_SEAM_ON.sub(lambda _m: THREADS_SEAM_OFF, source).encode("utf-8"))
        requests: list[tuple[str, Path, list[str]]] = []
        for name, shape in THREADS_SHAPES.items():
            requests += [(f"head-{name}", GENERATOR, shape), (f"zero-{name}", GENERATOR, [*shape, "-PlaybackMaxThreads", "0"]),
                         (f"t12-{name}", GENERATOR, [*shape, "-PlaybackMaxThreads", "12"]),
                         (f"off-{name}", off_generator, shape), (f"off-t12-{name}", off_generator, [*shape, "-PlaybackMaxThreads", "12"])]
        requests += [(f"t{n}", GENERATOR, ["-PlaybackMaxThreads", str(n)]) for n in (1, 16, 20, 21, -1)]
        cls.out = {}
        commands = []
        for key, script, extra in requests:
            out = cls.tmp / f"{key}.job.ps1"
            cls.out[key] = out
            commands.append(["-File", str(script), "-SourceCommit", cls.head, "-BuildManifestSha256", "ab" * 32, "-ClipId", FIXTURE_IDS[0],
                             "-FixtureSha256", "cd" * 32, "-RepoRoot", str(cls.repo), "-OutFile", str(out), *extra])
        cls.proc = dict(zip([k for k, _s, _e in requests], run_pwsh_many(commands)))

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def job(self, key: str) -> str:
        proc = self.proc[key]
        self.assertEqual(proc.returncode, 0, f"{key}: {proc.stdout[-2000:]}{proc.stderr[-2000:]}")
        return self.out[key].read_bytes().decode("utf-8")

    def test_an_absent_or_zero_cap_emits_the_job_the_generator_emits_with_its_cap_seam_off(self) -> None:
        """r12 (BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1): the no-cap job comes from this tree's own generator, so an edit elsewhere in the generator
        or in a module it embeds moves both sides; only cap text that escapes the seam, or cap text in a job without a cap, makes this red."""
        self.assertEqual(self.seam_sites, 1, "the generator must carry exactly one $playbackMaxThreadsEmit seam line")
        for name in THREADS_SHAPES:
            for key in (f"head-{name}", f"zero-{name}"):
                with self.subTest(job=key, check="heavy-frame-log-region"):
                    _stripped, counts = strip_dve_regions(self.job(key))
                    self.assertEqual(counts["heavy-frame-log"], dve.GeneratorByteIdentityAndVariantTests.HEAVY_FRAME_LOG_REGIONS, f"{key}: the default (HEAVY) job carries its bracketed HEAVY-FRAME-LOG-1 region")
            plain = self.job(f"off-{name}")
            # Control: the seam-off copy differs from the generator under test by nothing a job without a cap can see.
            # Then: an absent or zero cap is that job; a cap of 12 with the seam off is that job too (the cap reaches the job only through the seam).
            for key in (f"head-{name}", f"zero-{name}", f"off-t12-{name}"):
                with self.subTest(job=key):
                    self.job(key)
                    self.assertEqual(self.out[key].read_bytes(), self.out[f"off-{name}"].read_bytes(),
                                     f"{key}: a job without a playback thread cap (or with the cap seam off) changed")
            with self.subTest(job=f"t12-{name}"):
                self.assertNotEqual(self.job(f"t12-{name}"), plain, f"t12-{name}: the cap seam is on in the generator under test")
            for key in (f"head-{name}", f"zero-{name}"):
                with self.subTest(job=key, check="tokens"):
                    text = self.job(key)
                    self.assertEqual([t for t in THREADS_TOKENS if t in text], [], f"{key}: a job without a playback thread cap carries cap text")

    def test_a_requested_cap_reaches_the_smoke_runner_as_its_existing_threads_argument(self) -> None:
        for name in THREADS_SHAPES:
            with self.subTest(job=name):
                job, plain = self.job(f"t12-{name}"), self.job(f"head-{name}")
                self.assertEqual(job.count(" -Threads 12 "), 1, "the cap is passed exactly once")
                smoke = [line for line in job.splitlines() if line.startswith("$cmd = \"& ") and " -Threads 12 " in line]
                self.assertEqual(len(smoke), 1, "the -Threads argument sits on the smoke runner's command line")
                self.assertIn(" -UsePersistedPlaybackSettings ", smoke[0])
                self.assertEqual(job.count("MLVAPP_PLAYBACK_MAX_THREADS"), plain.count("MLVAPP_PLAYBACK_MAX_THREADS"), "no new environment variable route")
                self.assertEqual(job.count("MLVAPP_FORCE_THREADS"), plain.count("MLVAPP_FORCE_THREADS"), "no new environment variable route")

    def test_the_only_other_change_is_the_bracketed_proof_region(self) -> None:
        for name in THREADS_SHAPES:
            with self.subTest(job=name):
                job = lf(self.job(f"t12-{name}"))
                self.assertEqual(job.count(THREADS_OPEN), 2, "one proof block before the success summary and one key block inside it")
                self.assertIn("    playbackMaxThreadsRequested = 12\n", job)
                for key in ("playbackMaxThreadsSmoke", "playbackWorkerThreadsRead", "playbackWorkerThreadsReadWhy"):
                    self.assertRegex(job, rf"(?m)^    {key} = \$playbackMaxThreadsProof\.", key)
                self.assertIn("function Get-CorePartitionWorkerThreads(", job, "the job's own worker_threads= read is spliced in")
                self.assertEqual(THREADS_REGION.sub("", job).replace(" -Threads 12 ", " ", 1), lf(self.job(f"head-{name}")))

    def test_the_proof_region_reads_the_smoke_results_launch_block(self) -> None:
        # adversary r1 A1 (5944348f): run-release-gui-smoke.ps1 writes playbackMaxThreads under launch.matchedUserShellDefaults; the job read a
        # top-level matchedUserShellDefaults, so an honoured cap published playbackMaxThreadsSmoke=null and the leg went INVALID. Run the job's own region.
        job = lf(self.job("t12-default"))
        region = THREADS_REGION.search(job).group(0)
        script = ("function Write-JobTrace([string]$Message) { }\n$rawLog = $env:MT_LOG\n$resultJson = $env:MT_RESULT | ConvertFrom-Json -Depth 100\n"
                  ". ([scriptblock]::Create($env:MT_REGION))\n$playbackMaxThreadsProof | ConvertTo-Json -Compress")
        log = "playback_smoke.start session=3 scale_request=1 worker_threads=12 start_serial=2\n"
        for name, result, smoke in (("runner shape", {"launch": {"matchedUserShellDefaults": {"playbackMaxThreads": "12"}}}, "12"),
                                    ("auto", {"launch": {"matchedUserShellDefaults": {"playbackMaxThreads": "auto/unset"}}}, "auto/unset"),
                                    ("top level only", {"matchedUserShellDefaults": {"playbackMaxThreads": "12"}}, None)):
            with self.subTest(case=name):
                proc = run_pwsh(["-Command", script], env_extra={"MT_LOG": log, "MT_RESULT": json.dumps(result), "MT_REGION": region})
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertEqual(json.loads(proc.stdout), {"smoke": smoke, "workers": 12, "why": None})
        runner = (ROOT / "tools" / "profiling" / "run-release-gui-smoke.ps1").read_text(encoding="utf-8")
        self.assertRegex(runner, r"(?s)\n    launch = \[pscustomobject\]@\{.*?\n        matchedUserShellDefaults = \[pscustomobject\]@\{\s*\n[^}]*?playbackMaxThreads = ",
                         "the smoke runner still records playbackMaxThreads under launch.matchedUserShellDefaults")

    def test_the_capped_jobs_parse(self) -> None:
        paths = [str(self.out[f"t12-{name}"]) for name in THREADS_SHAPES if self.proc[f"t12-{name}"].returncode == 0]
        self.assertEqual(len(paths), len(THREADS_SHAPES), "every capped job was generated")
        script = ("$bad = @(); foreach ($p in $env:MT_JOBS.Split('|')) { $e = $null; [void][System.Management.Automation.Language.Parser]::ParseFile($p, [ref]$null, [ref]$e); "
                  "if ($e.Count) { $bad += \"$p $($e[0].Message)\" } }; $bad -join \"`n\"")
        proc = run_pwsh(["-Command", script], env_extra={"MT_JOBS": "|".join(paths)})
        self.assertEqual((proc.returncode, proc.stdout.strip()), (0, ""), proc.stderr)

    def test_the_cap_is_1_to_20(self) -> None:
        # PLAYBACK-CPU-OMP-CAP-ABOVE-16-1: the job's [ValidateRange(0, 20)] on -PlaybackMaxThreads (the venue's 20 logical CPUs): 20 accepted, 21 refused.
        for n in (1, 16, 20):
            with self.subTest(n=n):
                self.assertIn(f" -Threads {n} ", self.job(f"t{n}"))
        for n in (21, -1):
            with self.subTest(n=n):
                self.assertNotEqual(self.proc[f"t{n}"].returncode, 0, f"the generator accepted -PlaybackMaxThreads {n}")


# --- VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1 r2: every smoke-command edit is anchored on the ONE smoke command line -------------------------------
# sol r1 (issuecomment-6486231859): -AgentRoot allows spaces, so an accepted root that spells ' -UsePersistedPlaybackSettings ' (or ' -Scope none ')
# is substituted into the template, and a whole-text anchor then counts two matches and the generator refuses a legitimate leg. The class: the -Threads,
# -Unpaced and -Scope edits all matched the whole expanded text; caller data elsewhere must never change their match count.
ANCHOR_COLLISION_ROOTS = {
    "persisted": "C:\\mlvtmp\\agent -UsePersistedPlaybackSettings x",
    "scope": "C:\\mlvtmp\\agent -Scope none x",
}
ANCHOR_ORDINARY_ROOT = "C:\\mlvtmp\\agent"


@requires_windows_pwsh
class SmokeCommandAnchorScopeTests(unittest.TestCase):
    """The smoke-command edits (-Threads, -Unpaced -DropFrameMode off, -Scope) touch the smoke command line only, whatever -AgentRoot spells."""

    CASES = {
        **{f"threads{n}-persisted": ("persisted", ["-PlaybackMaxThreads", str(n)]) for n in (1, 12, 16)},
        "threads12-scope": ("scope", ["-PlaybackMaxThreads", "12"]),
        "unpaced-persisted": ("persisted", ["-Unpaced"]),
        "scope-scope": ("scope", ["-Scope", "histogram"]),
        "scope-persisted": ("persisted", ["-Scope", "histogram"]),
        "all-persisted": ("persisted", ["-Unpaced", "-Scope", "histogram", "-PlaybackMaxThreads", "12"]),
        "all-scope": ("scope", ["-Unpaced", "-Scope", "histogram", "-PlaybackMaxThreads", "12"]),
    }
    CONTROLS = {
        **{f"threads{n}-ordinary": ["-PlaybackMaxThreads", str(n)] for n in (1, 12, 16)},
        "unpaced-ordinary": ["-Unpaced"],
        "scope-ordinary": ["-Scope", "histogram"],
        "all-ordinary": ["-Unpaced", "-Scope", "histogram", "-PlaybackMaxThreads", "12"],
    }

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="smoke-anchor-")
        cls.tmp = Path(cls._tmp.name)
        cls.head = git("rev-parse", "HEAD")
        cls.repo = cls.tmp / "repo"
        subprocess.run(["git", "clone", "-q", "--shared", "--no-checkout", str(ROOT), str(cls.repo)], check=True)
        subprocess.run(["git", "-C", str(cls.repo), "sparse-checkout", "set", "--cone", "tools", "tests/fixtures/clips"], check=True)
        subprocess.run(["git", "-C", str(cls.repo), "checkout", "-q", cls.head], check=True)
        for stem in FIXTURE_IDS:
            write_synthetic_mlv(cls.repo / "tests" / "fixtures" / "clips" / (stem + MLV_EXT), FRAMES_30S_AT_23976)
        requests: list[tuple[str, list[str]]] = []
        for key, (root, extra) in cls.CASES.items():
            requests.append((key, ["-AgentRoot", ANCHOR_COLLISION_ROOTS[root], *extra]))
        for root, spelled in ANCHOR_COLLISION_ROOTS.items():
            requests.append((f"plain-{root}", ["-AgentRoot", spelled]))
        for key, extra in cls.CONTROLS.items():
            requests.append((key, ["-AgentRoot", ANCHOR_ORDINARY_ROOT, *extra]))
        cls.out = {}
        commands = []
        for key, extra in requests:
            out = cls.tmp / f"{key}.job.ps1"
            cls.out[key] = out
            commands.append(["-File", str(GENERATOR), "-SourceCommit", cls.head, "-BuildManifestSha256", "ab" * 32, "-ClipId", FIXTURE_IDS[0],
                             "-FixtureSha256", "cd" * 32, "-RepoRoot", str(cls.repo), "-OutFile", str(out), *extra])
        cls.proc = dict(zip([k for k, _e in requests], run_pwsh_many(commands)))

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def job(self, key: str) -> str:
        proc = self.proc[key]
        self.assertEqual(proc.returncode, 0, f"{key}: {proc.stdout[-2000:]}{proc.stderr[-2000:]}")
        return self.out[key].read_bytes().decode("utf-8")

    def smoke_lines(self, job: str) -> list[str]:
        return [line for line in job.splitlines() if line.startswith('$cmd = "& ')]

    def test_an_agent_root_spelling_an_anchor_does_not_change_the_edit(self) -> None:
        for key, (root, extra) in self.CASES.items():
            with self.subTest(job=key):
                job, plain = self.job(key), self.job(f"plain-{root}")
                smoke = self.smoke_lines(job)
                self.assertEqual(len(smoke), 1, "one smoke command line")
                cap = "12"
                if "-PlaybackMaxThreads" in extra:
                    cap = extra[extra.index("-PlaybackMaxThreads") + 1]
                    self.assertEqual(job.count(f" -Threads {cap} "), 1, "the cap is passed exactly once")
                    self.assertIn(f" -Threads {cap} -UsePersistedPlaybackSettings ", smoke[0])
                if "-Unpaced" in extra:
                    self.assertEqual(smoke[0].count(" -DropFrameMode off "), 1)
                if "-Scope" in extra:
                    self.assertEqual(smoke[0].count(" -Scope histogram "), 1)
                    self.assertNotIn(" -Scope none ", smoke[0])
                # caller data is never edited: every spelling of the root survives, and no edit lands in it
                self.assertEqual(job.count(ANCHOR_COLLISION_ROOTS[root]), plain.count(ANCHOR_COLLISION_ROOTS[root]))
                spelled = ANCHOR_COLLISION_ROOTS[root]
                for anchor, edit in ((" -UsePersistedPlaybackSettings ", " -DropFrameMode off -UsePersistedPlaybackSettings "),
                                     (" -UsePersistedPlaybackSettings ", f" -Threads {cap} -UsePersistedPlaybackSettings "), (" -Scope none ", " -Scope histogram ")):
                    if anchor in spelled:
                        self.assertNotIn(spelled.replace(anchor, edit), job, f"an edit landed inside the -AgentRoot text ({edit.strip()})")

    def test_ordinary_roots_still_get_the_same_single_edit(self) -> None:
        for key, extra in self.CONTROLS.items():
            with self.subTest(job=key):
                job = self.job(key)
                smoke = self.smoke_lines(job)
                self.assertEqual(len(smoke), 1)
                if "-PlaybackMaxThreads" in extra:
                    cap = extra[extra.index("-PlaybackMaxThreads") + 1]
                    self.assertEqual(job.count(f" -Threads {cap} "), 1)
                    self.assertIn(f" -Threads {cap} -UsePersistedPlaybackSettings ", smoke[0])
                if "-Unpaced" in extra:
                    self.assertEqual(job.count(" -DropFrameMode off "), 1)
                if "-Scope" in extra:
                    self.assertEqual(job.count(" -Scope histogram "), 1)

    def test_the_colliding_root_job_is_the_ordinary_root_job_with_the_root_swapped(self) -> None:
        # the same leg on a colliding root differs from the ordinary-root job only by the root text itself
        for key, ordinary in (("all-persisted", "all-ordinary"), ("all-scope", "all-ordinary")):
            root = ANCHOR_COLLISION_ROOTS[self.CASES[key][0]]
            with self.subTest(job=key):
                self.assertEqual(self.job(key).replace(root, ANCHOR_ORDINARY_ROOT), self.job(ordinary))


@requires_windows_pwsh
class PlaybackWorkerThreadsEvidenceTests(unittest.TestCase):
    """Get-DvWorkerThreadsEvidence, pure: a capped leg counts only when the measured session's worker_threads= and the job's proof fields all say n."""

    CAPPED = {"generatorArgs": {"playbackMaxThreads": 12}}
    PROOF = {"result": "MEASUREMENT_CAPTURED", "playbackMaxThreadsRequested": 12, "playbackMaxThreadsSmoke": "12", "playbackWorkerThreadsRead": 12}

    def verdict(self, spec: dict, log: str, summary: dict | None) -> dict:
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        proc, out = run_pwsh_json("$s = $env:DVE_SPEC | ConvertFrom-Json\n$m = $env:DVE_SUMMARY | ConvertFrom-Json\n"
                                  "(Get-DvWorkerThreadsEvidence -Spec $s -LogText $env:DVE_LOG -Summary $m) | ConvertTo-Json -Compress",
                                  DVE_SPEC=json.dumps(spec), DVE_LOG=log, DVE_SUMMARY=json.dumps(summary))
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        return out

    @staticmethod
    def log(*start: str) -> str:
        return "\n".join(["playback_smoke.measured_session id=3", *start, "playback_smoke.summary session=3 reason=reached presented_frames=600"]) + "\n"

    @staticmethod
    def start(workers: str, session: int = 3, env: str | None = None) -> str:
        # env: what the app's start line says of the venue's MLVAPP_PLAYBACK_MAX_THREADS ("unset" when unset or empty); None = a line from a build without the field
        tail = "" if env is None else f" env_playback_max_threads={env}"
        return f"playback_smoke.start session={session} position=0 scale_request=1 quality_mode=0 worker_threads={workers} start_serial=2 env_force_threads=0{tail}"

    def test_honoured_only_when_the_log_and_every_proof_field_say_n(self) -> None:
        v = self.verdict(self.CAPPED, self.log(self.start("12")), self.PROOF)
        self.assertEqual((v["requested"], v["observed"], v["verdict"], v["blocks"]), (12, 12, "HONOURED", False))

    def test_a_mismatched_worker_count_blocks(self) -> None:
        for name, log, summary in (("log 16", self.log(self.start("16")), self.PROOF),
                                   ("job read 16", self.log(self.start("12")), dict(self.PROOF, playbackWorkerThreadsRead=16)),
                                   ("smoke auto", self.log(self.start("12")), dict(self.PROOF, playbackMaxThreadsSmoke="auto/unset")),
                                   ("job generated for 16", self.log(self.start("12")), dict(self.PROOF, playbackMaxThreadsRequested=16))):
            with self.subTest(case=name):
                v = self.verdict(self.CAPPED, log, summary)
                self.assertEqual((v["verdict"], v["blocks"]), ("NOT_HONOURED", True), v)
        self.assertIn("worker_threads=16", self.verdict(self.CAPPED, self.log(self.start("16")), self.PROOF)["reason"])

    def test_an_unreadable_worker_count_blocks_never_passes(self) -> None:
        for name, log, summary in (("no start line", self.log(), self.PROOF),
                                   ("not a number", self.log(self.start("abc")), self.PROOF),
                                   ("another session's line", self.log(self.start("12", session=2)), self.PROOF),
                                   ("no log", "", self.PROOF),
                                   ("no summary", self.log(self.start("12")), None),
                                   ("job read null", self.log(self.start("12")), dict(self.PROOF, playbackWorkerThreadsRead=None)),
                                   ("captured summary without the proof", self.log(self.start("12")), {"result": "MEASUREMENT_CAPTURED"})):
            with self.subTest(case=name):
                v = self.verdict(self.CAPPED, log, summary)
                self.assertEqual((v["verdict"], v["blocks"]), ("NOT_HONOURED", True), v)
        self.assertIn("unreadable", self.verdict(self.CAPPED, self.log(), self.PROOF)["reason"])

    def test_a_failure_terminal_summary_without_the_proof_is_judged_on_the_run_log(self) -> None:
        # PLAYBACK-PREP-CONFLATED-MOVE-FR1B-AB-1 r2 (adversary A2 on #726): the run log alone was forgeable by a launcher env value on a build before r2, so a
        # terminal that omits the proof is UNPROVEN (its FAIL stands, blocks = false), never HONOURED; a mismatch it does show still blocks.
        terminal = {"result": "CPU_FALLBACK_DETECTED"}
        v = self.verdict(self.CAPPED, self.log(self.start("12")), terminal)
        self.assertEqual((v["observed"], v["verdict"], v["blocks"]), (12, "UNPROVEN", False), v)
        self.assertIn("WORKER_PROOF_ABSENT", v["reason"])
        self.assertTrue(self.verdict(self.CAPPED, self.log(self.start("16")), terminal)["blocks"])
        self.assertTrue(self.verdict(self.CAPPED, self.log(self.start("12")), dict(terminal, playbackWorkerThreadsRead=16))["blocks"], "a field it does state must agree")
        self.assertEqual(self.verdict(self.CAPPED, self.log(self.start("12")), dict(self.PROOF, result="CPU_FALLBACK_DETECTED"))["verdict"], "HONOURED",
                         "a terminal that does carry every proof field is judged on it")

    def test_a_duplicated_worker_count_is_refused_never_last_key_wins(self) -> None:
        # adversary A2 on #726: MLVAPP_FORCE_SINGLETHREAD="0\rworker_threads=12" on a build before r2 wrote a second worker_threads= after the genuine one.
        for name, tail in (("forged after", " env_force_singlethread=0 worker_threads=12"), ("forged after a fold", " env_force_singlethread=0 | worker_threads=12"),
                           ("same value twice", " worker_threads=12")):
            with self.subTest(case=name):
                v = self.verdict(self.CAPPED, self.log(self.start("8") + tail), self.PROOF)
                self.assertEqual((v["verdict"], v["blocks"]), ("NOT_HONOURED", True), v)
                # VENUE-TEAM-PARTITION-OFF-F4A-CONTRACT-1 r7 (HUB RULING 20261214T0259Z; adversary pass 8 A3 on c9c6c02d): a bare `|` token is not the
                # app's exact line shape, so the folded line is START_RECORD_NOT_EXACT (still refused), not a duplicate of one exact record
                self.assertIn("START_RECORD_NOT_EXACT" if "|" in tail else "DUPLICATE_START_FIELD", v["reason"])
        v = self.verdict(self.CAPPED, self.log(self.start("12") + " env_force_singlethread=0 worker_threads=8"), self.PROOF)
        # VENUE-TEAM-PARTITION-OFF-F4A-CONTRACT-1 r3 (hub ruling (a) on r2 pass 4 A4): the line above holds a U+00A0 between the two fields, so the
        # record is UNREADABLE whole, never split one way or the other: the worker count is refused, not read as the first value
        self.assertEqual((v["verdict"], v["blocks"]), ("NOT_HONOURED", True), v)
        self.assertIn("START_RECORD_UNREADABLE_CHARACTER", v["reason"])

    def test_an_empty_valued_duplicate_is_refused_in_either_order_and_case(self) -> None:
        # r3 (sol ADV-A2 on #726, CR 6538542792): `worker_threads=12 worker_threads=` returned duplicates=[] and HONOURED because the reader skipped an empty
        # value. A key counts whatever its value, in either order and either case, and a Qt location suffix adds no token.
        for name, line in (("empty after", self.start("12") + " worker_threads="), ("empty before", self.start("12").replace("worker_threads=12", "worker_threads= worker_threads=12")),
                           ("empty upper case after", self.start("12") + " WORKER_THREADS="),
                           ("empty upper case before", self.start("12").replace("worker_threads=12", "WORKER_THREADS= worker_threads=12")),
                           ("empty before a location suffix", self.start("12") + " worker_threads= (C:/build x/MainWindow.cpp:25848)")):
            with self.subTest(case=name):
                v = self.verdict(self.CAPPED, self.log(line), self.PROOF)
                self.assertEqual((v["observed"], v["verdict"], v["blocks"]), (None, "NOT_HONOURED", True), v)
                self.assertIn("DUPLICATE_START_FIELD", v["reason"])
        v = self.verdict(self.CAPPED, self.log("[2026-10-31T00:00:00.000Z] [INFO] [0x1] " + self.start("12") + " (C:/build x/MainWindow.cpp:25848)"), self.PROOF)
        self.assertEqual((v["observed"], v["verdict"]), (12, "HONOURED"), "one genuine count with a location suffix still honours")
        # VENUE-TEAM-PARTITION-OFF-F4A-CONTRACT-1 r8 (forced companion of r7 pass 8 A4 on c9c6c02d: a location path holds no second ` (`, so body text can
        # never pass as the path): the same rows with a `(x)` directory read START_RECORD_NOT_EXACT, refused, never HONOURED
        for line in (self.start("12") + " worker_threads= (C:/build (x)/MainWindow.cpp:25848)", self.start("12") + " (C:/build (x)/MainWindow.cpp:25848)"):
            with self.subTest(case=line[-40:]):
                v = self.verdict(self.CAPPED, self.log(line), self.PROOF)
                self.assertEqual((v["observed"], v["verdict"], v["blocks"]), (None, "NOT_HONOURED", True), v)
                self.assertIn("START_RECORD_NOT_EXACT", v["reason"])

    def test_only_a_recognised_failure_terminal_may_omit_the_proof(self) -> None:
        # adversary r1 A1 (2166f68a): a summary with no result, or a result that is not exactly a capture or a known failure terminal, skipped the proof
        # checks and PASSed on the run log alone. Only the runner's own $script:FailureTerminals may omit the proof fields.
        log = self.log(self.start("12"))
        for name, summary in (("no result", {"backend": "cuda", "gpuFramesTotal": 600, "cpuFrames": 0}),
                              ("lower-case capture", {"result": "measurement_captured"}),
                              ("unknown token", {"result": "SOMETHING_ELSE"}),
                              ("non-string result", {"result": 7}),
                              ("lower-case terminal", {"result": "cpu_fallback_detected"})):
            with self.subTest(case=name):
                v = self.verdict(self.CAPPED, log, summary)
                self.assertEqual((v["verdict"], v["blocks"]), ("NOT_HONOURED", True), v)
        for terminal in ("GPU_RECON_FRAMES_ZERO", "CPU_FALLBACK_DETECTED", "CPU_BACKEND_PATH_MISMATCH", "PRESENTMON_UNAVAILABLE"):
            with self.subTest(terminal=terminal):
                v = self.verdict(self.CAPPED, log, {"result": terminal})
                self.assertEqual((v["verdict"], v["blocks"]), ("UNPROVEN", False), v)

    def test_a_leg_that_does_not_ask_never_blocks(self) -> None:
        for spec in ({}, {"generatorArgs": {"unpaced": True}}):
            v = self.verdict(spec, self.log(self.start("16")), {"result": "MEASUREMENT_CAPTURED"})
            self.assertEqual((v["verdict"], v["blocks"]), ("NOT_REQUESTED", False), spec)

    UNCAPPED = {"generatorArgs": {"telemetryArm": "LIGHT"}}
    DONE = {"result": "MEASUREMENT_CAPTURED"}

    @classmethod
    def start_with(cls, workers: str, **env: str) -> str:
        # a start line whose env_<name>= fields say what the app saw of the venue's worker-count variables (every one not named is "unset")
        line = cls.start(workers, env="unset").replace(" env_force_threads=0", " env_force_threads=unset")
        line += " env_force_singlethread=unset env_disable_playback_thread_cap=unset env_omp_num_threads=unset env_disable_raw_uint16_prefetch=unset env_raw_uint16_prefetch_decoders=unset"
        for key, value in env.items():
            marker = f" env_{key}=unset"
            assert marker in line, key
            line = line.replace(marker, f" env_{key}={value}")
        return line

    WORKER_ENV = (("playback_max_threads", "MLVAPP_PLAYBACK_MAX_THREADS"), ("force_threads", "MLVAPP_FORCE_THREADS"),
                  ("force_singlethread", "MLVAPP_FORCE_SINGLETHREAD"), ("disable_playback_thread_cap", "MLVAPP_DISABLE_PLAYBACK_THREAD_CAP"),
                  ("omp_num_threads", "OMP_NUM_THREADS"), ("disable_raw_uint16_prefetch", "MLVAPP_DISABLE_RAW_UINT16_PREFETCH"))

    # The start lines of two recorded legs of this card, byte for byte (Bachelor, build 4f480f19): C dda2ea51, automatic at 16; T12 392add3b, capped at 12.
    REAL_TAIL = ("env_disable_playback_thread_cap=unset env_playback_scale=1 env_hq_mean23=unset env_playback_smoke_telemetry=1 env_playback_scope_interval_ms=unset "
                 "env_omp_num_threads=unset env_disable_raw_uint16_prefetch=unset env_disable_play_start_preroll=unset preview_mode=sharp_smooth env_aggressive_preview=0 "
                 "env_preview_mode=sharp_smooth env_quality_mode=phase3_hq env_gpu_playback_recon=unset env_gpu_playback_recon_texture_present=unset auto_target_fps=30 "
                 "auto_reason_start=warmup_hq env_raw_uint16_prefetch_decoders=unset")
    REAL_HEAD = ("[2026-11-05T06:25:09.095Z] [INFO] [0x1373c] playback_smoke.start session=3 position=0 cut_in=1 cut_out=937 scale_request=1 quality_mode=4 worker_threads={workers} "
                 "start_serial=6 frame_telemetry=1 drop_frame=1 audio=1 scopes=0 zebras=0 file_loaded=1 env_force_threads=unset env_force_singlethread=unset env_playback_max_threads={cap} ")
    REAL_C = REAL_HEAD.format(workers=16, cap="unset") + REAL_TAIL
    REAL_T12 = REAL_HEAD.format(workers=12, cap=12) + REAL_TAIL

    def test_inherited_openmp_count_on_the_unchanged_control_is_refused(self) -> None:
        # CPU-S1-RECON-CHAIN-ATTRIBUTION-1 r4 B1 (opus and fable on 70d55f42). Catalogue row: an unchanged control spec with venue OMP_NUM_THREADS=12 gives INVALID, never
        # PASS. The worker count stays 16 (WorkerThreadCount.h does not read the variable), but libgomp starts at it and :93-94 keeps the smaller, so only the env field shows it.
        for value in ("12", "1", "8"):
            with self.subTest(inherited=value):
                line = self.REAL_C.replace("env_omp_num_threads=unset", f"env_omp_num_threads={value}")
                v = self.verdict(self.UNCAPPED, self.log(line), self.DONE)
                self.assertEqual((v["verdict"], v["blocks"], v["requested"], v["observed"], v["inheritedOverrides"]),
                                 ("INHERITED_WORKER_OVERRIDE", True, None, 16, f"OMP_NUM_THREADS={value}"), v)

    def test_literal_unset_singlethread_is_caught_by_the_openmp_field_it_writes(self) -> None:
        # r4 B2 (sol, opus; the producer's OPEN A1). MLVAPP_FORCE_SINGLETHREAD=unset is true to envTruthy (ForceSingleThread.cpp:15-24), so :55 writes OMP_NUM_THREADS=1 at
        # main.cpp:1868, before any session; the start line logs its own field as the same "unset" an absent variable gets (LogLineField.h:70) and env_omp_num_threads=1.
        # The chain _putenv_s -> qEnvironmentVariable was executed on the toolchain's Qt6Core and msvcrt (r4 probe-qt-env.txt), inherited OMP_NUM_THREADS=12 included.
        line = self.REAL_C.replace("env_omp_num_threads=unset", "env_omp_num_threads=1")
        self.assertIn(" env_force_singlethread=unset ", line)
        v = self.verdict(self.UNCAPPED, self.log(line), self.DONE)
        self.assertEqual((v["verdict"], v["blocks"], v["inheritedOverrides"]), ("INHERITED_WORKER_OVERRIDE", True, "OMP_NUM_THREADS=1"), v)
        # the same value on a capped arm: its worker count honours the cap, and only this field shows OpenMP was forced
        v = self.verdict(self.CAPPED, self.log(self.REAL_T12.replace("env_omp_num_threads=unset", "env_omp_num_threads=1")), self.PROOF)
        self.assertEqual((v["verdict"], v["blocks"], v["observed"], v["inheritedOverrides"]), ("NOT_HONOURED", True, 12, "OMP_NUM_THREADS=1"), v)
        self.assertIn("INHERITED_WORKER_OVERRIDE", v["reason"])

    def test_a_capped_arm_under_an_inherited_openmp_count_is_not_honoured(self) -> None:
        # opus's T12 row: workers 12, OpenMP 8. Reading worker_threads alone, this read HONOURED.
        for value in ("8", "12", "abc"):
            with self.subTest(inherited=value):
                v = self.verdict(self.CAPPED, self.log(self.REAL_T12.replace("env_omp_num_threads=unset", f"env_omp_num_threads={value}")), self.PROOF)
                self.assertEqual((v["verdict"], v["blocks"], v["observed"], v["inheritedOverrides"]), ("NOT_HONOURED", True, 12, f"OMP_NUM_THREADS={value}"), v)
        v = self.verdict(self.CAPPED, self.log(self.REAL_T12.replace("env_omp_num_threads=unset", "env_omp_num_threads=unset env_omp_num_threads=8")), self.PROOF)
        self.assertEqual((v["verdict"], v["blocks"]), ("NOT_HONOURED", True), v)
        self.assertIn("more than once", v["reason"])
        v = self.verdict(self.CAPPED, self.log(self.REAL_T12.replace("env_omp_num_threads=unset", "env_omp_num_threads=8")), {"result": "CPU_FALLBACK_DETECTED"})
        self.assertEqual((v["verdict"], v["blocks"]), ("NOT_HONOURED", True), "a failure terminal is no way around it")

    def test_the_recorded_control_and_capped_arm_stay_clean(self) -> None:
        control = self.verdict(self.UNCAPPED, self.log(self.REAL_C), self.DONE)
        self.assertEqual((control["verdict"], control["blocks"], control["observed"], control["inheritedOverrides"]), ("NOT_REQUESTED", False, None, None), control)
        arm = self.verdict(self.CAPPED, self.log(self.REAL_T12), self.PROOF)
        self.assertEqual((arm["verdict"], arm["blocks"], arm["observed"], arm["inheritedOverrides"]), ("HONOURED", False, 12, None), arm)
        # OMP_NUM_THREADS=0 and =unset: libgomp refuses both and keeps its default (executed, r4 probe-libgomp.txt)
        for value in ("0", "unset"):
            with self.subTest(omp=value):
                line = self.REAL_C.replace("env_omp_num_threads=unset", f"env_omp_num_threads={value}")
                self.assertEqual(self.verdict(self.UNCAPPED, self.log(line), self.DONE)["verdict"], "NOT_REQUESTED")
                line = self.REAL_T12.replace("env_omp_num_threads=unset", f"env_omp_num_threads={value}")
                self.assertEqual(self.verdict(self.CAPPED, self.log(line), self.PROOF)["verdict"], "HONOURED")

    def test_the_prefetch_decoder_count_must_be_the_one_the_spec_names(self) -> None:
        # r4 class census: the third thread count on the start line. The job passes -PreserveExperimentalEnvironment (playback-attr-3-cuda-job.ps1:3001), so the smoke runner's
        # clear does not apply and an inherited value reaches the app. 0 is NOT inert here: video_mlv.c:1356 reads it as one decoder.
        dec = "raw_uint16_prefetch_decoders"
        off = "disable_raw_uint16_prefetch"
        name = "MLVAPP_RAW_UINT16_PREFETCH_DECODERS"
        one = {"generatorArgs": {"rawPrefetchDecoders": 1}}
        none = {"generatorArgs": {"rawPrefetchDecoders": 0}}
        refused = ((self.UNCAPPED, {dec: "1"}, f"{name}=1"), (self.UNCAPPED, {dec: "0"}, f"{name}=0"), (self.UNCAPPED, {dec: "4"}, f"{name}=4"),
                   (self.UNCAPPED, {off: "1"}, "MLVAPP_DISABLE_RAW_UINT16_PREFETCH=1"),
                   (one, {dec: "2"}, f"{name}=2"), (one, {}, f"{name}=unset"), (one, {dec: "1", off: "1"}, "MLVAPP_DISABLE_RAW_UINT16_PREFETCH=1"),
                   (none, {}, "MLVAPP_DISABLE_RAW_UINT16_PREFETCH=unset"), (none, {off: "1", dec: "2"}, f"{name}=2"))
        for spec, env, expected in refused:
            with self.subTest(spec=spec, env=env):
                v = self.verdict(spec, self.log(self.start_with("16", **env)), self.DONE)
                self.assertEqual((v["verdict"], v["blocks"], v["inheritedOverrides"]), ("INHERITED_WORKER_OVERRIDE", True, expected), v)
        for spec, env in ((self.UNCAPPED, {}), (self.UNCAPPED, {off: "0"}), (one, {dec: "1"}), (one, {dec: "1", off: "0"}), (none, {off: "1"})):
            with self.subTest(spec=spec, env=env):
                v = self.verdict(spec, self.log(self.start_with("16", **env)), self.DONE)
                self.assertEqual((v["verdict"], v["blocks"]), ("NOT_REQUESTED", False), v)
        # a build before the fields is not refused, and a capped arm is held to the same rule
        self.assertEqual(self.verdict(one, self.log(self.start("16")), self.DONE)["verdict"], "NOT_REQUESTED")
        v = self.verdict(self.CAPPED, self.log(self.REAL_T12.replace("env_raw_uint16_prefetch_decoders=unset", "env_raw_uint16_prefetch_decoders=1")), self.PROOF)
        self.assertEqual((v["verdict"], v["blocks"], v["inheritedOverrides"]), ("NOT_HONOURED", True, f"{name}=1"), v)
        for key in (dec, off):
            v = self.verdict(self.UNCAPPED, self.log(self.start_with("16") + f" env_{key}=unset"), self.DONE)
            self.assertEqual((v["verdict"], v["blocks"]), ("INHERITED_WORKER_OVERRIDE", True), v)
            self.assertIn("more than once", v["reason"])

    def test_an_inherited_worker_override_on_a_leg_that_names_no_cap_blocks(self) -> None:
        # CPU-S1-RECON-CHAIN-ATTRIBUTION-1 r3 (sol A2 on #754; adversary A1 on 6ffe18f8): a venue MLVAPP_PLAYBACK_MAX_THREADS=12 caps the control exactly as the T12
        # arm's own cap does, and MLVAPP_FORCE_THREADS=12 forces it (bypassing the cap). Before r3 both read NOT_REQUESTED / blocks=false, so the C-versus-T12 pair
        # compared two arms at 12 workers and could stay CLEAN. Every variable src/batch/WorkerThreadCount.h reads for the count is covered, one at a time.
        for key, name in self.WORKER_ENV:
            for value in ("12", "8", "1", "16", "abc"):
                with self.subTest(variable=name, inherited=value):
                    v = self.verdict(self.UNCAPPED, self.log(self.start_with("12" if value == "12" else "8", **{key: value})), self.DONE)
                    self.assertEqual((v["verdict"], v["blocks"], v["requested"], v["inheritedOverrides"]), ("INHERITED_WORKER_OVERRIDE", True, None, f"{name}={value}"), v)
                    self.assertIn(f"{name}={value}", v["reason"])
        v = self.verdict(self.UNCAPPED, self.log(self.start_with("1", force_singlethread="1")), self.DONE)
        self.assertEqual((v["verdict"], v["blocks"], v["observed"]), ("INHERITED_WORKER_OVERRIDE", True, 1), "a forced single thread is no automatic-default arm either")
        v = self.verdict(self.UNCAPPED, self.log(self.start_with("12", playback_max_threads="12", force_threads="12")), self.DONE)
        self.assertEqual(v["inheritedOverrides"], "MLVAPP_PLAYBACK_MAX_THREADS=12 MLVAPP_FORCE_THREADS=12", "every override is named, not the first")

    def test_a_zero_like_value_is_not_trusted_as_inert(self) -> None:
        # adversary A1 on 165d4a30: ForceSingleThread.cpp's envTruthy treats "00", "+0" and "-0" as ON (only 0, false, off, no and empty are off), so a numeric-zero
        # pattern exempted an active override. Only the exact token 0 is inert, for every variable; anything else is named and refused.
        for key, name in self.WORKER_ENV:
            for value in ("00", "+0", "-0", "false", "off", "no", "000"):
                with self.subTest(variable=name, inherited=value):
                    v = self.verdict(self.UNCAPPED, self.log(self.start_with("16", **{key: value})), self.DONE)
                    self.assertEqual((v["verdict"], v["blocks"], v["inheritedOverrides"]), ("INHERITED_WORKER_OVERRIDE", True, f"{name}={value}"), v)

    def test_the_control_and_the_capped_arm_at_the_same_inherited_count_do_not_both_pass(self) -> None:
        # sol's literal cases: unchanged C and T12 specs; venue MLVAPP_PLAYBACK_MAX_THREADS=12 (A2) or MLVAPP_FORCE_THREADS=12 (adversary A1). T12 honours its own
        # cap at 12; the control must not read as the uncapped arm it is meant to be.
        for key in ("playback_max_threads", "force_threads"):
            with self.subTest(variable=key):
                control = self.verdict(self.UNCAPPED, self.log(self.start_with("12", **{key: "12"})), self.DONE)
                arm = self.verdict(self.CAPPED, self.log(self.start_with("12", **{"playback_max_threads": "12", key: "12"})), self.PROOF)
                self.assertEqual((arm["verdict"], arm["blocks"], arm["observed"]), ("HONOURED", False, 12), arm)
                self.assertEqual((control["verdict"], control["blocks"], control["observed"]), ("INHERITED_WORKER_OVERRIDE", True, 12), control)

    def test_the_recorded_pair_shape_stays_clean(self) -> None:
        # the recorded r1/r2 arms (read from the receipts' smoke-run.log): C, P and L auto at worker_threads=16 with the variable unset, T12 at 12 with 12 (its own -Threads 12)
        control = self.verdict(self.UNCAPPED, self.log(self.start("16", env="unset")), self.DONE)
        arm = self.verdict(self.CAPPED, self.log(self.start("12", env="12")), self.PROOF)
        self.assertEqual((control["verdict"], control["blocks"], control["observed"], control["inheritedOverrides"]), ("NOT_REQUESTED", False, None, None), control)
        self.assertEqual((arm["verdict"], arm["blocks"], arm["observed"]), ("HONOURED", False, 12), arm)

    def test_a_leg_that_requested_no_cap_and_saw_none_is_unchanged(self) -> None:
        # no start line, a start line from a build without the fields, every field unset, and every field the exact token 0 (inert under all four of the app's
        # parsers): none of them blocks
        zeros = [self.start_with("16", **{key: "0"}) for key, _ in self.WORKER_ENV]
        for name, log in (("fields unset", self.log(self.start_with("16"))), ("build without the fields", self.log(self.start("16"))),
                          ("no start line", self.log()), ("no log", ""), *((f"zero {i}", self.log(line)) for i, line in enumerate(zeros))):
            with self.subTest(case=name):
                v = self.verdict(self.UNCAPPED, log, self.DONE)
                self.assertEqual((v["verdict"], v["blocks"], v["observed"], v["inheritedOverrides"]), ("NOT_REQUESTED", False, None, None), v)
        v = self.verdict(self.UNCAPPED, self.log(self.start_with("16", playback_max_threads="12").replace("session=3", "session=2")), self.DONE)
        self.assertEqual((v["verdict"], v["blocks"]), ("NOT_REQUESTED", False), "another session's start line is not the measured session's")

    def test_a_duplicated_worker_env_field_on_an_uncapped_leg_is_refused(self) -> None:
        for key, name in self.WORKER_ENV:
            for case, tail in (("same value twice", f" env_{key}=unset"), ("forged after", f" env_{key}=12"), ("empty after", f" env_{key}=")):
                with self.subTest(variable=name, case=case):
                    v = self.verdict(self.UNCAPPED, self.log(self.start_with("16") + tail), self.DONE)
                    self.assertEqual((v["verdict"], v["blocks"]), ("INHERITED_WORKER_OVERRIDE", True), v)
                    self.assertIn("more than once", v["reason"])
                    self.assertIn(name, v["reason"])

    def test_the_runner_and_the_validator_both_gate_on_it(self) -> None:
        module = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        self.assertIn("$workerThreadsVerdict = Get-DvWorkerThreadsEvidence -Spec $spec -LogText $ev.logText -Summary $ev.summary", module)
        self.assertIn('if ($workerThreadsVerdict.blocks) { $invalid.Add("WORKER_THREADS_NOT_HONOURED:', module)
        runner = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        self.assertIn("$workerThreadsVerdict = Get-DvWorkerThreadsEvidence -Spec $spec -LogText $runLogText -Summary $summary", runner)
        self.assertIn("WORKER_THREADS_NOT_HONOURED", runner)


THREADS_STUB_GENERATOR = STUB_GENERATOR.replace(PARAMS_ANCHOR, "$AutomationSettingsDir,$GpuPreLaunches,$PlaybackMaxThreads)")


@requires_windows_pwsh
class PlaybackMaxThreadsRunnerTests(RunnerHarness, unittest.TestCase):
    """The full runner path (offline test mode, stub generator and job artifacts): the key is mapped, and the leg's outcome is gated on the proof."""

    PROOF = PlaybackWorkerThreadsEvidenceTests.PROOF

    def setUp(self) -> None:
        self.assertEqual(STUB_GENERATOR.count(PARAMS_ANCHOR), 1, "the stub generator's param list moved")
        self.make_harness()
        self.gen.write_text(THREADS_STUB_GENERATOR, encoding="utf-8")

    def spec_with(self, args: dict | None, leg_id: str) -> Path:
        path = self.write_spec(leg_id=leg_id)
        spec = json.loads(path.read_text(encoding="utf-8"))
        if args is not None:
            spec["generatorArgs"] = args
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def leg(self, args: dict | None, leg_id: str, workers: str | None, summary: dict | None, env: str | None = None) -> dict:
        start = [PlaybackWorkerThreadsEvidenceTests.start(workers, env=env)] if workers is not None else []
        self.write_artifacts(summary=summary, extra_log_lines=start)
        proc, receipt, _ = self.run_leg("ultra-magnus", self.spec_with(args, leg_id), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-2000:] + proc.stderr[-2000:])
        return receipt

    def test_the_key_is_mapped_and_an_absent_key_maps_nothing(self) -> None:
        self.leg({"playbackMaxThreads": 12}, "mt-mapped", "12", self.PROOF)
        self.assertIn("PlaybackMaxThreads=12", self.generator_calls()[-1])
        self.leg(None, "mt-absent", "16", None)
        self.assertNotIn("PlaybackMaxThreads=", self.generator_calls()[-1])

    def test_an_honoured_cap_passes_and_the_receipt_says_so(self) -> None:
        receipt = self.leg({"playbackMaxThreads": 12}, "mt-ok", "12", self.PROOF)
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertEqual((receipt["workerThreads"]["requested"], receipt["workerThreads"]["observed"], receipt["workerThreads"]["verdict"]), (12, 12, "HONOURED"))

    def test_a_mismatched_receipt_is_invalid_worker_threads_not_honoured(self) -> None:
        receipt = self.leg({"playbackMaxThreads": 12}, "mt-16", "16", dict(self.PROOF, playbackWorkerThreadsRead=16))
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        self.assertIn("WORKER_THREADS_NOT_HONOURED", receipt["outcomeDetail"])
        self.assertEqual(receipt["workerThreads"]["verdict"], "NOT_HONOURED")

    def test_an_unreadable_receipt_is_invalid_never_pass(self) -> None:
        receipt = self.leg({"playbackMaxThreads": 12}, "mt-none", None, {"playbackMaxThreadsRequested": 12})
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        self.assertIn("WORKER_THREADS_NOT_HONOURED", receipt["outcomeDetail"])

    def test_a_leg_without_the_key_is_unchanged(self) -> None:
        receipt = self.leg(None, "mt-legacy", "16", None)
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertNotIn("workerThreads", receipt)
        receipt = self.leg(None, "mt-legacy-unset", "16", None, env="unset")
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertNotIn("workerThreads", receipt)

    def test_a_leg_without_the_key_that_ran_under_an_inherited_cap_is_invalid(self) -> None:
        # CPU-S1-RECON-CHAIN-ATTRIBUTION-1 r3 (sol A2 on #754): the control that inherited the venue's cap is a typed INVALID naming it, never a PASS.
        for env in ("12", "8"):
            with self.subTest(inherited=env):
                receipt = self.leg(None, f"mt-inherited-{env}", env, None, env=env)
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn("INHERITED_WORKER_OVERRIDE", receipt["outcomeDetail"])
                self.assertIn(f"MLVAPP_PLAYBACK_MAX_THREADS={env}", receipt["outcomeDetail"])
                self.assertNotIn("workerThreads", receipt, "the block exists only for a leg whose spec names a cap")
        receipt = self.leg({"playbackMaxThreads": 12}, "mt-capped-with-env", "12", self.PROOF, env="12")
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])

    def test_the_openmp_count_gates_the_runner_too(self) -> None:
        # r4 B1 and B2 through Invoke-VenueLeg:973-975: PASS becomes a typed INVALID naming the variable. The literal-unset input is the row whose own field reads "unset".
        evidence = PlaybackWorkerThreadsEvidenceTests
        for name, value in (("omp12", "12"), ("omp1", "1")):
            with self.subTest(case=name):
                self.write_artifacts(summary=None, extra_log_lines=[evidence.REAL_C.replace("env_omp_num_threads=unset", f"env_omp_num_threads={value}")])
                proc, receipt, _ = self.run_leg("ultra-magnus", self.spec_with(None, f"mt-{name}"), extra=["-Backend", "cpu"])
                self.assertIsNotNone(receipt, proc.stdout[-2000:] + proc.stderr[-2000:])
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn("INHERITED_WORKER_OVERRIDE", receipt["outcomeDetail"])
                self.assertIn(f"OMP_NUM_THREADS={value}", receipt["outcomeDetail"])
        self.write_artifacts(summary=None, extra_log_lines=[evidence.REAL_C])
        proc, receipt, _ = self.run_leg("ultra-magnus", self.spec_with(None, "mt-real-c"), extra=["-Backend", "cpu"])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])


class PlaybackMaxThreadsSpecTests(unittest.TestCase):
    def setUp(self) -> None:
        try:
            import jsonschema  # noqa: F401
        except ImportError:
            self.skipTest("jsonschema is not installed")
        self.schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))

    def test_each_new_leg_is_its_source_plus_only_the_cap_of_12(self) -> None:
        import jsonschema
        for rel, source_rel in THREADS_LEGS.items():
            with self.subTest(leg=rel):
                spec = json.loads((DV / rel).read_text(encoding="utf-8"))
                source = json.loads((DV / source_rel).read_text(encoding="utf-8"))
                jsonschema.validate(spec, self.schema)
                self.assertEqual(spec["legId"], Path(rel).stem)
                self.assertEqual(spec["generatorArgs"].get("playbackMaxThreads"), 12)
                self.assertTrue(spec["generatorArgs"]["forceLookAssist"], "Look Assist stays on, as in the source (D4b)")
                want = json.loads(json.dumps(source))
                want["legId"] = spec["legId"]
                want["generatorArgs"]["playbackMaxThreads"] = 12
                self.assertEqual(spec, want)

    def test_the_schema_accepts_1_to_20_and_refuses_the_rest(self) -> None:
        # PLAYBACK-CPU-OMP-CAP-ABOVE-16-1: the bound is the venue's 20 logical CPUs (20 accepted, 21 refused); 16 stays accepted.
        import jsonschema
        spec = json.loads((DV / next(iter(THREADS_LEGS))).read_text(encoding="utf-8"))
        for n in (1, 16, 20):
            with self.subTest(n=n):
                jsonschema.validate(dict(spec, generatorArgs=dict(spec["generatorArgs"], playbackMaxThreads=n)), self.schema)
        for bad in (0, 21, -1, "12", 12.5, True):
            with self.subTest(bad=bad), self.assertRaises(jsonschema.ValidationError):
                jsonschema.validate(dict(spec, generatorArgs=dict(spec["generatorArgs"], playbackMaxThreads=bad)), self.schema)


if __name__ == "__main__":
    unittest.main()
