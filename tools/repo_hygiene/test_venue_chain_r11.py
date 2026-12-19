"""VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r11: adversary pass 18 (on dd3dae53) A1, A3 and A4, driven on the production function text (no venue, no playback).

A3: a transcript worker that saw the deadline and emitted its cut, then paused before its async completion, was still running at the caller's IsCompleted check, so the
    caller abandoned it unread and a full 30 s grant made the deadline's cut the cap's TIMEOUT (kind=unanswered, exit 2; the baseline read USAGE). The worker now writes
    its cause into the synchronized grant ($G.cut = 'deadline') BEFORE it emits the marker, and every caller reads $G whether or not the worker completed.
A4: the baseline's kind worker had a UTC check only, so a worker whose grant expired while its caller was descheduled started the next backend's lookup; the late copy
    worker started the native folder resolution, then an attribute lookup after rc 4. The kind worker checks a monotonic grant (Invoke-Bounded -Grant) before every
    lookup, PinFinalBy checks its grant before the folder lookup, and a copy worker whose pin answered rc 4 (or whose grant ended) starts no attribute lookup.
A1: the chain accepted any -QuietMaxWaitSec, and the unconditional ticket helper (VenueChain.psm1 Get-VenueTicketProbeStaleSec, ValidateRange(0, 86400)) refused -1 or
    86401 AFTER a decided TRANSCRIPT_PATH_REFUSED stop, before its CHAIN_RESULT. The chain's parameter now carries the helper's range.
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
CHAIN_MOD = DV / "VenueChain.psm1"
PREFLIGHT = DV / "VenueLegSpecPreflight.psm1"
PWSH = shutil.which("pwsh")

AST = "$tok = $null; $perr = $null; $ast = [System.Management.Automation.Language.Parser]::ParseFile('{0}', [ref]$tok, [ref]$perr); "
FN = "$ast.Find({{ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq '{0}' }}, $true).Extent.Text"


def pwsh(command: str) -> str:
    r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command], capture_output=True, text=True, timeout=180)
    return r.stdout + r.stderr


def define(*names: str) -> str:
    # dot-source each named function of the runner from its own text
    return "".join(f". ([scriptblock]::Create({FN.format(n)})); " for n in names)


@unittest.skipUnless(PWSH, "pwsh is required")
class R11Pass18Tests(unittest.TestCase):
    def setUp(self) -> None:
        self.d = Path(tempfile.mkdtemp(prefix="r11p18-"))
        self.addCleanup(lambda: shutil.rmtree(self.d, ignore_errors=True))

    def test_a3_a_kind_worker_paused_after_its_deadline_cut_keeps_the_cause(self) -> None:
        # the worker sees -DeadlineUtc passed (its NotAfterTicks is 1), emits the cut and then pauses 4 s before completing; the caller's deadline is an hour away and its
        # grant (1 s) is the full -CapSec, so only the worker's own cause can make this DEADLINE (old: TIMEOUT, the kind=unanswered refusal)
        text = RUNNER.read_text(encoding="utf-8")
        self.assertEqual(text.count("'#KIND_READ_CUT_DEADLINE'; break"), 1, "mutation anchor changed")
        names = ["Get-TranscriptKindAnswerState", "Get-TranscriptAnswerStateAt", "Get-TranscriptAnswerStateNow", "Get-TranscriptCutStateAt", "Get-TranscriptCutStateNow",
                 "Get-TranscriptWaitSliceMs", "Wait-TranscriptAnswer", "Wait-TranscriptWorker"]
        out = pwsh(
            f"Import-Module '{PREFLIGHT}' -Force -DisableNameChecking; Import-Module '{CHAIN_MOD}' -Force -DisableNameChecking; " + AST.format(RUNNER) + define(*names)
            + "if ($ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Get-TranscriptAbandonedState' }, $true)) { "
            + define("Get-TranscriptAbandonedState") + "}; "
            "$a = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.AssignmentStatementAst] -and $x.Left.Extent.Text -eq '$transcriptKindScript' }, $true); "
            "$body = $a.Right.Extent.Text.Trim().TrimStart('{').TrimEnd('}'); "
            "$script:transcriptKindScript = [scriptblock]::Create($body.Replace(\"'#KIND_READ_CUT_DEADLINE'; break\", \"'#KIND_READ_CUT_DEADLINE'; [Threading.Thread]::Sleep(4000); break\")); "
            + f"$fn = {FN.format('Get-TranscriptRefusalsWithin')}; "
            "if (-not $fn.Contains('AddArgument([long]$deadline.Ticks)')) { 'ANCHOR-MISSING' }; "
            ". ([scriptblock]::Create($fn.Replace('AddArgument([long]$deadline.Ticks)', 'AddArgument([long]1)'))); "
            "$deadline = [DateTime]::UtcNow.AddHours(1); "
            f"$r = Get-TranscriptRefusalsWithin ([string[]]@('{self.d / 'a.txt'}')) 1.0; \"state=$($r.state)\"")
        self.assertNotIn("ANCHOR-MISSING", out)
        self.assertIn("state=DEADLINE", out, "old: state=TIMEOUT (the worker's own deadline cut was abandoned unread)\n" + out)

    @unittest.skipIf(sys.platform != "win32", "the transcript pin is Windows-only")
    def test_a3_a_pin_worker_paused_after_its_deadline_cut_keeps_the_cause(self) -> None:
        text = RUNNER.read_text(encoding="utf-8")
        self.assertEqual(text.count("if ($late -or $G.stop -or"), 1, "mutation anchor changed")
        names = ["Get-TranscriptKindAnswerState", "Get-TranscriptAnswerStateAt", "Get-TranscriptAnswerStateNow", "Get-TranscriptCutStateAt", "Get-TranscriptCutStateNow",
                 "Get-TranscriptWaitSliceMs", "Wait-TranscriptAnswer", "Wait-TranscriptWorker"]
        out = pwsh(
            f"Import-Module '{PREFLIGHT}' -Force -DisableNameChecking; Import-Module '{CHAIN_MOD}' -Force -DisableNameChecking; " + AST.format(RUNNER) + define(*names)
            + "if ($ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Get-TranscriptAbandonedState' }, $true)) { "
            + define("Get-TranscriptAbandonedState") + "}; "
            "$a = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.AssignmentStatementAst] -and $x.Left.Extent.Text -eq '$transcriptPinScript' }, $true); "
            "$body = $a.Right.Extent.Text.Trim().TrimStart('{').TrimEnd('}'); "
            "$script:transcriptPinScript = [scriptblock]::Create($body.Replace('if ($late -or $G.stop -or', 'if ($late) { [Threading.Thread]::Sleep(4000) }; if ($late -or $G.stop -or')); "
            "$script:TranscriptDeadline = 'DEADLINE'; "
            + f"$fn = {FN.format('Lock-TranscriptName')}; "
            "if (-not $fn.Contains('AddArgument([long]$deadline.Ticks)')) { 'ANCHOR-MISSING' }; "
            ". ([scriptblock]::Create($fn.Replace('AddArgument([long]$deadline.Ticks)', 'AddArgument([long]1)').Replace('30.0', '1.0'))); "
            "$deadline = [DateTime]::UtcNow.AddHours(1); "
            f"$r = Lock-TranscriptName '{self.d / 'p.txt'}'; \"refusal=[$($r.refusal)]\"")
        self.assertNotIn("ANCHOR-MISSING", out)
        self.assertIn("refusal=[DEADLINE]", out, "old: refusal=[path=... kind=unanswered] (the pin's own deadline cut was abandoned unread)\n" + out)

    def test_a3_the_baseline_kind_read_paused_after_its_deadline_cut_keeps_the_cause(self) -> None:
        text = BASELINE.read_text(encoding="utf-8")
        self.assertEqual(text.count("'#DEADLINE'; break"), 1, "mutation anchor changed")
        out = pwsh(
            f"Import-Module '{CHAIN_MOD}' -Force -DisableNameChecking; " + AST.format(BASELINE) + define("Invoke-Bounded")
            + "$st = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.AssignmentStatementAst] -and $x.Left.Extent.Text -eq '$tkRead' }, $true).Extent.Text; "
            "$pre = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.AssignmentStatementAst] -and $x.Left.Extent.Text -eq '$tkGrant' }, $true); "
            "if ($pre) { . ([scriptblock]::Create($pre.Extent.Text)) }; "
            "$st = $st.Replace(\"'#DEADLINE'; break\", \"'#DEADLINE'; [Threading.Thread]::Sleep(4000); break\"); "
            "if (-not $st.Contains('[long]$deadline.Ticks')) { 'ANCHOR-MISSING' }; "
            "$st = $st.Replace('[long]$deadline.Ticks', '[long]1'); "
            f"$RunDir = '{self.d}'; $StandardBackends = @('cuda', 'cpu'); $deadline = [DateTime]::UtcNow.AddHours(1); $tkSec = 1; "
            ". ([scriptblock]::Create($st)); \"ok=$($tkRead.ok) cut=$($tkRead.deadlineCut)\"")
        self.assertNotIn("ANCHOR-MISSING", out)
        self.assertIn("ok=False cut=True", out, "old: cut=False (the worker's '#DEADLINE' was abandoned unread: USAGE kind=unanswered under a full grant)\n" + out)

    def test_a4_timing_sweep_the_baseline_kind_worker_starts_no_lookup_past_its_grant(self) -> None:
        # TIMING-BOUND SWEEP: the worker's grant (bound 0.5 s) against the elapsed time at which it is first scheduled, 0..1000 ms in 25 ms steps (the point AT the bound
        # skipped: 40 per flag), times the caller's stop flag (80 points); the grant's start is a seam ($G.t0 set in the past), so no real sleep is taken. A lookup starts iff the grant is
        # open and the caller still waits. Also: a worker past its grant says so ('#GRANT'), never an empty (all-clear) answer.
        text = BASELINE.read_text(encoding="utf-8")
        anchor = '$tp = Join-Path $Dir "chain-$b.out.txt"'
        self.assertEqual(text.count(anchor), 1, "mutation anchor changed")
        out = pwsh(
            AST.format(BASELINE)
            + "$st = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.AssignmentStatementAst] -and $x.Left.Extent.Text -eq '$tkRead' }, $true); "
            "$sbx = $st.Find({ param($x) $x -is [System.Management.Automation.Language.ScriptBlockExpressionAst] }, $true); "
            "$body = $sbx.Extent.Text.Trim().Substring(1); $body = $body.Substring(0, $body.Length - 1); "
            "$w = [scriptblock]::Create($body.Replace('" + anchor.replace("'", "''") + "', '$global:lookups++; " + anchor.replace("'", "''") + "')); "
            "$f = [Diagnostics.Stopwatch]::Frequency; $bad = 0; $pts = 0; "
            "foreach ($stop in @($false, $true)) { for ($ms = 0; $ms -le 1000; $ms += 25) { if ([Math]::Abs($ms - 500) -lt 10) { continue }; "
            "  $global:lookups = 0; $g = [hashtable]::Synchronized(@{ t0 = [Diagnostics.Stopwatch]::GetTimestamp() - [long]($ms / 1000.0 * $f); bound = 0.5; stop = $stop; cut = '' }); "
            f"  $v = & $w '{self.d}' ([string[]]@('cuda', 'cpu')) ([DateTime]::UtcNow.AddHours(1).Ticks) $g; $pts++; "
            "  $open = ($ms -lt 500 -and -not $stop); $want = $(if ($open) { 2 } else { 0 }); "
            "  if ($global:lookups -ne $want -or (-not $open -and ([string]$v) -notmatch '#GRANT')) { $bad++; \"BAD ms=$ms stop=$stop lookups=$($global:lookups) v=[$v]\" } } }; "
            "\"points=$pts bad=$bad\"")
        self.assertIn("points=80 bad=0", out, "old: no monotonic grant check, a worker past its grant looked up both backends\n" + out)

    @unittest.skipIf(sys.platform != "win32", "the native pin is Windows-only")
    def test_a4_a_pin_past_its_grant_opens_no_folder_and_the_copy_reads_no_attributes(self) -> None:
        text = BASELINE.read_text(encoding="utf-8")
        anchor = "$a = try { [IO.File]::GetAttributes($P) }"
        self.assertEqual(text.count(anchor), 1, "mutation anchor changed")
        missing = self.d / "no-such-folder" / "x.txt"
        out = pwsh(
            f"Import-Module '{PREFLIGHT}' -Force -DisableNameChecking; "
            "$f = [Diagnostics.Stopwatch]::Frequency; $h = $null; $pp = $null; $e = $null; "
            f"$rc = [VenueLegSpecNative]::PinFinalBy('{missing}', [string[]]@(), [Diagnostics.Stopwatch]::GetTimestamp() - $f, [DateTime]::UtcNow.AddHours(1).Ticks, [ref]$h, [ref]$pp, [ref]$e); "
            "\"pinrc=$rc pinerr=[$e]\"; "
            + AST.format(BASELINE)
            + "$fn = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Write-ChainTranscriptCopy' }, $true); "
            "$sbx = $fn.Find({ param($x) $x -is [System.Management.Automation.Language.ScriptBlockExpressionAst] -and $x.Extent.Text.Contains('PinFinalBy') }, $true); "
            "$body = $sbx.Extent.Text.Trim().Substring(1); $body = $body.Substring(0, $body.Length - 1); "
            "$w = [scriptblock]::Create($body.Replace('" + anchor.replace("'", "''") + "', '$global:attr++; " + anchor.replace("'", "''") + "')); $global:attr = 0; "
            f"$v = & $w '{self.d / 'late.txt'}' 'TEXT' ([Diagnostics.Stopwatch]::GetTimestamp() - $f) ([DateTime]::UtcNow.AddHours(1).Ticks); "
            "\"attr=$($global:attr) late=$($v -like 'REFUSED*kind=late*')\"")
        self.assertIn("pinrc=4 ", out, "old: pinrc=3 (the folder of a pin whose grant had ended was opened)\n" + out)
        self.assertIn("attr=0 late=True", out, "old: attr=1 (an attribute lookup after rc 4)\n" + out)

    def test_a3_abandoned_state_sweep_keeps_the_workers_cause(self) -> None:
        # every (worker cause x caller state): a worker that saw the deadline is DEADLINE whatever the caller's clock read; otherwise the caller's state stands
        out = pwsh(AST.format(RUNNER) + define("Get-TranscriptAbandonedState")
                   + "foreach ($c in @('', 'grant', 'deadline')) { foreach ($s in @('OK', 'TIMEOUT', 'DEADLINE')) { \"[$c|$s]=$(Get-TranscriptAbandonedState $c $s)\" } }")
        for c in ("", "grant"):
            for s in ("OK", "TIMEOUT", "DEADLINE"):
                self.assertIn(f"[{c}|{s}]={s}", out, out)
        for s in ("OK", "TIMEOUT", "DEADLINE"):
            self.assertIn(f"[deadline|{s}]=DEADLINE", out, out)

    def test_a1_the_chain_takes_exactly_the_quiet_wait_range_its_ticket_helper_takes(self) -> None:
        out = pwsh(
            AST.format(RUNNER)
            + "$p = $ast.ParamBlock.Parameters | Where-Object { $_.Name.VariablePath.UserPath -eq 'QuietMaxWaitSec' }; "
            "$vr = @($p.Attributes | Where-Object { $_.TypeName.Name -eq 'ValidateRange' }); \"chain=[$(@($vr | ForEach-Object { $_.PositionalArguments.Extent.Text }) -join ',')]\"; "
            + AST.format(CHAIN_MOD)
            + "$h = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Get-VenueTicketProbeStaleSec' }, $true); "
            "$q = $h.Body.ParamBlock.Parameters | Where-Object { $_.Name.VariablePath.UserPath -eq 'QuietMaxWaitSec' }; "
            "$hr = @($q.Attributes | Where-Object { $_.TypeName.Name -eq 'ValidateRange' }); \"helper=[$(@($hr | ForEach-Object { $_.PositionalArguments.Extent.Text }) -join ',')]\"")
        self.assertIn("helper=[0,86400]", out, out)
        self.assertIn("chain=[0,86400]", out, "old: chain=[] (-1 and 86401 were accepted, then refused by the helper after a decided stop)\n" + out)


if __name__ == "__main__":
    unittest.main()
