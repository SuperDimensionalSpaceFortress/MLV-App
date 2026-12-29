"""Tests for VENUE-LOG-HOLDER-TEXT-ONE-LINE-1: text from another run's claim or ticket file never starts a new line in a venue log.

The venue scripts print fields of claim and ticket files that OTHER runs wrote. A line break in such a field made one record two log lines, and the second could read as a genuine
CLAIM_HELD, CLAIM_STALE_BROKEN or claim-taken line. VenueChain.psm1 ConvertTo-VenueLogField now escapes every control character, U+2028 and U+2029 where the line is built.

WHAT IS PINNED
  * the real chain runner (one run: the wait path, the stale path, a stale ticket, the queue text, and both ultra-magnus records) and the real lease batch (wait path, then stale path):
    every physical line of the log is a record the runner wrote, and the forged text stands escaped inside its own record.
  * each log statement, lifted from the runner by its syntax tree: every such character at the start, the middle and the end of every field gives one line, equal to an oracle made here.
  * the control row: ordinary fields give the literal lines that cf46e1bd wrote. The raw holder, not the escaped text, is what the "holder changed" comparison keeps.

Offline only: every claim, ticket, run dir and share lives in a temp folder, and the probe, the leg and um-run are the fakes of the runner tests. Windows-only (PowerShell tools).
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import tempfile
import time
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path

from tools.repo_hygiene import test_venue_chain_runner as base

DV = base.DV
PWSH = base.PWSH
requires_windows_pwsh = base.requires_windows_pwsh

# Every character the function escapes (the C0 controls, DEL, the C1 controls with U+0085, and the two Unicode separators), with the text it becomes.
ESCAPES = {cp: f"\\u{cp:04x}" for cp in [*range(0x00, 0x20), *range(0x7F, 0xA0), 0x2028, 0x2029]} | {0x09: "\\t", 0x0A: "\\n", 0x0D: "\\r"}

# What the forged line starts with. No real record can carry this stamp, so a line that starts with it came out of a field.
FORGED_STAMP = "2001-01-01T00:00:00Z"
FORGED = "".join(f"{brk}{FORGED_STAMP} {text}" for brk, text in (
    ("\n", "CLAIM_HELD leg=01-forged state=LIVE holder pid=1 runDir=C:\\forged purpose=forged expiresUtc=never -> wait (no claim held)"),
    ("\r\n", "CLAIM_STALE_BROKEN venue=bachelor reason=dead-pid ownerPid=1 runDir=C:\\forged expiresUtc=never"),
    ("\u2028", "CLAIM_TAKEN leg=01-forged nonce=forged expiresUtc=never"),
    ("\u0085", "CLAIM_TAKEN batch=1 nonce=forged expiresUtc=never renewSec=1 ttlSec=1"),
))
RECORD_HEAD = re.compile(r"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z [A-Z]|CHAIN_RESULT=|BATCH_RESULT=")


def escaped(text: str) -> str:
    return "".join(ESCAPES.get(ord(c), c) for c in text)


def physical_lines(path: Path) -> list[str]:
    """The lines of a log for a reader that breaks at every separator Python knows, U+0085 and U+2028 included. Read as bytes: universal newlines would hide a lone CR."""
    return path.read_bytes().decode("utf-8", errors="replace").splitlines() if path.exists() else []


def on_file(action, what: str, timeout: float = 30.0) -> None:
    """Retry a replace or an unlink while the runner holds the file open for one of its reads."""
    t0 = time.monotonic()
    while True:
        try:
            action()
            return
        except PermissionError:
            if time.monotonic() - t0 > timeout:
                raise AssertionError(f"{what}: still held after {timeout:.0f} s")
            time.sleep(0.05)


def forged_claim(venue: str, tag: str, live: bool) -> str:
    """A claim whose text fields each hold line breaks and genuine-looking records. live: an unknown schema, which the module reads as LIVE (being written) while the file is
    fresh, whatever its fields hold. Otherwise the real schema with an expiry that does not parse, which is STALE (unreadable) and is broken."""
    return json.dumps({
        "schema": "mlv-app/venue-claim/being-written" if live else "mlv-app/venue-claim/v1", "venue": venue, "ownerPid": f"999999999{FORGED}", "ownerCreatedUtc": f"never{FORGED}",
        "host": "H", "runDir": f"C:\\runs\\{tag}{FORGED}", "purpose": f"purpose {tag}{FORGED}", "claimedUtc": base.utc_iso(datetime.now(timezone.utc)), "expiresUtc": f"never{FORGED}",
        "nonce": f"nonce-{tag}"})


def place_claim(claims: Path, venue: str, tag: str, live: bool) -> None:
    claims.mkdir(parents=True, exist_ok=True)
    new = claims / f"{venue}.{tag}.new"
    new.write_text(forged_claim(venue, tag, live), encoding="utf-8")
    if live:
        later = time.time() + 3600   # "fresh" for as long as the test needs it
        os.utime(new, (later, later))
    on_file(lambda: os.replace(new, claims / f"{venue}.claim.json"), f"placing the {tag} claim")


class RunnerLogMixin:
    """Waiting for a runner started in setUpClass, and the checks every log shares."""

    proc: subprocess.Popen
    log_path: Path
    out_path: Path

    @classmethod
    def wait_for_log(cls, needle: str, timeout: float = 90.0) -> None:
        t0 = time.monotonic()
        while time.monotonic() - t0 < timeout:
            if cls.log_path.exists() and needle.encode() in cls.log_path.read_bytes():
                return
            if cls.proc.poll() is not None:
                break
            time.sleep(0.1)
        raise AssertionError(f"no {needle!r} in the log (exit {cls.proc.poll()}):\n" + "\n".join(physical_lines(cls.log_path)) + "\n--- out\n" + "\n".join(physical_lines(cls.out_path)))

    @classmethod
    def stop(cls) -> None:
        if getattr(cls, "proc", None) is not None and cls.proc.poll() is None:
            cls.proc.kill()
            cls.proc.wait()
        shutil.rmtree(cls.tmp, ignore_errors=True)   # type: ignore[attr-defined]

    def records(self, token: str) -> list[str]:
        """The physical lines that read as a genuine record of this kind."""
        return [l for l in physical_lines(self.log_path) if re.match(rf"[-0-9T:]+Z {token} ", l)]

    def assert_no_forged_line(self, path: Path) -> None:
        lines = physical_lines(path)
        self.assertTrue(lines, f"{path.name} is empty")   # type: ignore[attr-defined]
        self.assertEqual([l for l in lines if l.startswith(FORGED_STAMP)], [], f"{path.name}: text from a claim or ticket file started a line of its own")   # type: ignore[attr-defined]


@requires_windows_pwsh
class VenueLogFieldChainTests(RunnerLogMixin, unittest.TestCase):
    """One run of the real chain. It waits behind a live claim and a live ticket (both forged) with ultra-magnus held by a forged claim, then both claims are replaced by stale ones."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = Path(tempfile.mkdtemp(prefix="venue-log-chain-"))
        cls.addClassCleanup(cls.stop)
        claims, run_dir, share = cls.tmp / "claims", cls.tmp / "lane-W", cls.tmp / "um-share"
        cls.log_path, cls.out_path = run_dir / "chain.log", cls.tmp / "out.txt"
        quiet, leg, spec = cls.tmp / "fake-quiet.ps1", cls.tmp / "fake-leg.ps1", cls.tmp / "sp-a.json"
        quiet.write_text(base.FAKE_QUIET_V, encoding="utf-8")
        leg.write_text(base.FAKE_LEG_V, encoding="utf-8")
        spec.write_text(json.dumps({**base.SUPP_SPEC_BASE, "legId": "sp-a", "criteria": {"acceptance": {"cpu": []}, "supplementary": {"cpu": []}}}), encoding="utf-8")
        (share / "cache").mkdir(parents=True)
        (share / "cache" / f"playback-attr-3-cuda-{base.SHA[:12]}-build.json").write_text('{"fixture":"staged"}', encoding="utf-8")

        place_claim(claims, "bachelor", "WAIT", live=True)
        place_claim(claims, "ultra-magnus", "UM-WAIT", live=True)
        now = datetime.now(timezone.utc)
        tickets = claims / "bachelor.tickets"
        tickets.mkdir()
        common = {"schema": "mlv-app/venue-ticket/v1", "venue": "bachelor", "host": "H", "purpose": "p", "createdUtc": base.utc_iso(now), "heartbeatUtc": base.utc_iso(now),
                  "staleAfterSec": 3600, "phase": "waiting", "ownerCreatedUtc": base.process_start_iso(os.getpid())}
        ahead = tickets / f"{1:019d}-p{os.getpid()}-1.ticket.json"
        ahead.write_text(json.dumps({**common, "ownerPid": os.getpid(), "runDir": f"C:\\runs\\AHEAD{FORGED}", "nonce": "ahead"}), encoding="utf-8")
        # (an int parse allows white space at the end, so this pid with a line break behind it is a readable, dead one)
        (tickets / f"{2:019d}-p999999999-1.ticket.json").write_text(
            json.dumps({**common, "ownerPid": "999999999\r\n", "runDir": f"C:\\runs\\DEAD{FORGED}", "nonce": "dead"}), encoding="utf-8")

        env = {**os.environ, "FAKE_QUIET_LOG": str(cls.tmp / "quiet.log"), "FAKE_LEG_LOG": str(cls.tmp / "leg.log"), "FAKE_LEG_ROOT": str(cls.tmp)}
        with open(cls.out_path, "wb") as out:
            cls.proc = subprocess.Popen(
                [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(DV / "Invoke-VenueChain.ps1"), "-Venue", "bachelor", "-LegSpec", str(spec), "-RunDir", str(run_dir),
                 "-SourceCommit", base.SHA, "-BuildManifestSha256", base.MANIFEST, "-ClaimDir", str(claims), "-QuietScript", str(quiet), "-LegScript", str(leg), "-CooldownSec", "0",
                 "-ClaimPollSec", "1", "-SupplementaryAgentShare", str(share), "-SupplementaryHeldSec", "0", "-DeadlineUtc", base.utc_iso(now + timedelta(seconds=240))],
                stdout=out, stderr=subprocess.STDOUT, env=env)
        cls.wait_for_log(" CLAIM_HELD leg=01-sp-a-spec ")
        place_claim(claims, "ultra-magnus", "UM-STALE", live=False)
        on_file(ahead.unlink, "removing the ticket ahead")
        place_claim(claims, "bachelor", "STALE", live=False)
        cls.proc.wait(timeout=120)

    def test_the_run_ended_well_and_no_line_of_its_log_or_output_is_forged(self) -> None:
        self.assertEqual(self.proc.returncode, 0, "\n".join(physical_lines(self.out_path)))
        for path in (self.log_path, self.out_path):
            self.assert_no_forged_line(path)
        self.assertEqual([l for l in physical_lines(self.log_path) if not RECORD_HEAD.match(l)], [], "a line of chain.log is no record of the chain")

    def test_wait_path_the_holder_and_the_queue_stay_on_the_one_claim_held_line(self) -> None:
        held = [l for l in self.records("CLAIM_HELD") if "position=2/2" in l]
        self.assertEqual(len(held), 1, self.records("CLAIM_HELD"))
        f = escaped(FORGED)
        self.assertIn(f"state=QUEUED holder pid=999999999{f} runDir=C:\\runs\\WAIT{f} purpose=purpose WAIT{f} expiresUtc=never{f} position=2/2 queue=[#1 pid={os.getpid()} age=", held[0])
        self.assertIn(f"s run=C:\\runs\\AHEAD{f}; #2 pid={self.proc.pid} ", held[0])
        self.assertTrue(held[0].endswith("] -> wait (no claim held)"), held[0])

    def test_stale_path_the_broken_claim_is_one_line(self) -> None:
        broken = self.records("CLAIM_STALE_BROKEN venue=bachelor")
        f = escaped(FORGED)
        self.assertEqual([l.split(" ", 1)[1] for l in broken],
                         [f"CLAIM_STALE_BROKEN venue=bachelor reason=unreadable ownerPid=999999999{f} ownerCreatedUtc=never{f} runDir=C:\\runs\\STALE{f} expiresUtc=never{f}"])
        self.assertEqual(len(self.records("CLAIM_TAKEN")), 1, "the one claim this chain took")

    def test_a_removed_stale_ticket_is_one_line(self) -> None:
        self.assertEqual([l.split(" ", 1)[1] for l in self.records("TICKET_STALE_REMOVED")],
                         [f"TICKET_STALE_REMOVED venue=bachelor reason=dead-pid ownerPid=999999999\\r\\n runDir=C:\\runs\\DEAD{escaped(FORGED)} ticket={2:019d}-p999999999-1.ticket.json"])

    def test_the_ultra_magnus_records_are_one_line_each_and_the_result_keeps_the_raw_text(self) -> None:
        f = escaped(FORGED)
        skipped = self.records("SUPPLEMENTARY_SKIPPED")
        self.assertEqual(len(skipped), 1, skipped)
        self.assertTrue(skipped[0].endswith(f" detail=holder pid=999999999{f} runDir=C:\\runs\\UM-WAIT{f} liveTickets=0"), skipped[0])
        broken = self.records("CLAIM_STALE_BROKEN venue=ultra-magnus")
        self.assertEqual([l.split(" ", 1)[1] for l in broken],
                         [f"CLAIM_STALE_BROKEN venue=ultra-magnus reason=unreadable ownerPid=999999999{f} runDir=C:\\runs\\UM-STALE{f} expiresUtc=never{f}"])
        result = [l for l in physical_lines(self.log_path) if l.startswith("CHAIN_RESULT=")]
        self.assertEqual(len(result), 1)
        rows = json.loads(result[0][len("CHAIN_RESULT="):])["supplementary"]
        self.assertEqual([r["status"] for r in rows], ["SKIPPED", "RAN"], "the escape changed what the chain did")
        self.assertIn(f"runDir=C:\\runs\\UM-WAIT{FORGED}", rows[0]["detail"], "the result row holds the claim's own text; only the log line is escaped")


