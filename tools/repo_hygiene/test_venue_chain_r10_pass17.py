"""VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r10: adversary pass 17 (on a0482ad5) A1, A2 and A4, driven on the production function text (no venue, no playback).

A1: the transcript kind worker published '#KIND_READ_COMPLETE' without a final clock sample, so a last lookup that started before -DeadlineUtc and returned after it was
    accepted as OK by a caller whose clock stepped back. It now samples the clock after the loop: such an answer is '#KIND_READ_CUT_DEADLINE'.
A2: the baseline's deferred transcript copy wrote after its native pin returned, even when the pin answered after the copy's grant (its last grant check is before the
    final-path metadata stage). The write now starts only inside the grant; a late pin is REFUSED kind=late and no text is written.
A4: a wait slice was rounded UP to a 1 ms floor, so a room under 1 ms waited past the grant or the UTC room. It is rounded down now; a room under 1 ms is no slice (0).
"""
from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DV = ROOT / "tools" / "profiling" / "dual-venue"
RUNNER = DV / "Invoke-VenueChain.ps1"
BASELINE = DV / "Invoke-VenueBaseline.ps1"
PWSH = shutil.which("pwsh")


def pwsh(command: str) -> str:
    r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command], capture_output=True, text=True, timeout=180)
    return r.stdout + r.stderr


@unittest.skipUnless(PWSH, "pwsh is required")
class Pass17Tests(unittest.TestCase):
    def setUp(self) -> None:
        self.d = Path(tempfile.mkdtemp(prefix="r10p17-"))
        self.addCleanup(lambda: shutil.rmtree(self.d, ignore_errors=True))

    def test_a4_a_wait_slice_never_exceeds_the_room_left(self) -> None:
        out = pwsh(
            f"$tok = $null; $perr = $null; $ast = [System.Management.Automation.Language.Parser]::ParseFile('{RUNNER}', [ref]$tok, [ref]$perr); "
            "$f = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Get-TranscriptWaitSliceMs' }, $true); . ([scriptblock]::Create($f.Extent.Text)); "
            "$t = [datetime]::new(2026, 12, 19, 12, 0, 0, [DateTimeKind]::Utc); $far = $t.AddHours(1); "
            "$g = Get-TranscriptWaitSliceMs 30.0 29.9996 $t $far; $u = Get-TranscriptWaitSliceMs 30.0 0.0 $t $t.AddSeconds(2.0004); "
            "$c1 = Get-TranscriptWaitSliceMs 30.0 29.9985 $t $far; $c2 = Get-TranscriptWaitSliceMs 30.0 0.0 $t $far; $c3 = Get-TranscriptWaitSliceMs 30.0 29.5 $t $far; "
            "\"grant=$g utc=$u c1=$c1 c2=$c2 c3=$c3\"")
        self.assertIn("grant=0 utc=0 c1=1 c2=50 c3=50", out, "old: grant=1 utc=1 (a 1 ms wait past 0.4 ms of room)\n" + out)

    def test_a1_a_last_lookup_that_returns_past_the_deadline_is_the_deadline_cut(self) -> None:
        text = RUNNER.read_text(encoding="utf-8")
        anchor = "            $a = [IO.File]::GetAttributes($p)\n"
        self.assertEqual(text.count(anchor), 1, "mutation anchor changed")
        out = pwsh(
            f"$tok = $null; $perr = $null; $ast = [System.Management.Automation.Language.Parser]::ParseFile('{RUNNER}', [ref]$tok, [ref]$perr); "
            "$a = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.AssignmentStatementAst] -and $x.Left.Extent.Text -eq '$transcriptKindScript' }, $true); "
            "$body = $a.Right.Extent.Text.Trim().TrimStart('{').TrimEnd('}'); "
            "$slow = [scriptblock]::Create($body.Replace('$a = [IO.File]::GetAttributes($p)', '[Threading.Thread]::Sleep(400); $a = [IO.File]::GetAttributes($p)')); "
            "$g = [hashtable]::Synchronized(@{ t0 = [Diagnostics.Stopwatch]::GetTimestamp(); bound = 30.0; stop = $false }); "
            f"$late = @(& $slow ([string[]]@('{self.d / 'a.txt'}')) ([DateTime]::UtcNow.AddMilliseconds(150).Ticks) $g)[-1]; "
            f"$ok = @(& $slow ([string[]]@('{self.d / 'a.txt'}')) ([DateTime]::UtcNow.AddHours(1).Ticks) $g)[-1]; "
            "\"late=$late ok=$ok\"")
        self.assertIn("late=#KIND_READ_CUT_DEADLINE ok=#KIND_READ_COMPLETE", out, "old: late=#KIND_READ_COMPLETE\n" + out)

    # r10 (adversary pass 18 A2): the copy worker's pin is the Windows-only kernel32 native (VenueLegSpecPreflight.psm1), so this test runs only on Windows
    @unittest.skipIf(sys.platform != "win32", "the native pin is Windows-only")
    def test_a2_a_copy_whose_pin_answers_after_its_grant_writes_nothing(self) -> None:
        text = BASELINE.read_text(encoding="utf-8")
        pin = "$rc = [VenueLegSpecNative]::PinFinalBy($P, [string[]]@(), $QpcEnd, $UtcEnd, [ref]$h, [ref]$pp, [ref]$e)"
        self.assertEqual(text.count(pin), 1, "mutation anchor changed")
        late, ok = self.d / "late.txt", self.d / "ok.txt"
        out = pwsh(
            f"Import-Module '{DV / 'VenueLegSpecPreflight.psm1'}' -Force -DisableNameChecking; "
            f"$tok = $null; $perr = $null; $ast = [System.Management.Automation.Language.Parser]::ParseFile('{BASELINE}', [ref]$tok, [ref]$perr); "
            "$fn = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and ($x.Name -eq 'Write-ChainTranscriptCopy' -or $x.Name -eq 'Invoke-BoundedChain') -and $x.Extent.Text.Contains('PinFinalBy') }, $true); "
            "$sbx = $fn.Find({ param($x) $x -is [System.Management.Automation.Language.ScriptBlockExpressionAst] -and $x.Extent.Text.Contains('PinFinalBy') }, $true); "
            "$body = $sbx.Extent.Text.Trim().Substring(1); $body = $body.Substring(0, $body.Length - 1); "
            f"$w = [scriptblock]::Create($body.Replace('{pin}', '{pin}; [Threading.Thread]::Sleep(1200)')); "
            "$f = [Diagnostics.Stopwatch]::Frequency; "
            f"$r1 = & $w '{late}' 'TEXT' ([Diagnostics.Stopwatch]::GetTimestamp() + $f) ([DateTime]::UtcNow.AddHours(1).Ticks); "
            f"$r2 = & $w '{ok}' 'TEXT' ([Diagnostics.Stopwatch]::GetTimestamp() + 60 * $f) ([DateTime]::UtcNow.AddHours(1).Ticks); "
            f"$t1 = if (Test-Path -LiteralPath '{late}') {{ [IO.File]::ReadAllText('{late}') }} else {{ '' }}; $t2 = [IO.File]::ReadAllText('{ok}'); "
            "\"r1=$($r1 -like 'REFUSED*kind=late*') t1=[$t1] r2=$r2 t2=[$t2]\"")
        self.assertIn("r1=True t1=[] r2=WRITTEN t2=[TEXT]", out, "old: r1=False t1=[TEXT] (written after the grant)\n" + out)


if __name__ == "__main__":
    unittest.main()
