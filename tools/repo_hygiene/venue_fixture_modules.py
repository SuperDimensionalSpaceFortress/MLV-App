"""Scratch copies of the dual-venue PowerShell modules for the mutation fixtures (BACHELOR-THERMAL-GATE-WAIT-1 r14, CI-B1).

A mutation fixture copies one module (or the chain runner) into a temp dir with ONE line changed. Every sibling that file imports from its own directory
(`Import-Module (Join-Path $PSScriptRoot 'X.psm1')`, `$here` in the runner) must come along, or the import stops the run before the mutation under test and the
assertion fails for the wrong reason (hosted Tests run 41099141103: VenueChain.psm1 imports VenueRawJson.psm1). The sibling set is DERIVED from the source text,
transitively, never listed by hand, so the next sibling a module imports is copied without touching a fixture.

VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r5 (hosted Tests run 43580040634): a module may also READ a module of a neighbouring tools/profiling folder
(`Join-Path $PSScriptRoot '..\\bachelor\\AttrCudaArtifacts.psm1'`: VenueChain.psm1 reads the claim-shape predicate's text from it). Those are derived the same way
(cross_tree_modules) and copied to the same relative place beside the scratch dir, or the staged-manifest read fails before the behaviour under test.
"""
from __future__ import annotations

import re
import shutil
from pathlib import Path

_SIBLING_IMPORT = re.compile(r"^\s*Import-Module\s+\(Join-Path\s+\$(?:PSScriptRoot|here)\s+'([^']+\.psm1)'\)", re.MULTILINE)
# a module of a NEIGHBOURING folder, by a relative path that climbs one level: '..\<folder>\<name>.psm1' (imported or read as text)
_CROSS_TREE_MODULE = re.compile(r"Join-Path\s+\$(?:PSScriptRoot|here)\s+'(\.\.\\[A-Za-z0-9_.-]+\\[A-Za-z0-9_.-]+\.psm1)'")
# a JSON data file a module reads from its OWN folder ('venues.json': DualVenueRunner.psm1 Test-DvLocalReceiptRoot). VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 r13 (adversary
# r12 A2): the runners now refuse when the leg's default strip folder cannot be derived, and a scratch copy with no venue table beside it cannot derive it.
_SIBLING_DATA = re.compile(r"Join-Path\s+\$(?:PSScriptRoot|here)\s+'([A-Za-z0-9_.-]+\.json)'")