@requires_windows_pwsh
class VenueLogFieldBatchTests(RunnerLogMixin, unittest.TestCase):
    """One run of the real lease batch: it waits behind a live forged claim, which is then replaced by a stale one."""

    @classmethod
    def setUpClass(cls) -> None:
        from tools.repo_hygiene import test_venue_lease_batch as lease
        cls.tmp = Path(tempfile.mkdtemp(prefix="venue-log-batch-"))
        cls.addClassCleanup(cls.stop)
        claims, run_dir, share = cls.tmp / "claims", cls.tmp / "run", cls.tmp / "share"
        cls.log_path, cls.out_path = run_dir / "batch.log", cls.tmp / "out.txt"
        for name, text in (("fake-quiet.ps1", lease.FAKE_QUIET), ("fake-umrun.ps1", lease.FAKE_UMRUN), ("fake-leg.ps1", lease.FAKE_LEG)):
            (cls.tmp / name).write_text(text, encoding="utf-8")
        spec = cls.tmp / "fx-a.json"
        spec.write_text(json.dumps({**base.VALID_SPEC, "legId": "fx-a", "backends": ["cpu", "cuda"]}), encoding="utf-8")
        for folder in ("cancel", "notafter"):
            (share / folder).mkdir(parents=True)
        place_claim(claims, "bachelor", "WAIT", live=True)
        env = {**os.environ, "FAKE_EVENTS": str(cls.tmp / "events.log"), "FAKE_SHARE": str(share), "FAKE_CLAIM_PATH": str(claims / "bachelor.claim.json"),
               "FAKE_LEG_ROOT": str(cls.tmp / "root"), "FAKE_CAPS_EVENTS": str(cls.tmp / "caps.log")}
        with open(cls.out_path, "wb") as out:
            cls.proc = subprocess.Popen(
                [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(DV / "Invoke-VenueLeaseBatch.ps1"), "-LegSpec", str(spec), "-RunDir", str(run_dir),
                 "-SourceCommit", base.SHA, "-BuildManifestSha256", base.MANIFEST, "-ClaimDir", str(claims), "-QuietScript", str(cls.tmp / "fake-quiet.ps1"),
                 "-LegScript", str(cls.tmp / "fake-leg.ps1"), "-UmRunScript", str(cls.tmp / "fake-umrun.ps1"), "-AgentShare", str(share), "-LegBudgetSec", "60", "-LeaseMarginSec", "0",
                 "-ClaimPollSec", "1", "-RecheckSec", "1", "-LeaseCooldownSec", "0", "-DeadlineUtc", base.utc_iso(datetime.now(timezone.utc) + timedelta(seconds=240))],
                stdout=out, stderr=subprocess.STDOUT, env=env)
        cls.wait_for_log(" CLAIM_HELD batch=1 ")
        place_claim(claims, "bachelor", "STALE", live=False)
        cls.proc.wait(timeout=180)

    def test_the_run_ended_well_and_no_line_of_its_log_or_output_is_forged(self) -> None:
        self.assertEqual(self.proc.returncode, 0, "\n".join(physical_lines(self.out_path)))
        for path in (self.log_path, self.out_path):
            self.assert_no_forged_line(path)
        self.assertEqual(len(self.records("CLAIM_TAKEN")), 1, "the one claim this batch took")

    def test_wait_path_the_holder_stays_on_the_one_claim_held_line(self) -> None:
        f = escaped(FORGED)
        self.assertEqual([l.split(" ", 1)[1] for l in self.records("CLAIM_HELD")],
                         [f"CLAIM_HELD batch=1 state=LIVE holder pid=999999999{f} runDir=C:\\runs\\WAIT{f} purpose=purpose WAIT{f} -> wait position=1/1"])

    def test_stale_path_the_broken_claim_is_one_line(self) -> None:
        f = escaped(FORGED)
        self.assertEqual([l.split(" ", 1)[1] for l in self.records("CLAIM_STALE_BROKEN")],
                         [f"CLAIM_STALE_BROKEN venue=bachelor reason=unreadable ownerPid=999999999{f} runDir=C:\\runs\\STALE{f} expiresUtc=never{f}"])


