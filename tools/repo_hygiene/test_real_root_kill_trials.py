"""CI-FLAKE-REAL-ROOT-REUSED-PARENT-PID-1: the one rule by which a test that kills a REAL process decides that a trial says nothing.

Windows reuses process ids, and a process keeps the number of its dead parent for life. When a test's root (or the root's child) gets a
number that older, unrelated processes still name as their parent, those processes read as its children. Both tree-stop helpers
(Wait-AttrCudaProcessTreeGone in AttrCudaArtifacts.psm1, Get-PinnedPayloadSurvivors in release-runtime-admission.psm1) count such a row as
a survivor on purpose, even when it was running before the root: that is a reviewed fail-closed rule and nothing here changes it. It does
make a real-process test fail by luck (merge-queue runs 51682677186 and 51681622722, four such rows each).

The rule: a trial is VOID only when the stop failed for its named survivors alone and EVERY one of them was in the listing taken before the
root started, with the same process id AND the same creation time (and the same parent id, which a process never changes: after a clock step
that is what tells a reused id apart). A process that ran before the root cannot descend from it. A void trial
is run again with a new root, at most MAX_TRIALS in all; MAX_TRIALS void trials fail. Any other survivor fails at once, with no second trial.

Users: test_venue_package_ffmpeg_layout, test_dual_venue_export_leg, test_venue_chain_runner. Import the names, never copy the rule.
"""
from __future__ import annotations

import contextlib
import io
import json
import shutil
import subprocess
import sys
import unittest
from collections.abc import Callable
from dataclasses import dataclass, field
from datetime import datetime, timedelta

MAX_TRIALS = 3

# Get-KillTrialRows <pids the stop named> <the rows of the listing that verdict came from> <the rows of the listing taken before the root>. Rows
# have the Win32_Process shape (ProcessId, ParentProcessId, CreationDate, Name). A pid with no row, a row with no creation time, or a pid the
# earlier listing does not hold exactly once is emitted with nulls: the rule above then never reads it as an older process. A listing without
# names gets the name of the process that still has this pid AND this creation time; the name is for the message only and decides nothing.
KILL_TRIAL_ROWS_PS = (
    # for the replaying fixtures: is the process a listing row named still running? By pid AND creation time: a reused pid is another process.
    # A listing keeps whole microseconds, so both sides are cut to theirs and must be equal (a tolerance would take the next one for the same)
    "function global:Test-ListedProcessRuns($Id, $Ticks) {\n"
    "    $p = Get-Process -Id ([int]$Id) -ErrorAction SilentlyContinue\n"
    "    if ($null -eq $p -or $p.HasExited -or $null -eq $Ticks -or $null -eq $p.StartTime) { return $false }\n"
    "    $held = $p.StartTime.ToUniversalTime().Ticks; $listed = [int64]$Ticks\n"
    "    ($held - $held % 10) -eq ($listed - $listed % 10)\n"
    "}\n"
    "function global:Get-KillTrialRows($Pids, $Rows, $Earlier) {\n"
    "    $ticksOf = { param($Row) if ($null -eq $Row.CreationDate) { $null } else { [int64]([datetime]$Row.CreationDate).ToUniversalTime().Ticks } }\n"
    "    $live = $null\n"
    "    foreach ($wanted in @($Pids | Where-Object { $null -ne $_ })) {\n"
    "        $hits = @($Rows | Where-Object { $null -ne $_ -and $null -ne $_.ProcessId -and [int64]$_.ProcessId -eq [int64]$wanted })\n"
    "        if ($hits.Count -eq 0) { $hits = @([pscustomobject]@{ ProcessId = $wanted; ParentProcessId = $null; CreationDate = $null; Name = $null }) }\n"
    "        $before = @($Earlier | Where-Object { $null -ne $_ -and $null -ne $_.ProcessId -and [int64]$_.ProcessId -eq [int64]$wanted }); if ($before.Count -ne 1) { $before = @($null) }\n"
    "        foreach ($hit in $hits) {\n"
    "            $created = & $ticksOf $hit; $name = $hit.Name\n"
    "            if (-not $name -and $null -ne $created) {\n"
    "                if ($null -eq $live) { $live = @(CimCmdlets\\Get-CimInstance -ClassName Win32_Process -Property ProcessId, CreationDate, Name -OperationTimeoutSec 5 -ErrorAction SilentlyContinue) }\n"
    "                $name = @($live | Where-Object { [int64]$_.ProcessId -eq [int64]$wanted -and (& $ticksOf $_) -eq $created } | ForEach-Object { $_.Name })[0]\n"
    "            }\n"
    "            [ordered]@{ pid = [int64]$wanted; name = $name; parent = $hit.ParentProcessId; created = $created\n"
    "                        earlier = $(if ($null -eq $before[0]) { $null } else { & $ticksOf $before[0] }); earlier_parent = $(if ($null -eq $before[0]) { $null } else { $before[0].ParentProcessId }) }\n"
    "        }\n"
    "    }\n"
    "}\n")