# CI-FLAKE-VENUE-CHAIN-REAL-LEG-10S-CAP-1: a row that needs its real child cut AFTER the child did something (printed its job id, submitted) cannot give the cap a fixed number of
# seconds from the launch: on a busy host pwsh alone outlasts it and the child is cut before the event (hosted run 53127902246: a 10 s cap, no submit). The cap of such a row runs on
# a clock this fixture controls: it stands at 0 until the child has added bytes to its marker file, and then steps to exactly the bound the product waits for (adversary A2: no real
# second is in the cap, so neither a late look at the marker nor the poll can lengthen or shorten it). The product's cap logic is the code under test and is unchanged; only its two
# module-private seams (VenueChain.psm1 New-VenueBoundedClock, Wait-VenueBoundedExit) are replaced, in the process of a scratch runner copy.
# CAP_GUARD_SEC (real time) only ends a hang: when a child has neither written its marker nor exited by then, the clock steps to the bound too, so the product's own kill and job cleanup
# end it, and the wrapper below turns that result into a THROW: the chain never records the TIMEOUT the row asks for. The guard is read AFTER each look at the marker or the exit, so an
# event that is first seen past the guard is the guard's, never the row's (adversary A3; pass 3 A2, A3). What the clock has seen once it keeps for the rest of the call (pass 3 A1).
# The marker means "cut me now": a child that writes it must then hang, and a child that is to end by itself must not write it.
# r3 (sol r2 blockers 1, 2): real seconds are out of the cap, so the fixture pins the two things the real cap used to stand for. The caller must ask for the row's own cap on every call,
# a later offer included (TEST_CAP_ASKED, before anything is launched); and a child the clock cut must be CONFIRMED killed by the product (TEST_CAP_KILL_UNCONFIRMED). So that a healthy
# kill confirms on a loaded host too, the product's job proof is compiled before any call (without it the kill is proved from a process listing that a busy host cannot read in time).
CAP_GUARD_SEC = 240
CHAIN_MODULE_READY = "[void](& (Get-Module VenueChain) { Initialize-VenueBoundedJobType })\n"
_CAP_AT_MARKER = r"""& (Get-Module VenueChain) { param($MarkerPath, $GuardSec)   # TEST FIXTURE: the cap passes when the child has written its marker
    $script:TestCapMarker = $MarkerPath; $script:TestCapGuardSec = $GuardSec
    [void](Initialize-VenueBoundedJobType); if ($script:VenueBoundedJobCompile) { [void]$script:VenueBoundedJobCompile.async.AsyncWaitHandle.WaitOne(60000) }   # the job proof is ready before any call
    if (-not (Test-VenueBoundedJobReady)) { throw "TEST_CAP_NO_JOB_PROOF the product's job proof is not ready after 60 s: no child is started under the marker clock" }
    function script:Get-TestCapMarkerLength { $f = [IO.FileInfo]::new($script:TestCapMarker); if ($f.Exists) { $f.Length } else { 0 } }   # no handle is opened: the child's own append is never refused
    function script:New-VenueBoundedClock {
        $c = [pscustomobject]@{ nowMs = 0.0; before = (Get-TestCapMarkerLength); launched = [Diagnostics.Stopwatch]::StartNew(); spoke = $false; guardHit = $false; process = $null }
        Add-Member -InputObject $c -MemberType ScriptProperty -Name Elapsed -Value { [TimeSpan]::FromMilliseconds($this.nowMs) }
        $script:TestCapClock = $c
        $c
    }
    function script:Wait-VenueBoundedExit { param($Process, [scriptblock]$Clock, [double]$BoundMs)
        $c = $script:TestCapClock; $c.process = $Process
        while ($true) {
            $ended = $false
            if (-not $c.spoke -and -not $c.guardHit) {
                $grown = (Get-TestCapMarkerLength) -gt $c.before
                if (-not $grown) { $ended = $Process.WaitForExit(25) }
                if ($c.launched.Elapsed.TotalSeconds -ge $script:TestCapGuardSec) { $c.guardHit = $true } elseif ($grown) { $c.spoke = $true } elseif ($ended) { return $true }
            }
            if ($c.spoke -or $c.guardHit) { $c.nowMs = [Math]::Max($c.nowMs, $BoundMs); return $false }
        }
    }
} '%s' %d
function Invoke-VenueBoundedProcess {   # TEST FIXTURE: the product's call, for the row's own cap only, whose result is an error when the guard ended the child or a cut child's kill is unconfirmed
    param($FilePath, $ArgumentList, [int]$TimeoutSec, $CleanupWaitMs)   # bound as the product binds it: $true is 1 s, not "equal to 5"
    if ($TimeoutSec -ne %d) { throw "TEST_CAP_ASKED the row's cap is %d s and the caller asked for $TimeoutSec s" }
    $r = VenueChain\Invoke-VenueBoundedProcess @PSBoundParameters
    & (Get-Module VenueChain) { param($r)
        if ($script:TestCapClock.guardHit) { throw "TEST_CAP_GUARD the child neither wrote its marker nor ended in $($script:TestCapGuardSec) s (killConfirmed=$($r.killConfirmed)): $($script:TestCapMarker)" }
        if ($script:TestCapClock.spoke -and $r.killConfirmed -ne $true) { throw "TEST_CAP_KILL_UNCONFIRMED the child was cut at its marker and the product could not confirm the kill: $($script:TestCapMarker)" }
    } $r
    $r
}
"""