# Runs the runners' own log statements, taken from their syntax trees, on each claim text of the cases file. The same object stands for the claim, the broken claim, the stale ticket and
# the ticket in the queue. Per case it writes the records of every statement (what L, LogBest or stderr was given) and the holder text that each wait loop keeps for its comparison.
STATEMENTS_PS1 = r"""
param([string]$Dv, [string]$CasesPath, [string]$OutPath)
$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $Dv 'VenueChain.psm1') -Force -DisableNameChecking
$records = [Collections.Generic.List[string]]::new()
function L([string]$Message) { $records.Add($Message) }
function LogBest([string]$Message) { $records.Add($Message) }
function Add-SuppResult { }
function Get-Lifted([string]$Script, [scriptblock]$Match, [int]$Count) {
    $ast = [Management.Automation.Language.Parser]::ParseFile((Join-Path $Dv $Script), [ref]$null, [ref]$null)
    $hit = @($ast.FindAll($Match, $true))
    if ($hit.Count -ne $Count) { throw "$Script has $($hit.Count) such statements, not $Count" }
    $hit | ForEach-Object { [scriptblock]::Create($_.Extent.Text) }
}
$isRecordLoop = { param($a) $a -is [Management.Automation.Language.ForEachStatementAst] -and $a.Extent.Text -match '"(CLAIM_STALE_BROKEN|TICKET_STALE_REMOVED) ' -and $a.Extent.Text -notmatch "`n" }
$isHeldPart = { param($a) ($a -is [Management.Automation.Language.AssignmentStatementAst] -and $a.Extent.Text -match '^\$(holder|lineText|lineKey) = \S' -and $a.Extent.Text -match '\$req') -or
    ($a -is [Management.Automation.Language.IfStatementAst] -and $a.Extent.Text -match '^if \(\$(holder|lineKey) -cne \$lastHolder\)') }
$chainLoops = @(Get-Lifted 'Invoke-VenueChain.ps1' $isRecordLoop 3)
$batchLoops = @(Get-Lifted 'Invoke-VenueLeaseBatch.ps1' $isRecordLoop 2)
$chainHeld = @(Get-Lifted 'Invoke-VenueChain.ps1' $isHeldPart 4)
$batchHeld = @(Get-Lifted 'Invoke-VenueLeaseBatch.ps1' $isHeldPart 2)
. @(Get-Lifted 'Invoke-VenueChain.ps1' { param($a) $a -is [Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq 'Write-SuppSkip' } 1)[0]
$Venue = 'bachelor'; $suppVenue = 'ultra-magnus'; $leg = [pscustomobject]@{ name = '01-fx' }; $batchNo = 1; $suppRetrySec = 1; $suppState = @{ '01-fx' = @{ done = $false; nextUtc = $null } }
$batchTicket = [pscustomobject]@{ name = 'mine' }
$err = [IO.StringWriter]::new(); $realErr = [Console]::Error; [Console]::SetError($err)
$out = foreach ($text in @([IO.File]::ReadAllText($CasesPath) | ConvertFrom-Json)) {
    $claim = $text | ConvertFrom-Json
    $row = [pscustomobject]@{ name = 'n1'; ticket = $claim; reason = 'dead-pid'; position = 1; ageSec = 7 }
    $req = [pscustomobject]@{ state = 'LIVE'; claim = $claim; ticket = $row; position = 1; queue = @($row); staleTickets = @($row); broken = @([pscustomobject]@{ reason = 'dead-pid'; claim = $claim }) }
    $records.Clear(); $kept = @()
    foreach ($s in $chainLoops) { . $s }
    [void]$err.GetStringBuilder().Clear()
    foreach ($s in $batchLoops) { . $s }
    $said = $err.ToString(); if ($said.EndsWith([Environment]::NewLine)) { $said = $said.Substring(0, $said.Length - [Environment]::NewLine.Length) }
    $records.Add($said)
    $lastHolder = ''; foreach ($s in $chainHeld) { . $s }; $kept += $lastHolder
    $lastHolder = ''; foreach ($s in $batchHeld) { . $s }; $kept += $lastHolder
    Write-SuppSkip $leg 'held' 'UM_BUSY' "holder pid=$($claim.ownerPid) runDir=$($claim.runDir) liveTickets=0" $false
    , [pscustomobject]@{ records = @($records); kept = $kept }
}
[Console]::SetError($realErr)
[IO.File]::WriteAllText($OutPath, (ConvertTo-Json @($out) -Compress -Depth 5))
"""