# The older processes that the callers' injection seams put on a root's id. Windows process ids are multiples of 4, so none of these is ever a real one.
OLDER_CHILD_PIDS = (900001, 900002, 900003, 900005)


@dataclass(frozen=True)
class Survivor:
    """One process a stop named. created and earlier are UTC ticks: its own creation time, and the one the earlier listing held on this pid; earlier_parent
    is the parent id that listing held."""

    pid: int
    name: str | None
    parent: int | None
    created: int | None
    earlier: int | None
    earlier_parent: int | None

    @property
    def ran_before_the_root(self) -> bool:
        return self.created is not None and self.earlier == self.created and self.parent is not None and self.earlier_parent == self.parent

    def __str__(self) -> str:
        created = "unreadable" if self.created is None else (datetime(1, 1, 1) + timedelta(microseconds=self.created // 10)).isoformat() + "Z"
        if self.ran_before_the_root:
            listed = "yes"
        elif self.earlier is None:
            listed = "no"
        else:
            listed = f"no (that listing held another process on this pid: created {self.earlier} ticks, parent {self.earlier_parent})"
        return f"pid={self.pid} name={self.name or 'unknown'} parent={self.parent} created={created} in-the-listing-before-the-root={listed}"


@dataclass(frozen=True)
class KillTrial:
    """One real root, killed once. fault: anything besides the named survivors that kept the stop unconfirmed (never void with one)."""

    survivors: tuple[Survivor, ...]
    fault: str = ""
    result: dict = field(default_factory=dict)

    @property
    def is_void(self) -> bool:
        return bool(self.survivors) and not self.fault and all(s.ran_before_the_root for s in self.survivors)

    def __str__(self) -> str:
        rows = "".join(f"\n    {s}" for s in self.survivors) or " none"
        return f"fault={self.fault or 'none'}; survivors:{rows}\n  result: {self.result}"


def survivors_from(rows: list[dict]) -> tuple[Survivor, ...]:
    """The Get-KillTrialRows rows of one trial, as read from its JSON."""
    return tuple(Survivor(r["pid"], r["name"], r["parent"], r["created"], r["earlier"], r["earlier_parent"]) for r in rows)


def names_the_older_children(trial: KillTrial) -> bool:
    """Every injected older process was counted as a survivor and shown to be older than the root. A root that really got a reused number has more
    older rows than those, so a regression case must never pin the exact list (adversary d473eecb-A3)."""
    return set(OLDER_CHILD_PIDS) <= {s.pid for s in trial.survivors if s.ran_before_the_root}


def first_valid_trial(run: Callable[[int], KillTrial]) -> KillTrial:
    """run(trial number, from 1) starts a new root and stops it. Returns the first trial that named no survivor, for its caller to judge."""
    void: list[KillTrial] = []
    for number in range(1, MAX_TRIALS + 1):
        trial = run(number)
        if not trial.survivors:
            return trial
        if not trial.is_void:
            raise AssertionError(f"trial {number} of a real kill left a survivor that is not shown to be older than its root: {trial}")
        void.append(trial)
        print(f"REAL_ROOT_KILL_TRIAL_VOID trial={number}/{MAX_TRIALS} {trial}", file=sys.stderr, flush=True)
    raise AssertionError(f"all {MAX_TRIALS} trials of a real kill were void (every survivor was older than its root):" + "".join(f"\n  {t}" for t in void))


OLD = Survivor(7860, "svchost.exe", 5120, 639_000_000_000_000_010, 639_000_000_000_000_010, 5120)
OTHER_OLD = Survivor(7908, "conhost.exe", 5120, 639_000_000_000_000_020, 639_000_000_000_000_020, 5120)
REAL = Survivor(6440, "pwsh.exe", 5120, 639_000_000_900_000_000, None, None)
GONE = KillTrial(())


class KillTrialRuleTests(unittest.TestCase):
    """The rule alone, over hand-made trials. The real roots are killed in the three test files named above."""

    def settle(self, *trials: KillTrial) -> tuple[KillTrial | None, int, str]:
        """(the trial returned or None, the trials run, the failure text)."""
        ran: list[int] = []

        def run(number: int) -> KillTrial:
            ran.append(number)
            return trials[number - 1]

        # the hand-made void trials stay out of the log, where REAL_ROOT_KILL_TRIAL_VOID counts the real ones
        with contextlib.redirect_stderr(io.StringIO()):
            try:
                return first_valid_trial(run), len(ran), ""
            except AssertionError as failure:
                return None, len(ran), str(failure)

    def test_a_trial_with_no_survivor_is_returned_at_once(self) -> None:
        self.assertEqual(self.settle(GONE), (GONE, 1, ""))

    def test_a_trial_whose_every_survivor_ran_before_the_root_is_run_again(self) -> None:
        void = KillTrial((OLD, OTHER_OLD))
        self.assertEqual(self.settle(void, GONE), (GONE, 2, ""))
        self.assertEqual(self.settle(void, void, GONE), (GONE, 3, ""))

    def test_three_void_trials_fail_with_their_rows(self) -> None:
        void = KillTrial((OLD, OTHER_OLD))
        got, ran, why = self.settle(void, void, void)
        self.assertEqual((got, ran), (None, 3))
        self.assertEqual(why.count("pid=7860 name=svchost.exe parent=5120 created="), 3, why)
        self.assertEqual(why.count("in-the-listing-before-the-root=yes"), 6, why)

    def test_a_survivor_that_was_not_listed_before_the_root_fails_on_the_first_trial_alone_or_mixed(self) -> None:
        for survivors in ((REAL,), (OLD, REAL), (REAL, OLD, OTHER_OLD)):
            with self.subTest(survivors=[s.pid for s in survivors]):
                got, ran, why = self.settle(KillTrial(survivors), GONE)
                self.assertEqual((got, ran), (None, 1), why)
                self.assertRegex(why, r"pid=6440 name=pwsh\.exe parent=5120 created=\S+Z in-the-listing-before-the-root=no\b")

    def test_a_real_survivor_after_a_void_trial_still_fails(self) -> None:
        got, ran, _ = self.settle(KillTrial((OLD,)), KillTrial((REAL,)), GONE)
        self.assertEqual((got, ran), (None, 2))

    def test_the_same_pid_with_another_or_no_creation_time_is_not_the_older_process(self) -> None:
        for created, earlier in ((OLD.created, OLD.created - 10), (None, OLD.created), (OLD.created, None), (None, None)):
            with self.subTest(created=created, earlier=earlier):
                got, ran, _ = self.settle(KillTrial((Survivor(7860, None, 5120, created, earlier, 5120),)), GONE)
                self.assertEqual((got, ran), (None, 1))

    def test_the_injected_older_children_are_found_among_real_older_rows(self) -> None:
        injected = tuple(Survivor(p, "older.exe", 5120, OLD.created, OLD.created, 5120) for p in OLDER_CHILD_PIDS)
        self.assertTrue(names_the_older_children(KillTrial(injected)))
        self.assertTrue(names_the_older_children(KillTrial((OLD, *injected, REAL))), "a real older row and a real child beside them")
        self.assertFalse(names_the_older_children(KillTrial(injected[:3])))
        self.assertFalse(names_the_older_children(KillTrial((*injected[:3], Survivor(OLDER_CHILD_PIDS[3], None, 5120, OLD.created, None, None)))))

    @unittest.skipUnless(sys.platform == "win32" and shutil.which("pwsh"), "the listing rows are read by pwsh on Windows")
    def test_the_names_for_the_message_cost_one_bounded_listing_however_many_survivors_lack_one(self) -> None:
        # adversary fe29eacb-A2: one lookup per survivor, each unbounded, could outlast the caller's own timeout so that no trial was ever judged
        script = KILL_TRIAL_ROWS_PS + (
            "$at = [datetime]::new(639000000000000000, 'Utc')\n"
            "function global:CimCmdlets\\Get-CimInstance { [CmdletBinding()] param([string]$ClassName, [string[]]$Property, [string]$Filter, [uint32]$OperationTimeoutSec)\n"
            "    $global:bounds += $OperationTimeoutSec; 1..16 | ForEach-Object { [pscustomobject]@{ ProcessId = $_; CreationDate = $at; Name = \"n$_.exe\" } } }\n"
            "@(foreach ($n in 1, 4, 16) { $global:bounds = @()\n"
            "    $rows = @(1..$n | ForEach-Object { [pscustomobject]@{ ProcessId = $_; ParentProcessId = 4; CreationDate = $at; Name = $null } })\n"
            "    $got = @(Get-KillTrialRows @(1..$n) $rows @())\n"
            "    [ordered]@{ n = $n; bounds = @($global:bounds); names = @($got | ForEach-Object { $_.name }) } }) | ConvertTo-Json -Compress -Depth 4\n")
        proc = subprocess.run([shutil.which("pwsh"), "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        for row in json.loads(proc.stdout):
            with self.subTest(survivors=row["n"]):
                self.assertEqual(len(row["bounds"]), 1, row)
                self.assertIn(row["bounds"][0], range(1, 11), row)
                self.assertEqual(row["names"], [f"n{i}.exe" for i in range(1, row["n"] + 1)])

    @unittest.skipUnless(sys.platform == "win32" and shutil.which("pwsh"), "the listing rows are read by pwsh on Windows")
    def test_a_listed_process_runs_only_when_its_creation_time_is_the_same_microsecond(self) -> None:
        # adversary 2cf6302e-A3: a listing keeps whole microseconds and the handle 100 ns ticks. A pid taken again one microsecond away is another
        # process. Every sub-microsecond position of the handle's time against every listed time around it, checked by integer division.
        base = 639_000_000_000_000_000
        script = KILL_TRIAL_ROWS_PS + (
            "function global:Get-Process { param($Id, $ErrorAction) [pscustomobject]@{ HasExited = $false; StartTime = [datetime]::new($global:handle, 'Utc') } }\n"
            f"@(foreach ($r in 0..9) {{ $global:handle = {base} + $r\n"
            f"    foreach ($d in -20..29) {{ [ordered]@{{ handle = $global:handle; listed = {base} + $d; runs = [bool](Test-ListedProcessRuns 6440 ({base} + $d)) }} }} }}) | ConvertTo-Json -Compress\n")
        proc = subprocess.run([shutil.which("pwsh"), "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        rows = json.loads(proc.stdout)
        self.assertEqual(len(rows), 500)
        wrong = [row for row in rows if row["runs"] != (row["handle"] // 10 == row["listed"] // 10)]
        self.assertEqual(wrong[:5], [], f"{len(wrong)} of {len(rows)} rows are wrong")

    def test_the_same_pid_and_creation_time_under_another_parent_is_not_the_older_process(self) -> None:
        # adversary f503565e-A3: a process never changes its parent id, so after a clock step this is another process on a reused id
        row = {"pid": 600, "name": None, "parent": 201, "created": OLD.created, "earlier": OLD.created, "earlier_parent": 201}
        self.assertTrue(KillTrial(survivors_from([row])).is_void)
        for parent in (999, None):
            with self.subTest(earlier_parent=parent):
                got, ran, _ = self.settle(KillTrial(survivors_from([{**row, "earlier_parent": parent}])), GONE)
                self.assertEqual((got, ran), (None, 1))

    def test_a_trial_with_another_fault_is_never_void(self) -> None:
        got, ran, why = self.settle(KillTrial((OLD,), fault="the kill threw"), GONE)
        self.assertEqual((got, ran), (None, 1))
        self.assertIn("fault=the kill threw", why)


if __name__ == "__main__":
    unittest.main()