def cap_starts_at_marker(marker: Path, cap_sec: int = 5) -> str:
    """The PowerShell statements that put every later Invoke-VenueBoundedProcess call of their script on a clock that reaches the cap when `marker` grows (run them after VenueChain.psm1 is
    imported, in the scope that makes the call). `cap_sec` is the cap every such call must ask for. Use 5 s or more: under 5 s the product lists the processes before the kill, out of the same
    15 s cleanup budget the child's output is read in, and it uses no job proof."""
    # each character PowerShell reads as a single quote is doubled
    quoted = str(marker).replace("'", "''").replace("\u2018", "\u2018\u2018").replace("\u2019", "\u2019\u2019").replace("\u201a", "\u201a\u201a").replace("\u201b", "\u201b\u201b")
    return _CAP_AT_MARKER % (quoted, CAP_GUARD_SEC, cap_sec, cap_sec)


def edit_copy(copy: Path, old: str, new: str) -> Path:
    """Replace `old`, which must occur exactly once, in a scratch copy. Returns the copy."""
    text = copy.read_text(encoding="utf-8")
    if text.count(old) != 1:
        raise AssertionError(f"edit anchor must occur exactly once in {copy.name}, found {text.count(old)}: {old!r}")
    copy.write_text(text.replace(old, new), encoding="utf-8")
    return copy


def sibling_modules(source: Path) -> list[Path]:
    """The modules `source` imports from its own directory, transitively (source itself excluded), in first-seen order."""
    found: list[Path] = []
    pending = [source]
    while pending:
        current = pending.pop(0)
        for name in _SIBLING_IMPORT.findall(current.read_text(encoding="utf-8")):
            sibling = source.parent / name
            if sibling != source and sibling not in found:
                found.append(sibling)
                pending.append(sibling)
    return found


def cross_tree_modules(source: Path) -> list[str]:
    """The '..\\<folder>\\<name>.psm1' paths `source` and its siblings import or read, relative to `source`'s folder, in first-seen order."""
    found: list[str] = []
    for current in [source, *sibling_modules(source)]:
        for rel in _CROSS_TREE_MODULE.findall(current.read_text(encoding="utf-8")):
            if rel not in found:
                found.append(rel)
    return found


def copy_cross_tree_modules(source: Path, dest_dir: Path) -> list[Path]:
    """Copy every cross_tree_modules(source) file to the same path relative to `dest_dir` (a '..\\bachelor\\X.psm1' read lands in dest_dir.parent/bachelor). Returns the copies."""
    copies: list[Path] = []
    for rel in cross_tree_modules(source):
        parts = rel.split("\\")
        real = source.parent.joinpath(*parts).resolve()
        copy = dest_dir.joinpath(*parts).resolve()
        copy.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(real, copy)
        copies.append(copy)
    return copies


def copy_with_siblings(source: Path, dest_dir: Path, text: str | None = None) -> Path:
    """Copy `source` into `dest_dir` (its text replaced by `text` when given) with every sibling module it imports, byte for byte, and every
    neighbouring-folder module it reads (copy_cross_tree_modules: written beside `dest_dir`, so give it a dir of its own). Returns the copy of `source`."""
    dest_dir.mkdir(parents=True, exist_ok=True)
    for sibling in sibling_modules(source):
        shutil.copy2(sibling, dest_dir / sibling.name)
    for current in [source, *sibling_modules(source)]:   # r13: the data files they read beside themselves, when the source folder has them
        for name in _SIBLING_DATA.findall(current.read_text(encoding="utf-8")):
            if (source.parent / name).is_file() and not (dest_dir / name).exists():
                shutil.copy2(source.parent / name, dest_dir / name)
    copy_cross_tree_modules(source, dest_dir)
    copy = dest_dir / source.name
    if text is None:
        shutil.copy2(source, copy)
    else:
        copy.write_text(text, encoding="utf-8")
    return copy