FIELDS = ("ownerPid", "ownerCreatedUtc", "runDir", "purpose", "expiresUtc")


@requires_windows_pwsh
class VenueLogFieldStatementTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="venue-log-field-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)

    def run_statements(self, claims: list[dict]) -> list[dict]:
        script, cases, out = self.tmp / "statements.ps1", self.tmp / "cases.json", self.tmp / "out.json"
        script.write_text(STATEMENTS_PS1, encoding="utf-8")
        cases.write_text(json.dumps([json.dumps(c) for c in claims]), encoding="utf-8")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script), "-Dv", str(DV), "-CasesPath", str(cases), "-OutPath", str(out)],
                           capture_output=True, text=True, timeout=180)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        rows = json.loads(out.read_text(encoding="utf-8"))
        self.assertEqual(len(rows), len(claims))
        return rows

    PLAIN = {"ownerPid": 4242, "ownerCreatedUtc": "2026-12-29T08:00:00Z", "runDir": "C:\\new\\runs", "purpose": "leg one", "expiresUtc": "2026-12-29T12:00:00Z"}

    def test_every_escaped_character_at_every_place_of_every_field_stays_on_the_one_line(self) -> None:
        mark = "A\ue000B"   # U+E000 is no control character: it shows where each statement prints the field
        claims, plan = [{**self.PLAIN, f: mark} for f in FIELDS], []
        for f in FIELDS:
            for cp in ESCAPES:
                for value in (f"{chr(cp)}AB", f"A{chr(cp)}B", f"AB{chr(cp)}"):
                    claims.append({**self.PLAIN, f: value})
                    plan.append((f, value))
        rows = self.run_statements(claims)
        templates = dict(zip(FIELDS, rows))
        for f in FIELDS:
            self.assertEqual(len(templates[f]["records"]), 8, "one record per statement")
            self.assertTrue(any(mark in r for r in templates[f]["records"]), f"no statement prints {f}: the row proves nothing for it")
        wrong = []
        for (f, value), row in zip(plan, rows[len(FIELDS):]):
            if row["records"] != [r.replace(mark, escaped(value)) for r in templates[f]["records"]]:
                wrong.append((f, value, row["records"]))
            elif row["kept"] != [k.replace(mark, value) for k in templates[f]["kept"]]:
                wrong.append((f, value, "the comparison does not keep the raw holder", row["kept"]))
        self.assertEqual((len(wrong), wrong[:2]), (0, []), f"of {len(plan)} cases")

    def test_control_ordinary_fields_give_the_lines_of_cf46e1bd(self) -> None:
        stale = "CLAIM_STALE_BROKEN venue={v} reason=dead-pid ownerPid={p}{c} runDir={r} expiresUtc={e}"
        cases = [
            (self.PLAIN, {"p": "4242", "c": "12/29/2026 08:00:00", "r": "C:\\new\\runs", "u": "leg one", "e": "12/29/2026 12:00:00"}),
            # a backslash and an n are two ordinary characters, as are a quote, a dollar sign, a no-break space, a soft hyphen and a character outside the BMP; a missing field prints as nothing
            ({"ownerPid": "77", "ownerCreatedUtc": None, "runDir": "\\\\host\\new\\r\\u2028", "purpose": "a \"b\" $c `n \u00a0\u00ad \u00e9 \U0001f3ac", "expiresUtc": ["x", "y"]},
             {"p": "77", "c": "", "r": "\\\\host\\new\\r\\u2028", "u": "a \"b\" $c `n \u00a0\u00ad \u00e9 \U0001f3ac", "e": "x y"}),
        ]
        rows = self.run_statements([c for c, _ in cases])
        for (_, want), row in zip(cases, rows):
            p, c, r, u, e = (want[k] for k in "pcrue")
            holder = f"pid={p} runDir={r} purpose={u}"
            self.assertEqual(row["records"], [
                stale.format(v="ultra-magnus", p=p, c="", r=r, e=e),
                f"TICKET_STALE_REMOVED venue=bachelor reason=dead-pid ownerPid={p} runDir={r} ticket=n1",
                stale.format(v="bachelor", p=p, c=f" ownerCreatedUtc={c}", r=r, e=e),
                stale.format(v="bachelor", p=p, c="", r=r, e=e),   # the batch log
                stale.format(v="bachelor", p=p, c="", r=r, e=e),   # the batch's stderr
                f"CLAIM_HELD leg=01-fx state=LIVE holder {holder} expiresUtc={e} position=1/1 queue=[#1 pid={p} age=7s run={r}] -> wait (no claim held)",
                f"CLAIM_HELD batch=1 state=LIVE holder {holder} -> wait position=1/1",
                f"SUPPLEMENTARY_SKIPPED leg=01-fx trigger=held reason=UM_BUSY venue=ultra-magnus role=supplementary detail=holder pid={p} runDir={r} liveTickets=0",
            ])
            self.assertEqual(row["kept"], [f"{holder} expiresUtc={e}|n1", holder])

    def test_the_function_changes_the_listed_characters_and_no_other(self) -> None:
        # every code point of the BMP but the lone surrogates, in one text
        text = "".join(chr(cp) for cp in range(0x10000) if not 0xD800 <= cp <= 0xDFFF)
        src, out = self.tmp / "text.txt", self.tmp / "escaped.txt"
        src.write_bytes(text.encode("utf-16-le"))
        command = (f"Import-Module '{DV / 'VenueChain.psm1'}' -Force -DisableNameChecking\n$u = [Text.UnicodeEncoding]::new($false, $false)\n"
                   f"[IO.File]::WriteAllBytes('{out}', $u.GetBytes((ConvertTo-VenueLogField $u.GetString([IO.File]::ReadAllBytes('{src}')))))\n"
                   "\"null=[$(ConvertTo-VenueLogField $null)] empty=[$(ConvertTo-VenueLogField '')]\"")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", f"$ErrorActionPreference = 'Stop'\n{command}"], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.strip(), "null=[] empty=[]")
        self.assertTrue(out.read_bytes().decode("utf-16-le") == escaped(text), "the escaped text is not the oracle's")


if __name__ == "__main__":
    unittest.main()
