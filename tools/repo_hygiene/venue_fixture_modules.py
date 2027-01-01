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
# a clock this fixture controls: it reads 0 until the child has added bytes to its marker file, and real time from then on. The product's cap logic is the code under test and is
# unchanged; only its two module-private seams (VenueChain.psm1 New-VenueBoundedClock, Wait-VenueBoundedExit) are replaced, in the process of a scratch runner copy.
# CAP_GUARD_SEC only ends a hang: a child that neither writes its marker nor exits is cut then, with a TEST_CAP_GUARD line on stderr, and the row fails on its missing marker.
CAP_GUARD_SEC = 240
CHAIN_MODULE_READY = "[void](& (Get-Module VenueChain) { Initialize-VenueBoundedJobType })\n"
_CAP_AT_MARKER = r"""& (Get-Module VenueChain) { param($MarkerPath, $GuardSec)   # TEST FIXTURE: the cap starts when the child has written its marker
    $script:TestCapMarker = $MarkerPath; $script:TestCapGuardSec = $GuardSec
    function script:Get-TestCapMarkerLength { $f = [IO.FileInfo]::new($script:TestCapMarker); if ($f.Exists) { $f.Length } else { 0 } }   # no handle is opened: the child's own append is never refused
    function script:New-VenueBoundedClock {
        $c = [pscustomobject]@{ before = (Get-TestCapMarkerLength); launched = [Diagnostics.Stopwatch]::StartNew(); cap = $null }
        Add-Member -InputObject $c -MemberType ScriptProperty -Name Elapsed -Value {
            if ($null -eq $this.cap) {
                if ((Get-TestCapMarkerLength) -le $this.before) {
                    if ($this.launched.Elapsed.TotalSeconds -lt $script:TestCapGuardSec) { return [TimeSpan]::Zero }
                    [Console]::Error.WriteLine("TEST_CAP_GUARD the child neither wrote its marker nor ended in $($script:TestCapGuardSec) s: $($script:TestCapMarker)")
                }
                $this.cap = [Diagnostics.Stopwatch]::StartNew()
            }
            $this.cap.Elapsed
        }
        $c
    }
    function script:Wait-VenueBoundedExit { param($Process, [scriptblock]$Clock, [double]$BoundMs)
        while ($true) { if ([double](& $Clock) -ge $BoundMs) { return $false }; if ($Process.WaitForExit(25)) { return $true } }
    }
} '@@MARKER@@' @@GUARD@@
"""


def cap_starts_at_marker(marker: Path) -> str:
    """The PowerShell statement that puts every later Invoke-VenueBoundedProcess call of its process on a clock that starts when `marker` grows (run it after VenueChain.psm1 is imported)."""
    return _CAP_AT_MARKER.replace("@@MARKER@@", str(marker).replace("'", "''")).replace("@@GUARD@@", str(CAP_GUARD_SEC))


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
